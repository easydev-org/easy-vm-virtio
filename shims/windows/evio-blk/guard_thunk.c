__attribute__((naked)) void _guard_dispatch_icall(void) { __asm__ volatile("jmp *%rax\n"); }
__attribute__((naked)) void _guard_dispatch_icall_nop(void) { __asm__ volatile("jmp *%rax\n"); }
__attribute__((naked)) void _guard_xfg_dispatch_icall_nop(void) { __asm__ volatile("jmp *%rax\n"); }
unsigned char __inbyte(unsigned short port)
{
    unsigned char v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
void __outbyte(unsigned short port, unsigned char v)
{
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}
