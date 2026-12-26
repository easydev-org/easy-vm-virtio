/*
 * evcore_exec.c — user-mode worker service for EVRP EXEC on Windows.
 *
 * evcore.sys exposes \Device\EvCoreExec (symlink \DosDevices\EvCoreExec).  The kernel
 * cannot create user-mode processes safely, so it only queues jobs; this service
 * opens the control device, fetches one job at a time, runs it with
 * CreateProcessW("cmd.exe /c script") inside a Job Object, streams stdout/stderr
 * back through EVEXEC_IOCTL_OUTPUT and reports the exit code with EVEXEC_IOCTL_DONE.
 *
 * Usage:
 *   evcore_exec.exe install     register + start the EvCoreExec service
 *   evcore_exec.exe uninstall
 *   evcore_exec.exe run         run in the console (debugging)
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winsvc.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include "evcore_exec_abi.h"

#define SERVICE_NAME "EvCoreExec"
#define WORK_DIR     "C:\\ProgramData\\EvCoreExec"

static HANDLE g_dev = INVALID_HANDLE_VALUE;
static volatile LONG g_stop = 0;

static void svc_log(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 2, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n > sizeof(line) - 2)
        n = (int)sizeof(line) - 2;
    line[n++] = (char)10;
    HANDLE h = CreateFileA("C:\\ProgramData\\EvCoreExec\\svc.log",
                           FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w;
        WriteFile(h, line, (DWORD)n, &w, NULL);
        CloseHandle(h);
    }
}

static HANDLE open_dev(void)
{
    for (int i = 0; i < 600 && !g_stop; i++) {
        HANDLE h = CreateFileW(EVEXEC_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            h = CreateFileA(EVEXEC_DOS_NAME, GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, NULL);
        }
        if (h != INVALID_HANDLE_VALUE)
            return h;
        Sleep(500);
    }
    return INVALID_HANDLE_VALUE;
}

static BOOL post_output(uint32_t id, uint32_t stream, const void *data, uint32_t len)
{
    uint8_t buf[sizeof(EVEXEC_OUTPUT_HDR) + 4096];
    DWORD got;
    while (len > 0 && !g_stop) {
        uint32_t chunk = len > 4096 ? 4096 : len;
        EVEXEC_OUTPUT_HDR *h = (EVEXEC_OUTPUT_HDR *)buf;
        h->id = id;
        h->stream = stream;
        h->len = chunk;
        h->reserved = 0;
        memcpy(buf + sizeof(*h), data, chunk);
        if (!DeviceIoControl(g_dev, EVEXEC_IOCTL_OUTPUT, buf, sizeof(*h) + chunk, NULL, 0, &got, NULL))
            return FALSE;
        data = (const uint8_t *)data + chunk;
        len -= chunk;
    }
    return TRUE;
}

typedef struct { uint32_t id; uint32_t stream; HANDLE pipe; } PIPE_READ_CTX;

static DWORD WINAPI pipe_reader(LPVOID arg)
{
    PIPE_READ_CTX *c = (PIPE_READ_CTX *)arg;
    uint8_t buf[4096];
    DWORD n = 0;
    while (ReadFile(c->pipe, buf, sizeof(buf), &n, NULL) && n > 0) {
        if (!post_output(c->id, c->stream, buf, n))
            break;
    }
    CloseHandle(c->pipe);
    free(c);
    return 0;
}

static int job_killed(uint32_t id)
{
    EVEXEC_KILLED k;
    DWORD got = 0;
    k.id = id;
    k.killed = 0;
    if (!DeviceIoControl(g_dev, EVEXEC_IOCTL_KILLED, &k, sizeof(k), &k, sizeof(k), &got, NULL))
        return 0;
    return k.killed != 0;
}

static void run_job(const EVEXEC_JOB_DESC *d, const char *script)
{
    char dir[512];
    snprintf(dir, sizeof(dir), "%s\\job-%08x.cmd", WORK_DIR, d->id);
    FILE *f = fopen(dir, "wb");
    if (!f) {
        EVEXEC_DONE dn = { d->id, -5 };
        DWORD got;
        DeviceIoControl(g_dev, EVEXEC_IOCTL_DONE, &dn, sizeof(dn), NULL, 0, &got, NULL);
        return;
    }
    fwrite(script, 1, d->script_len, f);
    fclose(f);

    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE out_r = NULL, out_w = NULL, err_r = NULL, err_w = NULL;
    if (!CreatePipe(&out_r, &out_w, &sa, 0) || !CreatePipe(&err_r, &err_w, &sa, 0)) {
        EVEXEC_DONE dn = { d->id, -5 };
        DWORD got;
        DeviceIoControl(g_dev, EVEXEC_IOCTL_DONE, &dn, sizeof(dn), NULL, 0, &got, NULL);
        return;
    }
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

    HANDLE job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
    memset(&jeli, 0, sizeof(jeli));
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));

    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "C:\\Windows\\System32\\cmd.exe /c \"%s\"", dir);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = NULL;
    si.hStdOutput = out_w;
    si.hStdError = err_w;
    memset(&pi, 0, sizeof(pi));
    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                             NULL, NULL, &si, &pi);
    CloseHandle(out_w);
    CloseHandle(err_w);
    if (!ok) {
        CloseHandle(out_r);
        CloseHandle(err_r);
        CloseHandle(job);
        DeleteFileA(dir);
        EVEXEC_DONE dn = { d->id, -5 };
        DWORD got;
        DeviceIoControl(g_dev, EVEXEC_IOCTL_DONE, &dn, sizeof(dn), NULL, 0, &got, NULL);
        return;
    }
    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    PIPE_READ_CTX *c1 = (PIPE_READ_CTX *)malloc(sizeof(*c1));
    PIPE_READ_CTX *c2 = (PIPE_READ_CTX *)malloc(sizeof(*c2));
    c1->id = d->id; c1->stream = 0; c1->pipe = out_r;
    c2->id = d->id; c2->stream = 1; c2->pipe = err_r;
    HANDLE r1 = CreateThread(NULL, 0, pipe_reader, c1, 0, NULL);
    HANDLE r2 = CreateThread(NULL, 0, pipe_reader, c2, 0, NULL);

    ULONGLONG start = GetTickCount64();
    int killed = 0;
    for (;;) {
        DWORD w = WaitForSingleObject(pi.hProcess, 100);
        if (w == WAIT_OBJECT_0)
            break;
        if (g_stop || job_killed(d->id)) {
            TerminateJobObject(job, 0xC000013A);
            killed = 1;
            WaitForSingleObject(pi.hProcess, 5000);
            break;
        }
        if (d->timeout_sec > 0 && GetTickCount64() - start > (ULONGLONG)d->timeout_sec * 1000ULL) {
            TerminateJobObject(job, 0x00000102);
            killed = 1;
            WaitForSingleObject(pi.hProcess, 5000);
            break;
        }
    }
    /* Close the job as well so any grandchildren die. */
    TerminateJobObject(job, 0);
    DWORD code = (DWORD)-1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(job);
    WaitForSingleObject(r1, 5000);
    WaitForSingleObject(r2, 5000);
    CloseHandle(r1);
    CloseHandle(r2);
    DeleteFileA(dir);

    svc_log("job %u done code=%ld killed=%d", d->id, (long)code, killed);
    EVEXEC_DONE dn;
    dn.id = d->id;
    dn.code = killed ? -9 : (int32_t)code;
    DWORD got;
    DeviceIoControl(g_dev, EVEXEC_IOCTL_DONE, &dn, sizeof(dn), NULL, 0, &got, NULL);
}

