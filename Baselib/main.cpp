
#include "tool/ServiceInstance.h"
#include <WinSvc.h>

using namespace wt;

#ifndef _WT_NO_MAIN

void Init();
bool Install();
bool UnInstall();
void WINAPI ServiceMain(DWORD dwArgc, LPTSTR* lpszArg);
void WINAPI ServiceCtrl(DWORD dwOpcode);

SERVICE_STATUS_HANDLE    g_hServiceStatus;
SERVICE_STATUS           g_Status;

namespace
{
	const DWORD SERVICE_STOP_WAIT_HINT = 30000;
	const DWORD SERVICE_STOP_REPORT_INTERVAL = 2000;

	SRWLOCK g_serviceStatusLock = SRWLOCK_INIT;
	volatile LONG g_stopRequested = 0;
	HANDLE g_hStopRequestDone = NULL;
	HANDLE g_hServiceShutdownDone = NULL;
	HANDLE g_hStopProgressDone = NULL;

	bool ReportServiceStatus(DWORD state, DWORD win32ExitCode = NO_ERROR,
		DWORD serviceSpecificExitCode = 0, DWORD waitHint = 0)
	{
		if (g_hServiceStatus == NULL)
		{
			return true;
		}

		AcquireSRWLockExclusive(&g_serviceStatusLock);
		const DWORD previousState = g_Status.dwCurrentState;
		g_Status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
		g_Status.dwCurrentState = state;
		g_Status.dwWin32ExitCode = win32ExitCode;
		g_Status.dwServiceSpecificExitCode = serviceSpecificExitCode;

		if (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING)
		{
			g_Status.dwControlsAccepted = 0;
			g_Status.dwWaitHint = waitHint;
			if (previousState == state && g_Status.dwCheckPoint != 0)
			{
				++g_Status.dwCheckPoint;
				if (g_Status.dwCheckPoint == 0)
				{
					g_Status.dwCheckPoint = 1;
				}
			}
			else
			{
				g_Status.dwCheckPoint = 1;
			}
		}
		else
		{
			g_Status.dwControlsAccepted = state == SERVICE_RUNNING
				? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN
				: 0;
			g_Status.dwCheckPoint = 0;
			g_Status.dwWaitHint = 0;
		}

		const BOOL result = SetServiceStatus(g_hServiceStatus, &g_Status);
		ReleaseSRWLockExclusive(&g_serviceStatusLock);
		return result != FALSE;
	}

	void ReportCurrentServiceStatus()
	{
		if (g_hServiceStatus == NULL)
		{
			return;
		}

		AcquireSRWLockExclusive(&g_serviceStatusLock);
		SetServiceStatus(g_hServiceStatus, &g_Status);
		ReleaseSRWLockExclusive(&g_serviceStatusLock);
	}

	DWORD WINAPI StopProgressThreadProc(LPVOID)
	{
		while (g_hServiceShutdownDone != NULL &&
			WaitForSingleObject(g_hServiceShutdownDone, SERVICE_STOP_REPORT_INTERVAL) == WAIT_TIMEOUT)
		{
			ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 0, SERVICE_STOP_WAIT_HINT);
		}
		if (g_hStopProgressDone != NULL)
		{
			SetEvent(g_hStopProgressDone);
		}
		return 0;
	}

	void CloseServiceRuntimeHandles()
	{
		if (g_hStopRequestDone != NULL)
		{
			CloseHandle(g_hStopRequestDone);
			g_hStopRequestDone = NULL;
		}
		if (g_hServiceShutdownDone != NULL)
		{
			CloseHandle(g_hServiceShutdownDone);
			g_hServiceShutdownDone = NULL;
		}
		if (g_hStopProgressDone != NULL)
		{
			CloseHandle(g_hStopProgressDone);
			g_hStopProgressDone = NULL;
		}
	}
}

