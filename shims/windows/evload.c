/*
 * Tiny WinPE helper that installs and starts the evcore.sys kernel driver through
 * the Service Control Manager (advapi32).  Used by the WinPE startnet.cmd test so
 * the driver can be loaded without `sc.exe` (not present in WinPE).
 *
 * usage: evload.exe <image path as seen by the kernel> [service name]
 *   e.g. evload.exe \SystemRoot\System32\drivers\evcore.sys evcore
 */
#include <windows.h>
#include <stdio.h>

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "\\SystemRoot\\System32\\drivers\\evcore.sys";
	const char *name = argc > 2 ? argv[2] : "evcore";
	SC_HANDLE scm, svc;
	SERVICE_STATUS st;

	scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	if (!scm) {
		printf("OpenSCManager failed: %lu\n", GetLastError());
		return 1;
	}
	svc = OpenServiceA(scm, name, SERVICE_ALL_ACCESS);
	if (!svc)
		svc = CreateServiceA(scm, name, "evcore virtio core shim",
			SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START,
			SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
	if (!svc) {
		printf("CreateService failed: %lu\n", GetLastError());
		CloseServiceHandle(scm);
		return 1;
	}
	if (!StartServiceA(svc, 0, NULL)) {
		DWORD e = GetLastError();
		if (e != ERROR_SERVICE_ALREADY_RUNNING) {
			printf("StartService failed: %lu\n", e);
			CloseServiceHandle(svc);
			CloseServiceHandle(scm);
			return 1;
		}
	}
	if (QueryServiceStatus(svc, &st))
		printf("evcore state=%lu\n", st.dwCurrentState);
	CloseServiceHandle(svc);
	CloseServiceHandle(scm);
	printf("evload ok\n");
	return 0;
}