static void worker_loop(void)
{
    CreateDirectoryA("C:\\ProgramData", NULL);
    CreateDirectoryA(WORK_DIR, NULL);
    g_dev = open_dev();
    svc_log("worker start dev=%p err=%lu", (void *)g_dev, GetLastError());
    if (g_dev == INVALID_HANDLE_VALUE)
        return;
    uint8_t buf[sizeof(EVEXEC_JOB_DESC) + EVEXEC_MAX_SCRIPT];
    while (!g_stop) {
        EVEXEC_JOB_DESC req;
        DWORD got = 0;
        memset(&req, 0, sizeof(req));
        memcpy(buf, &req, sizeof(req));
        if (DeviceIoControl(g_dev, EVEXEC_IOCTL_FETCH, buf, sizeof(req), buf, sizeof(buf), &got, NULL) &&
            got >= sizeof(EVEXEC_JOB_DESC)) {
            EVEXEC_JOB_DESC d;
            memcpy(&d, buf, sizeof(d));
            svc_log("job %u fetched len=%u timeout=%u", d.id, d.script_len, d.timeout_sec);
            if (d.script_len <= EVEXEC_MAX_SCRIPT - sizeof(d)) {
                char script[EVEXEC_MAX_SCRIPT + 1];
                memcpy(script, buf + sizeof(d), d.script_len);
                script[d.script_len] = 0;
                run_job(&d, script);
            }
            continue;
        }
        Sleep(50);
    }
    CloseHandle(g_dev);
    g_dev = INVALID_HANDLE_VALUE;
}

