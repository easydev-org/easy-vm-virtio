/* gnu_stubs.c - minimal CRT/guard helpers for linking evio_blk.sys with GNU ld
 * against WDK storport.lib (which does not pull in ntoskrnl CRT libs). */
#include <ntddk.h>

UINT64 __security_cookie = 0x2B992DDFA232ULL;
void __security_check_cookie(UINT64 c)
{
    if (c != __security_cookie)
        KeBugCheckEx(0x139, 0, c, 0, 0);
}
void __GSHandlerCheck(void) {}