int main(int argc, char* pArgv[])
{
	Init();

	CServiceInstance* pRun = CServiceInstance::GetInstance();
	if (pRun == NULL)
	{
		printf("system exception, exit!\n");
		return 0;
	}
	if (!pRun->InitInstance())
	{
		printf("Init instance failed, exit!\n");
		return 0;
	}

	if (argc > 1)
	{
		std::string strArg = pArgv[1];
		if (strArg.compare("-d") == 0)
		{
			pRun->RunInstance();
		}
		else if (strArg.compare("-i") == 0)
		{
			Install();
		}
		else if (strArg.compare("-u") == 0)
		{
			// 卸载服务，调用ControlService执行SERVICE_CONTROL_STOP来通知
			UnInstall();
		}
		else
		{
			printf("Invalid argument, exit!\n");
		}

		return 0;
	}
	
	char szServiceName[256] = {0};
	memcpy(szServiceName, pRun->GetServiceName(), min(sizeof(szServiceName) - 1, strlen(pRun->GetServiceName())));

	SERVICE_TABLE_ENTRY st[] =  
	{  
		{ szServiceName, (LPSERVICE_MAIN_FUNCTION)ServiceMain },  
		{ NULL, NULL }  
	};

	if (!StartServiceCtrlDispatcher(st))
	{
		printf("Service start up failed, error: %d!\n", GetLastError());
	}

	return 0;
}

void Init()
{
	g_hServiceStatus = NULL;
	InterlockedExchange(&g_stopRequested, 0);
	g_Status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;  
	g_Status.dwCurrentState = SERVICE_START_PENDING;  
	g_Status.dwControlsAccepted = 0;
	g_Status.dwWin32ExitCode = 0;  
	g_Status.dwServiceSpecificExitCode = 0;  
	g_Status.dwCheckPoint = 0;  
	g_Status.dwWaitHint = 0; 
}

