/*
 * Support routines needed when evio_gpu.sys is linked with GNU ld against the WDK
 * displib.lib: the MSVC CRT pieces displib references (security cookie, RtlStringCb*,
 * EH/GS handlers, CFG guard helpers) and the MmMapIoSpaceEx import (not present in
 * the mingw-w64 ntoskrnl import lib).
 */
#include <ntddk.h>
#include <wchar.h>
#include <stdarg.h>

UINT64 __security_cookie = 0x2B992DDFA232ULL;
void __security_check_cookie(UINT64 c)
{
    if (c != __security_cookie)
        KeBugCheckEx(0x139, 0, c, 0, 0);
}

static void put_wch(wchar_t *dst, size_t *pos, size_t cap, wchar_t ch)
{
    if (*pos + 1 < cap) dst[*pos] = ch;
    (*pos)++;
}
static void put_wstr(wchar_t *dst, size_t *pos, size_t cap, const wchar_t *s)
{
    if (!s) return;
    while (*s) put_wch(dst, pos, cap, *s++);
}
static void put_astr(wchar_t *dst, size_t *pos, size_t cap, const char *s)
{
    if (!s) return;
    while (*s) put_wch(dst, pos, cap, (wchar_t)(unsigned char)*s++);
}
static void put_uint(wchar_t *dst, size_t *pos, size_t cap, unsigned long long v)
{
    wchar_t tmp[24]; int n = 0;
    if (v == 0) { put_wch(dst, pos, cap, L'0'); return; }
    while (v) { tmp[n++] = (wchar_t)(L'0' + (v % 10)); v /= 10; }
    while (n--) put_wch(dst, pos, cap, tmp[n]);
}

NTSTATUS RtlStringCbPrintfW(wchar_t *dst, size_t cb, const wchar_t *fmt, ...)
{
    va_list ap; size_t pos = 0, cap = cb / sizeof(wchar_t);
    if (!dst || !fmt || cap == 0) return STATUS_INVALID_PARAMETER;
    va_start(ap, fmt);
    for (const wchar_t *p = fmt; *p; p++) {
        if (*p != L'%') { put_wch(dst, &pos, cap, *p); continue; }
        p++;
        if (*p == L'%') { put_wch(dst, &pos, cap, L'%'); continue; }
        if (*p == L's') { put_wstr(dst, &pos, cap, va_arg(ap, const wchar_t *)); continue; }
        if (*p == L'S') { put_astr(dst, &pos, cap, va_arg(ap, const char *)); continue; }
        if (*p == L'u') { put_uint(dst, &pos, cap, va_arg(ap, unsigned int)); continue; }
        if (*p == L'd') { put_uint(dst, &pos, cap, (unsigned int)va_arg(ap, int)); continue; }
        if (*p == L'x' || *p == L'X') {
            unsigned int v = va_arg(ap, unsigned int);
            wchar_t tmp[16]; int n = 0;
            const wchar_t *dig = (*p == L'x') ? L"0123456789abcdef" : L"0123456789ABCDEF";
            if (!v) put_wch(dst, &pos, cap, L'0');
            while (v) { tmp[n++] = dig[v & 15]; v >>= 4; }
            while (n--) put_wch(dst, &pos, cap, tmp[n]);
            continue;
        }
        put_wch(dst, &pos, cap, L'%'); put_wch(dst, &pos, cap, *p);
    }
    va_end(ap);
    if (pos < cap) dst[pos] = 0; else if (cap) dst[cap - 1] = 0;
    return pos < cap ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
}

NTSTATUS RtlStringCbCopyW(wchar_t *dst, size_t cb, const wchar_t *src)
{
    size_t cap = cb / sizeof(wchar_t), i = 0;
    if (!dst || !src || cap == 0) return STATUS_INVALID_PARAMETER;
    while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
    return src[i] ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

NTSTATUS RtlStringCbCatW(wchar_t *dst, size_t cb, const wchar_t *src)
{
    size_t cap = cb / sizeof(wchar_t), i = 0, j = 0;
    if (!dst || !src || cap == 0) return STATUS_INVALID_PARAMETER;
    while (dst[i] && i < cap) i++;
    if (i >= cap) return STATUS_BUFFER_OVERFLOW;
    while (src[j] && i + j + 1 < cap) { dst[i + j] = src[j]; j++; }
    dst[i + j] = 0;
    return src[j] ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

void __GSHandlerCheck(void) {}
void _guard_check_icall(uintptr_t Target) { (void)Target; }
void _guard_check_icall_nop(uintptr_t Target) { (void)Target; }

static PVOID ev_MmMapIoSpaceEx(PHYSICAL_ADDRESS pa, SIZE_T len, ULONG protect)
{
    (void)protect;
    return MmMapIoSpace(pa, len, MmNonCached);
}
PVOID (*__imp_MmMapIoSpaceEx)(PHYSICAL_ADDRESS, SIZE_T, ULONG) = ev_MmMapIoSpaceEx;
