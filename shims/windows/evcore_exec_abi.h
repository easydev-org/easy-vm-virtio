/*
 * evcore_exec_abi.h — shared ABI between the evcore kernel shim (EVRP EXEC) and the
 * user-mode EvCoreExec Windows service.
 *
 * The kernel driver cannot create user-mode processes safely (calling
 * ZwCreateUserProcess/NtCreateUserProcess from a driver bugchecks Windows 11 25H2),
 * so EXEC is split the standard way: evcore owns a control device
 * \Device\EvCoreExec, the user-mode service opens \\.\EvCoreExec and runs each queued
 * job with CreateProcessW + Job Object, streaming stdout/stderr back over IOCTLs.
 */
#ifndef EVCORE_EXEC_ABI_H
#define EVCORE_EXEC_ABI_H

#include <stdint.h>

#define EVEXEC_DEVICE_NAME   L"\\Device\\EvCoreExec"
#define EVEXEC_SYMLINK_NAME  L"\\DosDevices\\EvCoreExec"
#define EVEXEC_DOS_NAME      "\\\\.\\EvCoreExec"

/* CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, 0x800|n, METHOD_BUFFERED=0, FILE_ANY_ACCESS=0) */
#define EVEXEC_IOCTL_FETCH   0x00222000
#define EVEXEC_IOCTL_OUTPUT  0x00222004
#define EVEXEC_IOCTL_DONE    0x00222008
#define EVEXEC_IOCTL_KILLED  0x0022200C

#define EVEXEC_MAX_SCRIPT    2048
#define EVEXEC_MAX_OUT       32768
#define EVEXEC_MAX_ERR       32768

/* EVEXEC_IOCTL_FETCH reply: header followed by script bytes. */
typedef struct {
    uint32_t id;
    uint32_t timeout_sec;
    uint32_t script_len;
    uint32_t reserved;
} EVEXEC_JOB_DESC;

/* EVEXEC_IOCTL_OUTPUT request: header followed by `len` bytes. */
typedef struct {
    uint32_t id;
    uint32_t stream; /* 0 = stdout, 1 = stderr */
    uint32_t len;
    uint32_t reserved;
} EVEXEC_OUTPUT_HDR;

/* EVEXEC_IOCTL_DONE request. */
typedef struct {
    uint32_t id;
    int32_t code;
} EVEXEC_DONE;

/* EVEXEC_IOCTL_KILLED request/reply. */
typedef struct {
    uint32_t id;
    uint32_t killed;
} EVEXEC_KILLED;

#endif /* EVCORE_EXEC_ABI_H */
