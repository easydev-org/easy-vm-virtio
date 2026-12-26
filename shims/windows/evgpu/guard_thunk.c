/* _guard_dispatch_icall is called with the target in RAX; it must tail-jump to it. */
__attribute__((naked)) void _guard_dispatch_icall(void)
{
    __asm__ volatile("jmp *%rax\n");
}
__attribute__((naked)) void _guard_dispatch_icall_nop(void)
{
    __asm__ volatile("jmp *%rax\n");
}
__attribute__((naked)) void _guard_xfg_dispatch_icall_nop(void)
{
    __asm__ volatile("jmp *%rax\n");
}