static SERVICE_STATUS_HANDLE g_ss;
static SERVICE_STATUS g_stat;

static void WINAPI svc_ctrl(DWORD code)
{
    if (code == SERVICE_CONTROL_STOP || code == SERVICE_CONTROL_SHUTDOWN) {
        InterlockedExchange(&g_stop, 1);
        g_stat.dwCurrentState = SERVICE_STOP_PENDING;
        SetServiceStatus(g_ss, &g_stat);
    }
}

static void WINAPI svc_main(DWORD argc, char **argv)
{
    (void)argc; (void)argv;
    g_ss = RegisterServiceCtrlHandlerA(SERVICE_NAME, svc_ctrl);
    g_stat.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_stat.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    g_stat.dwCurrentState = SERVICE_RUNNING;
    SetServiceStatus(g_ss, &g_stat);
    worker_loop();
    g_stat.dwCurrentState = SERVICE_STOPPED;
    SetServiceStatus(g_ss, &g_stat);
}

static int install_service(void)
{
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (!scm) { printf("OpenSCManager failed %lu\n", GetLastError()); return 1; }
    SC_HANDLE svc = CreateServiceA(scm, SERVICE_NAME, "EvCore EVRP exec worker",
                                   SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                                   SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, path,
                                   NULL, NULL, NULL, NULL, NULL);
    if (!svc && GetLastError() == ERROR_SERVICE_EXISTS) {
        svc = OpenServiceA(scm, SERVICE_NAME, SERVICE_ALL_ACCESS);
        if (svc) ChangeServiceConfigA(svc, SERVICE_NO_CHANGE, SERVICE_AUTO_START,
                                      SERVICE_NO_CHANGE, path, NULL, NULL, NULL, NULL, NULL, NULL);
    }
    if (!svc) { printf("CreateService failed %lu\n", GetLastError()); CloseServiceHandle(scm); return 1; }
    StartServiceA(svc, 0, NULL);
    printf("installed %s\n", path);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}

static int uninstall_service(void)
{
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) return 1;
    SC_HANDLE svc = OpenServiceA(scm, SERVICE_NAME, DELETE | SERVICE_STOP);
    if (svc) {
        SERVICE_STATUS st;
        ControlService(svc, SERVICE_CONTROL_STOP, &st);
        DeleteService(svc);
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "install") == 0)
        return install_service();
    if (argc > 1 && strcmp(argv[1], "uninstall") == 0)
        return uninstall_service();
    if (argc > 1 && strcmp(argv[1], "run") == 0) {
        worker_loop();
        return 0;
    }
    SERVICE_TABLE_ENTRYA tbl[] = {
        { (char *)SERVICE_NAME, svc_main },
        { NULL, NULL }
    };
    if (!StartServiceCtrlDispatcherA(tbl)) {
        /* not started by SCM: fall back to running directly (e.g. from SetupComplete) */
        worker_loop();
    }
    return 0;
}