bool Install()
{
	// 获取服务名称
	CServiceInstance* pRun = CServiceInstance::GetInstance();
	if (pRun == NULL)
	{
		return false;
	}
	if (strlen(pRun->GetServiceName()) == 0)
	{
		printf("not set service name\n");
		return false;
	}

	// 创建服务
	SC_HANDLE hSCManager;
	SC_HANDLE hService;
	char szBinPath[MAX_PATH + 1] = {0};
	if (!GetModuleFileName(NULL, szBinPath, MAX_PATH))
		return false;

	hSCManager = OpenSCManager(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	if (hSCManager == NULL)
		return false;

	char szServiceName[256] = {0};
	char szDisplayName[256] = {0};
	char szDescription[256] = {0};
	memcpy(szServiceName, pRun->GetServiceName(), min(sizeof(szServiceName) - 1, strlen(pRun->GetServiceName())));
	memcpy(szDisplayName, pRun->GetDisplayName(), min(sizeof(szDisplayName) - 1, strlen(pRun->GetDisplayName())));
	memcpy(szDescription, pRun->GetDescription(), min(sizeof(szDescription) - 1, strlen(pRun->GetDescription())));

	hService = CreateService(hSCManager, szServiceName, szDisplayName, SERVICE_ALL_ACCESS,
		SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
		szBinPath, NULL, NULL, NULL, NULL, NULL);
	if (hService == NULL)
	{
		if (GetLastError() == ERROR_INVALID_NAME || 
			GetLastError() == ERROR_SERVICE_EXISTS)
		{
			printf("Service name invalid or exist!\n");
		}
		CloseServiceHandle(hSCManager);
		return false;
	}
	printf("Service is installed successfully!\n");

	// 修改服务描述
	SERVICE_DESCRIPTION description = {0};
	description.lpDescription = szDescription;
	ChangeServiceConfig2(hService, SERVICE_CONFIG_DESCRIPTION, &description);

	if (!StartService(hService, 0, NULL))
	{
		printf("Service start failed");
	}
	else
	{
		printf("Service start successfully!\n");
	}

	CloseServiceHandle(hService);
	CloseServiceHandle(hSCManager);

	return true;
}

void WINAPI ServiceMain(DWORD dwArgc, LPTSTR* lpszArg)
{
	CServiceInstance* pRun = CServiceInstance::GetInstance();
	if (pRun == NULL)
		return;

	g_hServiceStatus = RegisterServiceCtrlHandler(pRun->GetServiceName(), ServiceCtrl);
	if (g_hServiceStatus == NULL)
		return;

	if (!ReportServiceStatus(SERVICE_START_PENDING, NO_ERROR, 0, SERVICE_STOP_WAIT_HINT))
		return;

	g_hStopRequestDone = CreateEvent(NULL, TRUE, FALSE, NULL);
	if (g_hStopRequestDone == NULL)
	{
		const DWORD errorCode = GetLastError();
		ReportServiceStatus(SERVICE_STOPPED, errorCode);
		CloseServiceRuntimeHandles();
		return;
	}
	g_hServiceShutdownDone = CreateEvent(NULL, TRUE, FALSE, NULL);
	if (g_hServiceShutdownDone == NULL)
	{
		const DWORD errorCode = GetLastError();
		ReportServiceStatus(SERVICE_STOPPED, errorCode);
		CloseServiceRuntimeHandles();
		return;
	}
	g_hStopProgressDone = CreateEvent(NULL, TRUE, FALSE, NULL);
	if (g_hStopProgressDone == NULL)
	{
		const DWORD errorCode = GetLastError();
		ReportServiceStatus(SERVICE_STOPPED, errorCode);
		CloseServiceRuntimeHandles();
		return;
	}

	if (!ReportServiceStatus(SERVICE_RUNNING))
	{
		CloseServiceRuntimeHandles();
		return;
	}

	const int runResult = pRun->RunInstance();

	if (InterlockedCompareExchange(&g_stopRequested, 0, 0) != 0)
	{
		WaitForSingleObject(g_hStopRequestDone, INFINITE);
	}

	SetEvent(g_hServiceShutdownDone);
	if (InterlockedCompareExchange(&g_stopRequested, 0, 0) != 0)
	{
		WaitForSingleObject(g_hStopProgressDone, INFINITE);
	}

	const DWORD win32ExitCode = runResult == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR;
	const DWORD serviceSpecificExitCode = runResult == 0 ? 0 : static_cast<DWORD>(runResult);
	ReportServiceStatus(SERVICE_STOPPED, win32ExitCode, serviceSpecificExitCode);
	CloseServiceRuntimeHandles();
}

void WINAPI ServiceCtrl(DWORD dwOpcode)
{
	CServiceInstance* pRun = CServiceInstance::GetInstance();
	if (pRun == NULL)
		return;

	switch(dwOpcode)
	{
	case SERVICE_CONTROL_STOP:
	case SERVICE_CONTROL_SHUTDOWN:
		{
			if (InterlockedCompareExchange(&g_stopRequested, 1, 0) == 0)
			{
				ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 0, SERVICE_STOP_WAIT_HINT);

				HANDLE hStopProgressThread = CreateThread(NULL, 0, StopProgressThreadProc, NULL, 0, NULL);
				if (hStopProgressThread != NULL)
				{
					CloseHandle(hStopProgressThread);
				}
				else
				{
					SetEvent(g_hStopProgressDone);
				}

				pRun->StopInstance();
				SetEvent(g_hStopRequestDone);
			}
			else
			{
				ReportCurrentServiceStatus();
			}
		}
		break;
	case SERVICE_CONTROL_PAUSE:
	case SERVICE_CONTROL_CONTINUE:
		break;
	case SERVICE_CONTROL_INTERROGATE:
		ReportCurrentServiceStatus();
		break;
	default:
		break;
	}
}

bool UnInstall()
{
	CServiceInstance* pRun = CServiceInstance::GetInstance();
	if (pRun == NULL)
	{
		printf("Not find instance name!\n");
		return false;
	}

	SC_HANDLE hSCManager = OpenSCManager(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	if (hSCManager == NULL)
		return false;

	char szServiceName[256] = {0};
	memcpy(szServiceName, pRun->GetServiceName(), min(sizeof(szServiceName) - 1, strlen(pRun->GetServiceName())));
	SC_HANDLE hService = OpenService(hSCManager, szServiceName, SERVICE_ALL_ACCESS);
	if (hService == NULL)
	{
		CloseServiceHandle(hSCManager);
		return false;
	}


	SERVICE_STATUS srvStatus = {0};
	if (ControlService(hService, SERVICE_CONTROL_STOP, &srvStatus))
	{
		if (srvStatus.dwCurrentState != SERVICE_STOPPED)
		{
		    Sleep(1000);
		}
	}

	if (!DeleteService(hService))
		printf("Remove service from service list failed, error: %d\n!", GetLastError());
	else
		printf("Remove service successfully!\n");

	CloseServiceHandle(hService);
	CloseServiceHandle(hSCManager);

	return true;
}

#endif

