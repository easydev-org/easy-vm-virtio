savedcmd_.module-common.o := gcc -Wp,-MMD,./..module-common.o.d -nostdinc -I/root/lk/arch/x86/include -I/root/lk/arch/x86/include/generated -I/root/lk/include -I/root/lk/include -I/root/lk/arch/x86/include/uapi -I/root/lk/arch/x86/include/generated/uapi -I/root/lk/include/uapi -I/root/lk/include/generated/uapi -include /root/lk/include/linux/compiler-version.h -include /root/lk/include/linux/kconfig.h -include /root/lk/include/linux/compiler_types.h -D__KERNEL__ -fshort-wchar -funsigned-char -fno-common -fno-PIE -fno-strict-aliasing -std=gnu11 -fms-extensions -mno-sse -mno-mmx -mno-sse2 -mno-3dnow -mno-avx -mno-sse4a -fcf-protection=none -m64 -falign-jumps=1 -falign-loops=1 -mno-80387 -mno-fp-ret-in-387 -mpreferred-stack-boundary=3 -mskip-rax-setup -march=x86-64 -mtune=generic -mno-red-zone -mcmodel=kernel -mstack-protector-guard-reg=gs -mstack-protector-guard-symbol=__ref_stack_chk_guard -Wno-sign-compare -fno-asynchronous-unwind-tables -mindirect-branch=thunk-extern -mindirect-branch-register -mindirect-branch-cs-prefix -mfunction-return=thunk-extern -fno-jump-tables -fno-delete-null-pointer-checks -O2 -fno-allow-store-data-races -fstack-protector-strong -fno-omit-frame-pointer -fno-optimize-sibling-calls -fzero-init-padding-bits=all -fno-stack-clash-protection -fno-inline-functions-called-once -fmin-function-alignment=16 -fstrict-flex-arrays=3 -fno-strict-overflow -fno-stack-check -fconserve-stack -fno-builtin-wcslen -Wall -Wextra -Wundef -Werror=implicit-function-declaration -Werror=implicit-int -Werror=return-type -Werror=strict-prototypes -Wno-format-security -Wno-trigraphs -Wno-frame-address -Wno-address-of-packed-member -Wmissing-declarations -Wmissing-prototypes -Wframe-larger-than=2048 -Wno-main -Wno-type-limits -Wno-dangling-pointer -Wvla-larger-than=1 -Wno-pointer-sign -Wcast-function-type -Wno-unterminated-string-initialization -Wno-array-bounds -Wno-stringop-overflow -Wno-alloc-size-larger-than -Wimplicit-fallthrough=5 -Werror=date-time -Werror=incompatible-pointer-types -Werror=designated-init -Wenum-conversion -Wunused -Wno-unused-but-set-variable -Wno-unused-const-variable -Wno-packed-not-aligned -Wno-format-overflow -Wno-format-truncation -Wno-stringop-truncation -Wno-override-init -Wno-missing-field-initializers -Wno-shift-negative-value -Wno-maybe-uninitialized -Wno-sign-compare -Wno-unused-parameter  -DMODULE  -DKBUILD_BASENAME='".module_common"' -DKBUILD_MODNAME='".module_common.o"' -D__KBUILD_MODNAME=.module_common.o -c -o .module-common.o /root/lk/scripts/module-common.c   ; /root/lk/tools/objtool/objtool --hacks=jump_label --hacks=noinstr --retpoline --rethunk --stackval --static-call --uaccess   --module .module-common.o

source_.module-common.o := /root/lk/scripts/module-common.c

deps_.module-common.o := \
    $(wildcard include/config/UNWINDER_ORC) \
    $(wildcard include/config/MITIGATION_RETPOLINE) \
  /root/lk/include/linux/compiler-version.h \
    $(wildcard include/config/CC_VERSION_TEXT) \
  /root/lk/include/linux/kconfig.h \
    $(wildcard include/config/CPU_BIG_ENDIAN) \
    $(wildcard include/config/BOOGER) \
    $(wildcard include/config/FOO) \
  /root/lk/include/linux/compiler_types.h \
    $(wildcard include/config/DEBUG_INFO_BTF) \
    $(wildcard include/config/PAHOLE_HAS_BTF_TAG) \
    $(wildcard include/config/FUNCTION_ALIGNMENT) \
    $(wildcard include/config/CC_HAS_SANE_FUNCTION_ALIGNMENT) \
    $(wildcard include/config/X86_64) \
    $(wildcard include/config/ARM64) \
    $(wildcard include/config/LD_DEAD_CODE_DATA_ELIMINATION) \
    $(wildcard include/config/LTO_CLANG) \
    $(wildcard include/config/HAVE_ARCH_COMPILER_H) \
    $(wildcard include/config/KCSAN) \
    $(wildcard include/config/CC_HAS_ASSUME) \
    $(wildcard include/config/CC_HAS_COUNTED_BY) \
    $(wildcard include/config/FORTIFY_SOURCE) \
    $(wildcard include/config/UBSAN_BOUNDS) \
    $(wildcard include/config/CC_HAS_COUNTED_BY_PTR) \
    $(wildcard include/config/CC_HAS_MULTIDIMENSIONAL_NONSTRING) \
    $(wildcard include/config/CFI) \
    $(wildcard include/config/ARCH_USES_CFI_GENERIC_LLVM_PASS) \
    $(wildcard include/config/CC_HAS_BROKEN_COUNTED_BY_REF) \
    $(wildcard include/config/CC_HAS_ASM_INLINE) \
  /root/lk/include/linux/compiler-context-analysis.h \
  /root/lk/include/linux/compiler_attributes.h \
  /root/lk/include/linux/compiler-gcc.h \
    $(wildcard include/config/ARCH_USE_BUILTIN_BSWAP) \
    $(wildcard include/config/SHADOW_CALL_STACK) \
    $(wildcard include/config/KCOV) \
    $(wildcard include/config/CC_HAS_TYPEOF_UNQUAL) \
  /root/lk/arch/x86/include/asm/percpu_types.h \
    $(wildcard include/config/SMP) \
    $(wildcard include/config/CC_HAS_NAMED_AS) \
    $(wildcard include/config/USE_X86_SEG_SUPPORT) \
  /root/lk/include/asm-generic/percpu_types.h \
  /root/lk/include/linux/module.h \
    $(wildcard include/config/MODULES) \
    $(wildcard include/config/SYSFS) \
    $(wildcard include/config/MODULES_TREE_LOOKUP) \
    $(wildcard include/config/LIVEPATCH) \
    $(wildcard include/config/STACKTRACE_BUILD_ID) \
    $(wildcard include/config/ARCH_USES_CFI_TRAPS) \
    $(wildcard include/config/MODULE_SIG) \
    $(wildcard include/config/GENERIC_BUG) \
    $(wildcard include/config/KALLSYMS) \
    $(wildcard include/config/TRACEPOINTS) \
    $(wildcard include/config/TREE_SRCU) \
    $(wildcard include/config/BPF_EVENTS) \
    $(wildcard include/config/DEBUG_INFO_BTF_MODULES) \
    $(wildcard include/config/JUMP_LABEL) \
    $(wildcard include/config/TRACING) \
    $(wildcard include/config/EVENT_TRACING) \
    $(wildcard include/config/DYNAMIC_FTRACE) \
    $(wildcard include/config/KPROBES) \
    $(wildcard include/config/HAVE_STATIC_CALL_INLINE) \
    $(wildcard include/config/KUNIT) \
    $(wildcard include/config/PRINTK_INDEX) \
    $(wildcard include/config/MODULE_UNLOAD) \
    $(wildcard include/config/CONSTRUCTORS) \
    $(wildcard include/config/FUNCTION_ERROR_INJECTION) \
    $(wildcard include/config/DYNAMIC_DEBUG_CORE) \
  /root/lk/include/linux/list.h \
    $(wildcard include/config/LIST_HARDENED) \
    $(wildcard include/config/DEBUG_LIST) \
  /root/lk/include/linux/container_of.h \
  /root/lk/include/linux/build_bug.h \
  /root/lk/include/linux/compiler.h \
    $(wildcard include/config/TRACE_BRANCH_PROFILING) \
    $(wildcard include/config/PROFILE_ALL_BRANCHES) \
    $(wildcard include/config/OBJTOOL) \
  /root/lk/arch/x86/include/generated/asm/rwonce.h \
  /root/lk/include/asm-generic/rwonce.h \
  /root/lk/include/linux/kasan-checks.h \
    $(wildcard include/config/KASAN_GENERIC) \
    $(wildcard include/config/KASAN_SW_TAGS) \
  /root/lk/include/linux/types.h \
    $(wildcard include/config/HAVE_UID16) \
    $(wildcard include/config/UID16) \
    $(wildcard include/config/ARCH_DMA_ADDR_T_64BIT) \
    $(wildcard include/config/PHYS_ADDR_T_64BIT) \
    $(wildcard include/config/64BIT) \
    $(wildcard include/config/ARCH_32BIT_USTAT_F_TINODE) \
    $(wildcard include/config/KVFREE_RCU_BATCHED) \
  /root/lk/include/uapi/linux/types.h \
  /root/lk/arch/x86/include/generated/uapi/asm/types.h \
  /root/lk/include/uapi/asm-generic/types.h \
  /root/lk/include/asm-generic/int-ll64.h \
  /root/lk/include/uapi/asm-generic/int-ll64.h \
  /root/lk/arch/x86/include/uapi/asm/bitsperlong.h \
  /root/lk/include/asm-generic/bitsperlong.h \
  /root/lk/include/uapi/asm-generic/bitsperlong.h \
  /root/lk/include/uapi/linux/posix_types.h \
  /root/lk/include/linux/stddef.h \
  /root/lk/include/uapi/linux/stddef.h \
  /root/lk/arch/x86/include/asm/posix_types.h \
    $(wildcard include/config/X86_32) \
  /root/lk/arch/x86/include/uapi/asm/posix_types_64.h \
  /root/lk/include/uapi/asm-generic/posix_types.h \
  /root/lk/include/linux/kcsan-checks.h \
    $(wildcard include/config/KCSAN_WEAK_MEMORY) \
    $(wildcard include/config/KCSAN_IGNORE_ATOMICS) \
  /root/lk/include/linux/poison.h \
    $(wildcard include/config/ILLEGAL_POINTER_VALUE) \
  /root/lk/include/linux/const.h \
  /root/lk/include/vdso/const.h \
  /root/lk/include/uapi/linux/const.h \
  /root/lk/arch/x86/include/asm/barrier.h \
  /root/lk/arch/x86/include/asm/alternative.h \
    $(wildcard include/config/CALL_THUNKS) \
    $(wildcard include/config/MITIGATION_ITS) \
    $(wildcard include/config/MITIGATION_RETHUNK) \
  /root/lk/include/linux/stringify.h \
  /root/lk/include/linux/objtool.h \
    $(wildcard include/config/FRAME_POINTER) \
    $(wildcard include/config/NOINSTR_VALIDATION) \
    $(wildcard include/config/MITIGATION_UNRET_ENTRY) \
    $(wildcard include/config/MITIGATION_SRSO) \
  /root/lk/include/linux/objtool_types.h \
  /root/lk/include/linux/annotate.h \
  /root/lk/arch/x86/include/asm/asm.h \
  /root/lk/arch/x86/include/asm/asm-offsets.h \
  /root/lk/include/generated/asm-offsets.h \
  /root/lk/arch/x86/include/asm/extable_fixup_types.h \
  /root/lk/arch/x86/include/asm/bug.h \
    $(wildcard include/config/DEBUG_BUGVERBOSE) \
    $(wildcard include/config/DEBUG_BUGVERBOSE_DETAILED) \
  /root/lk/include/linux/instrumentation.h \
  /root/lk/include/linux/static_call_types.h \
    $(wildcard include/config/HAVE_STATIC_CALL) \
  /root/lk/include/asm-generic/bug.h \
    $(wildcard include/config/BUG) \
    $(wildcard include/config/GENERIC_BUG_RELATIVE_POINTERS) \
  /root/lk/include/linux/once_lite.h \
  /root/lk/include/linux/panic.h \
    $(wildcard include/config/PANIC_TIMEOUT) \
  /root/lk/include/linux/stdarg.h \
  /root/lk/include/linux/printk.h \
    $(wildcard include/config/MESSAGE_LOGLEVEL_DEFAULT) \
    $(wildcard include/config/CONSOLE_LOGLEVEL_DEFAULT) \
    $(wildcard include/config/CONSOLE_LOGLEVEL_QUIET) \
    $(wildcard include/config/EARLY_PRINTK) \
    $(wildcard include/config/PRINTK) \
    $(wildcard include/config/DYNAMIC_DEBUG) \
  /root/lk/include/linux/init.h \
    $(wildcard include/config/MEMORY_HOTPLUG) \
    $(wildcard include/config/HAVE_ARCH_PREL32_RELOCATIONS) \
  /root/lk/include/linux/kern_levels.h \
  /root/lk/include/linux/linkage.h \
    $(wildcard include/config/ARCH_USE_SYM_ANNOTATIONS) \
  /root/lk/include/linux/export.h \
    $(wildcard include/config/MODVERSIONS) \
    $(wildcard include/config/GENDWARFKSYMS) \
  /root/lk/arch/x86/include/asm/linkage.h \
    $(wildcard include/config/CALL_PADDING) \
    $(wildcard include/config/MITIGATION_SLS) \
    $(wildcard include/config/FUNCTION_PADDING_BYTES) \
    $(wildcard include/config/UML) \
  /root/lk/arch/x86/include/asm/ibt.h \
    $(wildcard include/config/X86_KERNEL_IBT) \
  /root/lk/include/linux/ratelimit_types.h \
  /root/lk/include/linux/bits.h \
  /root/lk/include/vdso/bits.h \
  /root/lk/include/uapi/linux/bits.h \
  /root/lk/include/linux/overflow.h \
  /root/lk/include/linux/limits.h \
  /root/lk/include/uapi/linux/limits.h \
  /root/lk/include/vdso/limits.h \
  /root/lk/include/uapi/linux/param.h \
  /root/lk/arch/x86/include/generated/uapi/asm/param.h \
  /root/lk/include/asm-generic/param.h \
    $(wildcard include/config/HZ) \
  /root/lk/include/uapi/asm-generic/param.h \
  /root/lk/include/linux/spinlock_types_raw.h \
    $(wildcard include/config/DEBUG_SPINLOCK) \
    $(wildcard include/config/DEBUG_LOCK_ALLOC) \
  /root/lk/arch/x86/include/asm/spinlock_types.h \
  /root/lk/include/asm-generic/qspinlock_types.h \
    $(wildcard include/config/NR_CPUS) \
  /root/lk/include/asm-generic/qrwlock_types.h \
  /root/lk/arch/x86/include/uapi/asm/byteorder.h \
  /root/lk/include/linux/byteorder/little_endian.h \
  /root/lk/include/uapi/linux/byteorder/little_endian.h \
  /root/lk/include/linux/swab.h \
  /root/lk/include/uapi/linux/swab.h \
  /root/lk/arch/x86/include/uapi/asm/swab.h \
  /root/lk/include/linux/byteorder/generic.h \
  /root/lk/include/linux/lockdep_types.h \
    $(wildcard include/config/PROVE_RAW_LOCK_NESTING) \
    $(wildcard include/config/LOCKDEP) \
    $(wildcard include/config/LOCK_STAT) \
  /root/lk/arch/x86/include/asm/nops.h \
  /root/lk/include/asm-generic/barrier.h \
  /root/lk/include/linux/stat.h \
  /root/lk/arch/x86/include/uapi/asm/stat.h \
  /root/lk/include/uapi/linux/stat.h \
  /root/lk/include/linux/time.h \
    $(wildcard include/config/POSIX_TIMERS) \
  /root/lk/include/linux/cache.h \
    $(wildcard include/config/ARCH_HAS_CACHE_LINE_SIZE) \
  /root/lk/include/uapi/linux/kernel.h \
  /root/lk/include/uapi/linux/sysinfo.h \
  /root/lk/include/vdso/cache.h \
  /root/lk/arch/x86/include/asm/cache.h \
    $(wildcard include/config/X86_L1_CACHE_SHIFT) \
    $(wildcard include/config/X86_INTERNODE_CACHE_SHIFT) \
    $(wildcard include/config/X86_VSMP) \
  /root/lk/include/linux/math64.h \
    $(wildcard include/config/ARCH_SUPPORTS_INT128) \
  /root/lk/include/linux/math.h \
  /root/lk/arch/x86/include/asm/div64.h \
  /root/lk/include/asm-generic/div64.h \
    $(wildcard include/config/CC_OPTIMIZE_FOR_PERFORMANCE) \
  /root/lk/include/vdso/math64.h \
  /root/lk/include/linux/time64.h \
  /root/lk/include/vdso/time64.h \
  /root/lk/include/uapi/linux/time.h \
  /root/lk/include/uapi/linux/time_types.h \
  /root/lk/include/linux/time32.h \
  /root/lk/include/linux/timex.h \
  /root/lk/include/uapi/linux/timex.h \
  /root/lk/arch/x86/include/asm/timex.h \
  /root/lk/arch/x86/include/asm/processor.h \
    $(wildcard include/config/X86_VMX_FEATURE_NAMES) \
    $(wildcard include/config/X86_IOPL_IOPERM) \
    $(wildcard include/config/VM86) \
    $(wildcard include/config/X86_USER_SHADOW_STACK) \
    $(wildcard include/config/X86_DEBUG_FPU) \
    $(wildcard include/config/PARAVIRT_XXL) \
    $(wildcard include/config/CPU_SUP_AMD) \
    $(wildcard include/config/XEN) \
  /root/lk/arch/x86/include/asm/processor-flags.h \
    $(wildcard include/config/MITIGATION_PAGE_TABLE_ISOLATION) \
  /root/lk/arch/x86/include/uapi/asm/processor-flags.h \
  /root/lk/include/linux/mem_encrypt.h \
    $(wildcard include/config/ARCH_HAS_MEM_ENCRYPT) \
    $(wildcard include/config/AMD_MEM_ENCRYPT) \
  /root/lk/arch/x86/include/asm/mem_encrypt.h \
    $(wildcard include/config/X86_MEM_ENCRYPT) \
  /root/lk/include/linux/cc_platform.h \
    $(wildcard include/config/ARCH_HAS_CC_PLATFORM) \
  /root/lk/arch/x86/include/asm/math_emu.h \
  /root/lk/arch/x86/include/asm/ptrace.h \
    $(wildcard include/config/PARAVIRT) \
    $(wildcard include/config/IA32_EMULATION) \
    $(wildcard include/config/X86_DEBUGCTLMSR) \
  /root/lk/arch/x86/include/asm/segment.h \
    $(wildcard include/config/XEN_PV) \
  /root/lk/arch/x86/include/asm/page_types.h \
    $(wildcard include/config/PHYSICAL_START) \
    $(wildcard include/config/PHYSICAL_ALIGN) \
    $(wildcard include/config/DYNAMIC_PHYSICAL_MASK) \
  /root/lk/include/vdso/page.h \
    $(wildcard include/config/PAGE_SHIFT) \
  /root/lk/arch/x86/include/asm/page_64_types.h \
    $(wildcard include/config/KASAN) \
    $(wildcard include/config/RANDOMIZE_BASE) \
  /root/lk/arch/x86/include/asm/kaslr.h \
    $(wildcard include/config/RANDOMIZE_MEMORY) \
  /root/lk/arch/x86/include/uapi/asm/ptrace.h \
  /root/lk/arch/x86/include/uapi/asm/ptrace-abi.h \
  /root/lk/arch/x86/include/asm/paravirt-base.h \
    $(wildcard include/config/PARAVIRT_SPINLOCKS) \
  /root/lk/arch/x86/include/asm/proto.h \
  /root/lk/arch/x86/include/uapi/asm/ldt.h \
  /root/lk/arch/x86/include/uapi/asm/sigcontext.h \
  /root/lk/arch/x86/include/asm/current.h \
  /root/lk/arch/x86/include/asm/percpu.h \
  /root/lk/include/linux/args.h \
  /root/lk/include/asm-generic/percpu.h \
    $(wildcard include/config/DEBUG_PREEMPT) \
    $(wildcard include/config/HAVE_SETUP_PER_CPU_AREA) \
  /root/lk/include/linux/threads.h \
    $(wildcard include/config/BASE_SMALL) \
  /root/lk/include/linux/percpu-defs.h \
    $(wildcard include/config/ARCH_MODULE_NEEDS_WEAK_PER_CPU) \
  /root/lk/arch/x86/include/asm/cpufeatures.h \
  /root/lk/arch/x86/include/asm/cpuid/types.h \
  /root/lk/arch/x86/include/asm/cpuid/leaf_types.h \
  /root/lk/arch/x86/include/asm/page.h \
  /root/lk/arch/x86/include/asm/page_64.h \
    $(wildcard include/config/DEBUG_VIRTUAL) \
    $(wildcard include/config/X86_VSYSCALL_EMULATION) \
  /root/lk/include/linux/kmsan-checks.h \
    $(wildcard include/config/KMSAN) \
  /root/lk/include/linux/mmdebug.h \
    $(wildcard include/config/DEBUG_VM) \
    $(wildcard include/config/DEBUG_VM_IRQSOFF) \
    $(wildcard include/config/DEBUG_VM_PGFLAGS) \
  /root/lk/include/linux/bug.h \
    $(wildcard include/config/BUG_ON_DATA_CORRUPTION) \
  /root/lk/include/linux/range.h \
  /root/lk/include/asm-generic/memory_model.h \
    $(wildcard include/config/FLATMEM) \
    $(wildcard include/config/SPARSEMEM_VMEMMAP) \
    $(wildcard include/config/SPARSEMEM) \
  /root/lk/include/linux/pfn.h \
  /root/lk/include/asm-generic/getorder.h \
  /root/lk/include/linux/log2.h \
    $(wildcard include/config/ARCH_HAS_ILOG2_U32) \
    $(wildcard include/config/ARCH_HAS_ILOG2_U64) \
  /root/lk/include/linux/bitops.h \
  /root/lk/include/linux/typecheck.h \
  /root/lk/include/asm-generic/bitops/generic-non-atomic.h \
  /root/lk/arch/x86/include/asm/bitops.h \
    $(wildcard include/config/X86_CMOV) \
  /root/lk/arch/x86/include/asm/rmwcc.h \
  /root/lk/include/asm-generic/bitops/sched.h \
  /root/lk/arch/x86/include/asm/arch_hweight.h \
  /root/lk/include/asm-generic/bitops/const_hweight.h \
  /root/lk/include/asm-generic/bitops/instrumented-atomic.h \
  /root/lk/include/linux/instrumented.h \
    $(wildcard include/config/DEBUG_ATOMIC) \
    $(wildcard include/config/DEBUG_ATOMIC_LARGEST_ALIGN) \
  /root/lk/include/asm-generic/bitops/instrumented-non-atomic.h \
    $(wildcard include/config/KCSAN_ASSUME_PLAIN_WRITES_ATOMIC) \
  /root/lk/include/asm-generic/bitops/instrumented-lock.h \
  /root/lk/include/asm-generic/bitops/le.h \
  /root/lk/include/asm-generic/bitops/ext2-atomic-setbit.h \
  /root/lk/arch/x86/include/asm/pgtable_types.h \
    $(wildcard include/config/X86_INTEL_MEMORY_PROTECTION_KEYS) \
    $(wildcard include/config/X86_PAE) \
    $(wildcard include/config/MEM_SOFT_DIRTY) \
    $(wildcard include/config/HAVE_ARCH_USERFAULTFD_WP) \
    $(wildcard include/config/PGTABLE_LEVELS) \
    $(wildcard include/config/PROC_FS) \
  /root/lk/arch/x86/include/asm/pgtable_64_types.h \
    $(wildcard include/config/DEBUG_KMAP_LOCAL_FORCE_MAP) \
  /root/lk/arch/x86/include/asm/sparsemem.h \
  /root/lk/arch/x86/include/asm/desc_defs.h \
  /root/lk/arch/x86/include/asm/special_insns.h \
  /root/lk/include/linux/errno.h \
  /root/lk/include/uapi/linux/errno.h \
  /root/lk/arch/x86/include/generated/uapi/asm/errno.h \
  /root/lk/include/uapi/asm-generic/errno.h \
  /root/lk/include/uapi/asm-generic/errno-base.h \
  /root/lk/include/linux/irqflags.h \
    $(wildcard include/config/PROVE_LOCKING) \
    $(wildcard include/config/TRACE_IRQFLAGS) \
    $(wildcard include/config/PREEMPT_RT) \
    $(wildcard include/config/IRQSOFF_TRACER) \
    $(wildcard include/config/PREEMPT_TRACER) \
    $(wildcard include/config/DEBUG_IRQFLAGS) \
    $(wildcard include/config/TRACE_IRQFLAGS_SUPPORT) \
  /root/lk/include/linux/irqflags_types.h \
  /root/lk/include/linux/cleanup.h \
  /root/lk/include/linux/err.h \
  /root/lk/arch/x86/include/asm/irqflags.h \
    $(wildcard include/config/DEBUG_ENTRY) \
  /root/lk/arch/x86/include/asm/nospec-branch.h \
    $(wildcard include/config/CALL_THUNKS_DEBUG) \
    $(wildcard include/config/MITIGATION_CALL_DEPTH_TRACKING) \
    $(wildcard include/config/MITIGATION_IBPB_ENTRY) \
    $(wildcard include/config/BPF_JIT) \
  /root/lk/include/linux/static_key.h \
  /root/lk/include/linux/jump_label.h \
    $(wildcard include/config/HAVE_ARCH_JUMP_LABEL_RELATIVE) \
  /root/lk/arch/x86/include/asm/jump_label.h \
    $(wildcard include/config/HAVE_JUMP_LABEL_HACK) \
  /root/lk/arch/x86/include/asm/msr-index.h \
  /root/lk/arch/x86/include/asm/unwind_hints.h \
  /root/lk/arch/x86/include/asm/orc_types.h \
  /root/lk/arch/x86/include/asm/GEN-for-each-reg.h \
  /root/lk/arch/x86/include/asm/paravirt.h \
  /root/lk/arch/x86/include/asm/paravirt_types.h \
    $(wildcard include/config/ZERO_CALL_USED_REGS) \
  /root/lk/include/linux/cpumask.h \
    $(wildcard include/config/FORCE_NR_CPUS) \
    $(wildcard include/config/HOTPLUG_CPU) \
    $(wildcard include/config/DEBUG_PER_CPU_MAPS) \
    $(wildcard include/config/CPUMASK_OFFSTACK) \
  /root/lk/include/linux/atomic.h \
  /root/lk/arch/x86/include/asm/atomic.h \
  /root/lk/arch/x86/include/asm/cmpxchg.h \
  /root/lk/arch/x86/include/asm/cmpxchg_64.h \
  /root/lk/arch/x86/include/asm/atomic64_64.h \
  /root/lk/include/linux/atomic/atomic-arch-fallback.h \
    $(wildcard include/config/GENERIC_ATOMIC64) \
  /root/lk/include/linux/atomic/atomic-long.h \
  /root/lk/include/linux/atomic/atomic-instrumented.h \
  /root/lk/include/linux/bitmap.h \
  /root/lk/include/linux/align.h \
  /root/lk/include/vdso/align.h \
  /root/lk/include/linux/find.h \
  /root/lk/include/linux/string.h \
    $(wildcard include/config/BINARY_PRINTF) \
  /root/lk/include/linux/array_size.h \
  /root/lk/include/uapi/linux/string.h \
  /root/lk/arch/x86/include/asm/string.h \
  /root/lk/arch/x86/include/asm/string_64.h \
    $(wildcard include/config/ARCH_HAS_UACCESS_FLUSHCACHE) \
  /root/lk/arch/x86/include/asm/shared/string.h \
  /root/lk/include/linux/fortify-string.h \
    $(wildcard include/config/CC_HAS_KASAN_MEMINTRINSIC_PREFIX) \
    $(wildcard include/config/GENERIC_ENTRY) \
  /root/lk/include/linux/bitmap-str.h \
  /root/lk/include/linux/cpumask_types.h \
  /root/lk/include/linux/gfp_types.h \
    $(wildcard include/config/KASAN_HW_TAGS) \
  /root/lk/include/linux/numa.h \
    $(wildcard include/config/NUMA_KEEP_MEMINFO) \
    $(wildcard include/config/NUMA) \
    $(wildcard include/config/HAVE_ARCH_NODE_DEV_GROUP) \
  /root/lk/include/linux/nodemask.h \
    $(wildcard include/config/HIGHMEM) \
  /root/lk/include/linux/minmax.h \
  /root/lk/include/linux/nodemask_types.h \
    $(wildcard include/config/NODES_SHIFT) \
  /root/lk/include/linux/random.h \
    $(wildcard include/config/VMGENID) \
  /root/lk/include/linux/kernel.h \
    $(wildcard include/config/PREEMPT_VOLUNTARY_BUILD) \
    $(wildcard include/config/PREEMPT_DYNAMIC) \
    $(wildcard include/config/HAVE_PREEMPT_DYNAMIC_CALL) \
    $(wildcard include/config/HAVE_PREEMPT_DYNAMIC_KEY) \
    $(wildcard include/config/PREEMPT_) \
    $(wildcard include/config/DEBUG_ATOMIC_SLEEP) \
    $(wildcard include/config/MMU) \
  /root/lk/include/linux/kstrtox.h \
  /root/lk/include/linux/sprintf.h \
  /root/lk/include/linux/trace_printk.h \
  /root/lk/include/linux/instruction_pointer.h \
  /root/lk/include/linux/util_macros.h \
    $(wildcard include/config/FOO_SUSPEND) \
  /root/lk/include/linux/wordpart.h \
  /root/lk/include/uapi/linux/random.h \
  /root/lk/include/uapi/linux/ioctl.h \
  /root/lk/arch/x86/include/generated/uapi/asm/ioctl.h \
  /root/lk/include/asm-generic/ioctl.h \
  /root/lk/include/uapi/asm-generic/ioctl.h \
  /root/lk/include/linux/irqnr.h \
  /root/lk/include/uapi/linux/irqnr.h \
  /root/lk/arch/x86/include/asm/frame.h \
  /root/lk/arch/x86/include/asm/fpu/types.h \
  /root/lk/arch/x86/include/asm/vmxfeatures.h \
  /root/lk/arch/x86/include/asm/vdso/processor.h \
  /root/lk/arch/x86/include/asm/shstk.h \
  /root/lk/include/linux/personality.h \
  /root/lk/include/uapi/linux/personality.h \
  /root/lk/arch/x86/include/asm/tsc.h \
  /root/lk/arch/x86/include/asm/cpufeature.h \
  /root/lk/arch/x86/include/generated/asm/cpufeaturemasks.h \
  /root/lk/arch/x86/include/asm/msr.h \
  /root/lk/arch/x86/include/asm/cpumask.h \
  /root/lk/arch/x86/include/uapi/asm/msr.h \
  /root/lk/arch/x86/include/asm/shared/msr.h \
  /root/lk/include/linux/percpu.h \
    $(wildcard include/config/KMALLOC_PARTITION_CACHES) \
    $(wildcard include/config/PAGE_SIZE_4KB) \
    $(wildcard include/config/NEED_PER_CPU_PAGE_FIRST_CHUNK) \
  /root/lk/include/linux/alloc_tag.h \
    $(wildcard include/config/MEM_ALLOC_PROFILING_DEBUG) \
    $(wildcard include/config/MEM_ALLOC_PROFILING) \
    $(wildcard include/config/MEM_ALLOC_PROFILING_ENABLED_BY_DEFAULT) \
  /root/lk/include/linux/codetag.h \
    $(wildcard include/config/CODE_TAGGING) \
  /root/lk/include/linux/preempt.h \
    $(wildcard include/config/HAS_SEPARATE_PREEMPT_RESCHED_BITS) \
    $(wildcard include/config/PREEMPT_COUNT) \
    $(wildcard include/config/TRACE_PREEMPT_TOGGLE) \
    $(wildcard include/config/PREEMPTION) \
    $(wildcard include/config/PREEMPT_NOTIFIERS) \
    $(wildcard include/config/PREEMPT_NONE) \
    $(wildcard include/config/PREEMPT_VOLUNTARY) \
    $(wildcard include/config/PREEMPT) \
    $(wildcard include/config/PREEMPT_LAZY) \
  /root/lk/arch/x86/include/asm/preempt.h \
  /root/lk/include/linux/smp.h \
    $(wildcard include/config/UP_LATE_INIT) \
    $(wildcard include/config/CSD_LOCK_WAIT_DEBUG) \
  /root/lk/include/linux/smp_types.h \
  /root/lk/include/linux/llist.h \
    $(wildcard include/config/ARCH_HAVE_NMI_SAFE_CMPXCHG) \
  /root/lk/include/linux/thread_info.h \
    $(wildcard include/config/THREAD_INFO_IN_TASK) \
    $(wildcard include/config/ARCH_HAS_PREEMPT_LAZY) \
    $(wildcard include/config/HAVE_ARCH_WITHIN_STACK_FRAMES) \
    $(wildcard include/config/SH) \
  /root/lk/include/linux/restart_block.h \
  /root/lk/arch/x86/include/asm/thread_info.h \
    $(wildcard include/config/X86_FRED) \
    $(wildcard include/config/COMPAT) \
  /root/lk/include/asm-generic/thread_info_tif.h \
  /root/lk/arch/x86/include/asm/smp.h \
    $(wildcard include/config/DEBUG_NMI_SELFTEST) \
  /root/lk/include/linux/sched.h \
    $(wildcard include/config/VIRT_CPU_ACCOUNTING_NATIVE) \
    $(wildcard include/config/SCHED_INFO) \
    $(wildcard include/config/SCHEDSTATS) \
    $(wildcard include/config/SCHED_CORE) \
    $(wildcard include/config/FAIR_GROUP_SCHED) \
    $(wildcard include/config/RT_GROUP_SCHED) \
    $(wildcard include/config/RT_MUTEXES) \
    $(wildcard include/config/UCLAMP_TASK) \
    $(wildcard include/config/UCLAMP_BUCKETS_COUNT) \
    $(wildcard include/config/KMAP_LOCAL) \
    $(wildcard include/config/SCHED_CLASS_EXT) \
    $(wildcard include/config/CGROUP_SCHED) \
    $(wildcard include/config/CFS_BANDWIDTH) \
    $(wildcard include/config/BLK_DEV_IO_TRACE) \
    $(wildcard include/config/PREEMPT_RCU) \
    $(wildcard include/config/TASKS_RCU) \
    $(wildcard include/config/TASKS_TRACE_RCU) \
    $(wildcard include/config/TRIVIAL_PREEMPT_RCU) \
    $(wildcard include/config/MEMCG_V1) \
    $(wildcard include/config/LRU_GEN) \
    $(wildcard include/config/COMPAT_BRK) \
    $(wildcard include/config/CGROUPS) \
    $(wildcard include/config/BLK_CGROUP) \
    $(wildcard include/config/PSI) \
    $(wildcard include/config/PAGE_OWNER) \
    $(wildcard include/config/EVENTFD) \
    $(wildcard include/config/ARCH_HAS_CPU_PASID) \
    $(wildcard include/config/X86_BUS_LOCK_DETECT) \
    $(wildcard include/config/TASK_DELAY_ACCT) \
    $(wildcard include/config/STACKPROTECTOR) \
    $(wildcard include/config/ARCH_HAS_SCALED_CPUTIME) \
    $(wildcard include/config/VIRT_CPU_ACCOUNTING_GEN) \
    $(wildcard include/config/NO_HZ_FULL) \
    $(wildcard include/config/POSIX_CPUTIMERS) \
    $(wildcard include/config/POSIX_CPU_TIMERS_TASK_WORK) \
    $(wildcard include/config/KEYS) \
    $(wildcard include/config/SYSVIPC) \
    $(wildcard include/config/DETECT_HUNG_TASK) \
    $(wildcard include/config/IO_URING) \
    $(wildcard include/config/AUDIT) \
    $(wildcard include/config/AUDITSYSCALL) \
    $(wildcard include/config/DETECT_HUNG_TASK_BLOCKER) \
    $(wildcard include/config/UBSAN) \
    $(wildcard include/config/UBSAN_TRAP) \
    $(wildcard include/config/COMPACTION) \
    $(wildcard include/config/TASK_XACCT) \
    $(wildcard include/config/CPUSETS) \
    $(wildcard include/config/X86_CPU_RESCTRL) \
    $(wildcard include/config/PERF_EVENTS) \
    $(wildcard include/config/NUMA_BALANCING) \
    $(wildcard include/config/SCHED_CACHE) \
    $(wildcard include/config/ARCH_HAS_LAZY_MMU_MODE) \
    $(wildcard include/config/FAULT_INJECTION) \
    $(wildcard include/config/LATENCYTOP) \
    $(wildcard include/config/FUNCTION_GRAPH_TRACER) \
    $(wildcard include/config/MEMCG) \
    $(wildcard include/config/UPROBES) \
    $(wildcard include/config/BCACHE) \
    $(wildcard include/config/VMAP_STACK) \
    $(wildcard include/config/SECURITY) \
    $(wildcard include/config/BPF_SYSCALL) \
    $(wildcard include/config/KSTACK_ERASE) \
    $(wildcard include/config/KSTACK_ERASE_METRICS) \
    $(wildcard include/config/X86_MCE) \
    $(wildcard include/config/KRETPROBES) \
    $(wildcard include/config/RETHOOK) \
    $(wildcard include/config/ARCH_HAS_PARANOID_L1D_FLUSH) \
    $(wildcard include/config/RV) \
    $(wildcard include/config/RV_PER_TASK_MONITORS) \
    $(wildcard include/config/USER_EVENTS) \
    $(wildcard include/config/UNWIND_USER) \
    $(wildcard include/config/SCHED_PROXY_EXEC) \
    $(wildcard include/config/SCHED_MM_CID) \
  /root/lk/include/uapi/linux/sched.h \
  /root/lk/include/linux/futex_types.h \
    $(wildcard include/config/FUTEX) \
    $(wildcard include/config/FUTEX_PRIVATE_HASH) \
    $(wildcard include/config/FUTEX_ROBUST_UNLOCK) \
  /root/lk/include/linux/mutex_types.h \
    $(wildcard include/config/MUTEX_SPIN_ON_OWNER) \
    $(wildcard include/config/DEBUG_MUTEXES) \
  /root/lk/include/linux/osq_lock.h \
  /root/lk/include/linux/spinlock_types.h \
  /root/lk/include/linux/rwlock_types.h \
  /root/lk/include/linux/pid_types.h \
  /root/lk/include/linux/sem_types.h \
  /root/lk/include/linux/shm.h \
  /root/lk/arch/x86/include/asm/shmparam.h \
  /root/lk/include/linux/kmsan_types.h \
  /root/lk/include/linux/plist_types.h \
  /root/lk/include/linux/hrtimer_types.h \
  /root/lk/include/linux/timerqueue_types.h \
  /root/lk/include/linux/rbtree_types.h \
  /root/lk/include/linux/timer_types.h \
  /root/lk/include/linux/seccomp_types.h \
    $(wildcard include/config/SECCOMP) \
  /root/lk/include/linux/refcount_types.h \
  /root/lk/include/linux/resource.h \
  /root/lk/include/uapi/linux/resource.h \
  /root/lk/arch/x86/include/generated/uapi/asm/resource.h \
  /root/lk/include/asm-generic/resource.h \
  /root/lk/include/uapi/asm-generic/resource.h \
  /root/lk/include/linux/latencytop.h \
  /root/lk/include/linux/sched/prio.h \
  /root/lk/include/linux/sched/types.h \
  /root/lk/include/linux/signal_types.h \
    $(wildcard include/config/OLD_SIGACTION) \
  /root/lk/include/uapi/linux/signal.h \
  /root/lk/arch/x86/include/asm/signal.h \
  /root/lk/arch/x86/include/uapi/asm/signal.h \
  /root/lk/include/uapi/asm-generic/signal-defs.h \
  /root/lk/arch/x86/include/uapi/asm/siginfo.h \
  /root/lk/include/uapi/asm-generic/siginfo.h \
  /root/lk/include/linux/spinlock.h \
  /root/lk/include/linux/interrupt_rc.h \
  /root/lk/include/linux/processor.h \
  /root/lk/include/linux/bottom_half.h \
  /root/lk/include/linux/lockdep.h \
    $(wildcard include/config/DEBUG_LOCKING_API_SELFTESTS) \
  /root/lk/arch/x86/include/generated/asm/mmiowb.h \
  /root/lk/include/asm-generic/mmiowb.h \
    $(wildcard include/config/MMIOWB) \
  /root/lk/arch/x86/include/asm/spinlock.h \
  /root/lk/arch/x86/include/asm/qspinlock.h \
  /root/lk/arch/x86/include/asm/paravirt-spinlock.h \
  /root/lk/include/asm-generic/qspinlock.h \
    $(wildcard include/config/QUEUED_SPINLOCKS_TRACE_CONTENDED_RELEASE) \
  /root/lk/include/linux/tracepoint-defs.h \
  /root/lk/arch/x86/include/asm/qrwlock.h \
  /root/lk/include/asm-generic/qrwlock.h \
  /root/lk/include/linux/rwlock.h \
  /root/lk/include/linux/spinlock_api_smp.h \
    $(wildcard include/config/INLINE_SPIN_LOCK) \
    $(wildcard include/config/INLINE_SPIN_LOCK_BH) \
    $(wildcard include/config/INLINE_SPIN_LOCK_IRQ) \
    $(wildcard include/config/INLINE_SPIN_LOCK_IRQSAVE) \
    $(wildcard include/config/INLINE_SPIN_TRYLOCK) \
    $(wildcard include/config/INLINE_SPIN_TRYLOCK_BH) \
    $(wildcard include/config/UNINLINE_SPIN_UNLOCK) \
    $(wildcard include/config/INLINE_SPIN_UNLOCK_BH) \
    $(wildcard include/config/INLINE_SPIN_UNLOCK_IRQ) \
    $(wildcard include/config/INLINE_SPIN_UNLOCK_IRQRESTORE) \
    $(wildcard include/config/GENERIC_LOCKBREAK) \
  /root/lk/include/linux/rwlock_api_smp.h \
    $(wildcard include/config/INLINE_READ_LOCK) \
    $(wildcard include/config/INLINE_WRITE_LOCK) \
    $(wildcard include/config/INLINE_READ_LOCK_BH) \
    $(wildcard include/config/INLINE_WRITE_LOCK_BH) \
    $(wildcard include/config/INLINE_READ_LOCK_IRQ) \
    $(wildcard include/config/INLINE_WRITE_LOCK_IRQ) \
    $(wildcard include/config/INLINE_READ_LOCK_IRQSAVE) \
    $(wildcard include/config/INLINE_WRITE_LOCK_IRQSAVE) \
    $(wildcard include/config/INLINE_READ_TRYLOCK) \
    $(wildcard include/config/INLINE_WRITE_TRYLOCK) \
    $(wildcard include/config/INLINE_READ_UNLOCK) \
    $(wildcard include/config/INLINE_WRITE_UNLOCK) \
    $(wildcard include/config/INLINE_READ_UNLOCK_BH) \
    $(wildcard include/config/INLINE_WRITE_UNLOCK_BH) \
    $(wildcard include/config/INLINE_READ_UNLOCK_IRQ) \
    $(wildcard include/config/INLINE_WRITE_UNLOCK_IRQ) \
    $(wildcard include/config/INLINE_READ_UNLOCK_IRQRESTORE) \
    $(wildcard include/config/INLINE_WRITE_UNLOCK_IRQRESTORE) \
  /root/lk/include/linux/syscall_user_dispatch_types.h \
    $(wildcard include/config/SYSCALL_USER_DISPATCH) \
  /root/lk/include/linux/mm_types_task.h \
    $(wildcard include/config/ARCH_WANT_BATCHED_UNMAP_TLB_FLUSH) \
  /root/lk/arch/x86/include/asm/tlbbatch.h \
  /root/lk/include/linux/netdevice_xmit.h \
    $(wildcard include/config/NET_ACT_MIRRED) \
    $(wildcard include/config/NET_EGRESS) \
    $(wildcard include/config/NETFILTER) \
  /root/lk/include/linux/task_io_accounting.h \
    $(wildcard include/config/TASK_IO_ACCOUNTING) \
  /root/lk/include/linux/posix-timers_types.h \
  /root/lk/include/linux/rseq_types.h \
    $(wildcard include/config/RSEQ) \
    $(wildcard include/config/RSEQ_SLICE_EXTENSION) \
  /root/lk/include/linux/irq_work_types.h \
  /root/lk/include/linux/workqueue_types.h \
  /root/lk/include/linux/seqlock_types.h \
  /root/lk/include/linux/kcsan.h \
  /root/lk/include/linux/rv.h \
    $(wildcard include/config/RV_LTL_MONITOR) \
    $(wildcard include/config/RV_HA_MONITOR) \
    $(wildcard include/config/RV_REACTORS) \
  /root/lk/include/linux/uidgid_types.h \
  /root/lk/include/linux/unwind_deferred_types.h \
  /root/lk/arch/x86/include/generated/asm/kmap_size.h \
  /root/lk/include/asm-generic/kmap_size.h \
    $(wildcard include/config/DEBUG_KMAP_LOCAL) \
  /root/lk/include/generated/rq-offsets.h \
  /root/lk/include/linux/sched/ext.h \
    $(wildcard include/config/EXT_SUB_SCHED) \
    $(wildcard include/config/EXT_GROUP_SCHED) \
  /root/lk/include/vdso/time32.h \
  /root/lk/include/vdso/time.h \
  /root/lk/include/linux/uidgid.h \
    $(wildcard include/config/MULTIUSER) \
    $(wildcard include/config/USER_NS) \
  /root/lk/include/linux/highuid.h \
  /root/lk/include/linux/buildid.h \
    $(wildcard include/config/VMCORE_INFO) \
  /root/lk/include/linux/kmod.h \
  /root/lk/include/linux/umh.h \
  /root/lk/include/linux/gfp.h \
    $(wildcard include/config/ZONE_DMA) \
    $(wildcard include/config/ZONE_DMA32) \
    $(wildcard include/config/ZONE_DEVICE) \
    $(wildcard include/config/CONTIG_ALLOC) \
  /root/lk/include/linux/mmzone.h \
    $(wildcard include/config/ARCH_FORCE_MAX_ORDER) \
    $(wildcard include/config/PAGE_BLOCK_MAX_ORDER) \
    $(wildcard include/config/HAVE_GIGANTIC_FOLIOS) \
    $(wildcard include/config/HUGETLB_PAGE) \
    $(wildcard include/config/HUGETLB_PAGE_OPTIMIZE_VMEMMAP) \
    $(wildcard include/config/CMA) \
    $(wildcard include/config/MEMORY_ISOLATION) \
    $(wildcard include/config/ZSMALLOC) \
    $(wildcard include/config/UNACCEPTED_MEMORY) \
    $(wildcard include/config/IOMMU_SUPPORT) \
    $(wildcard include/config/SWAP) \
    $(wildcard include/config/TRANSPARENT_HUGEPAGE) \
    $(wildcard include/config/LRU_GEN_STATS) \
    $(wildcard include/config/LRU_GEN_WALKS_MMU) \
    $(wildcard include/config/MEMORY_FAILURE) \
    $(wildcard include/config/PAGE_EXTENSION) \
    $(wildcard include/config/DEFERRED_STRUCT_PAGE_INIT) \
    $(wildcard include/config/HAVE_MEMORYLESS_NODES) \
    $(wildcard include/config/SPARSEMEM_EXTREME) \
    $(wildcard include/config/SPARSEMEM_VMEMMAP_PREINIT) \
    $(wildcard include/config/HAVE_ARCH_PFN_VALID) \
  /root/lk/include/linux/list_nulls.h \
  /root/lk/include/linux/wait.h \
  /root/lk/include/linux/seqlock.h \
    $(wildcard include/config/CC_IS_GCC) \
    $(wildcard include/config/GCC_VERSION) \
    $(wildcard include/config/UBSAN_ALIGNMENT) \
  /root/lk/include/linux/mutex.h \
  /root/lk/include/linux/debug_locks.h \
  /root/lk/include/linux/pageblock-flags.h \
    $(wildcard include/config/HUGETLB_PAGE_SIZE_VARIABLE) \
  /root/lk/include/linux/page-flags-layout.h \
  /root/lk/include/generated/bounds.h \
  /root/lk/include/linux/mm_types.h \
    $(wildcard include/config/HAVE_ALIGNED_STRUCT_PAGE) \
    $(wildcard include/config/SLAB_OBJ_EXT) \
    $(wildcard include/config/HUGETLB_PMD_PAGE_TABLE_SHARING) \
    $(wildcard include/config/SLAB_FREELIST_HARDENED) \
    $(wildcard include/config/USERFAULTFD) \
    $(wildcard include/config/ANON_VMA_NAME) \
    $(wildcard include/config/PER_VMA_LOCK) \
    $(wildcard include/config/HAVE_ARCH_COMPAT_MMAP_BASES) \
    $(wildcard include/config/MEMBARRIER) \
    $(wildcard include/config/ARCH_HAS_ELF_CORE_EFLAGS) \
    $(wildcard include/config/AIO) \
    $(wildcard include/config/MMU_NOTIFIER) \
    $(wildcard include/config/SPLIT_PMD_PTLOCKS) \
    $(wildcard include/config/IOMMU_MM_DATA) \
    $(wildcard include/config/KSM) \
    $(wildcard include/config/MM_ID) \
    $(wildcard include/config/CORE_DUMP_DEFAULT_ELF_HEADERS) \
  /root/lk/include/linux/auxvec.h \
  /root/lk/include/uapi/linux/auxvec.h \
  /root/lk/arch/x86/include/uapi/asm/auxvec.h \
  /root/lk/include/linux/kref.h \
  /root/lk/include/linux/refcount.h \
  /root/lk/include/linux/rbtree.h \
  /root/lk/include/linux/rcupdate.h \
    $(wildcard include/config/TINY_RCU) \
    $(wildcard include/config/RCU_STRICT_GRACE_PERIOD) \
    $(wildcard include/config/RCU_LAZY) \
    $(wildcard include/config/RCU_STALL_COMMON) \
    $(wildcard include/config/VIRT_XFER_TO_GUEST_WORK) \
    $(wildcard include/config/RCU_NOCB_CPU) \
    $(wildcard include/config/TASKS_RCU_GENERIC) \
    $(wildcard include/config/TASKS_RUDE_RCU) \
    $(wildcard include/config/TREE_RCU) \
    $(wildcard include/config/DEBUG_OBJECTS_RCU_HEAD) \
    $(wildcard include/config/PROVE_RCU) \
    $(wildcard include/config/ARCH_WEAK_RELEASE_ACQUIRE) \
  /root/lk/include/linux/context_tracking_irq.h \
    $(wildcard include/config/CONTEXT_TRACKING_IDLE) \
  /root/lk/include/linux/rcutree.h \
  /root/lk/include/linux/maple_tree.h \
    $(wildcard include/config/DEBUG_MAPLE_TREE) \
  /root/lk/include/linux/rwsem.h \
    $(wildcard include/config/RWSEM_SPIN_ON_OWNER) \
    $(wildcard include/config/DEBUG_RWSEMS) \
  /root/lk/include/linux/completion.h \
  /root/lk/include/linux/swait.h \
  /root/lk/include/linux/uprobes.h \
  /root/lk/include/linux/timer.h \
    $(wildcard include/config/DEBUG_OBJECTS_TIMERS) \
    $(wildcard include/config/NO_HZ_COMMON) \
  /root/lk/include/linux/ktime.h \
  /root/lk/include/linux/jiffies.h \
  /root/lk/include/vdso/jiffies.h \
  /root/lk/include/generated/timeconst.h \
  /root/lk/include/vdso/ktime.h \
  /root/lk/include/linux/timekeeping.h \
    $(wildcard include/config/POSIX_AUX_CLOCKS) \
    $(wildcard include/config/GENERIC_CMOS_UPDATE) \
  /root/lk/include/linux/clocksource_ids.h \
  /root/lk/include/linux/debugobjects.h \
    $(wildcard include/config/DEBUG_OBJECTS) \
    $(wildcard include/config/DEBUG_OBJECTS_FREE) \
  /root/lk/include/linux/workqueue.h \
    $(wildcard include/config/DEBUG_OBJECTS_WORK) \
    $(wildcard include/config/FREEZER) \
    $(wildcard include/config/WQ_WATCHDOG) \
  /root/lk/include/linux/percpu_counter.h \
  /root/lk/arch/x86/include/asm/mmu.h \
    $(wildcard include/config/MODIFY_LDT_SYSCALL) \
    $(wildcard include/config/ADDRESS_MASKING) \
    $(wildcard include/config/BROADCAST_TLB_FLUSH) \
  /root/lk/include/linux/page-flags.h \
    $(wildcard include/config/PAGE_IDLE_FLAG) \
    $(wildcard include/config/ARCH_USES_PG_ARCH_2) \
    $(wildcard include/config/ARCH_USES_PG_ARCH_3) \
    $(wildcard include/config/MIGRATION) \
  /root/lk/include/linux/local_lock.h \
  /root/lk/include/linux/local_lock_internal.h \
  /root/lk/include/linux/zswap.h \
    $(wildcard include/config/ZSWAP) \
  /root/lk/include/linux/sizes.h \
  /root/lk/include/linux/memory_hotplug.h \
    $(wildcard include/config/ARCH_HAS_ADD_PAGES) \
    $(wildcard include/config/MEMORY_HOTREMOVE) \
  /root/lk/include/linux/notifier.h \
  /root/lk/include/linux/srcu.h \
    $(wildcard include/config/TINY_SRCU) \
    $(wildcard include/config/NEED_SRCU_NMI_SAFE) \
  /root/lk/include/linux/rculist.h \
    $(wildcard include/config/PROVE_RCU_LIST) \
  /root/lk/include/linux/rcu_segcblist.h \
  /root/lk/include/linux/srcutree.h \
  /root/lk/include/linux/rcu_node_tree.h \
    $(wildcard include/config/RCU_FANOUT) \
    $(wildcard include/config/RCU_FANOUT_LEAF) \
  /root/lk/arch/x86/include/generated/asm/mmzone.h \
  /root/lk/include/asm-generic/mmzone.h \
  /root/lk/include/linux/topology.h \
    $(wildcard include/config/USE_PERCPU_NUMA_NODE_ID) \
    $(wildcard include/config/SCHED_SMT) \
    $(wildcard include/config/GENERIC_ARCH_TOPOLOGY) \
  /root/lk/include/linux/arch_topology.h \
  /root/lk/arch/x86/include/asm/topology.h \
    $(wildcard include/config/X86_LOCAL_APIC) \
    $(wildcard include/config/SCHED_MC_PRIO) \
  /root/lk/arch/x86/include/asm/mpspec.h \
    $(wildcard include/config/EISA) \
    $(wildcard include/config/X86_MPPARSE) \
  /root/lk/arch/x86/include/asm/mpspec_def.h \
  /root/lk/arch/x86/include/asm/x86_init.h \
  /root/lk/arch/x86/include/asm/apicdef.h \
  /root/lk/include/asm-generic/topology.h \
  /root/lk/include/linux/cpu_smt.h \
    $(wildcard include/config/HOTPLUG_SMT) \
  /root/lk/include/linux/sysctl.h \
    $(wildcard include/config/SYSCTL) \
  /root/lk/include/uapi/linux/sysctl.h \
  /root/lk/include/linux/elf.h \
    $(wildcard include/config/ARCH_HAVE_EXTRA_ELF_NOTES) \
    $(wildcard include/config/ARCH_USE_GNU_PROPERTY) \
    $(wildcard include/config/ARCH_HAVE_ELF_PROT) \
  /root/lk/arch/x86/include/asm/elf.h \
    $(wildcard include/config/X86_X32_ABI) \
  /root/lk/arch/x86/include/asm/ia32.h \
  /root/lk/include/linux/compat.h \
    $(wildcard include/config/ARCH_HAS_SYSCALL_WRAPPER) \
    $(wildcard include/config/COMPAT_OLD_SIGACTION) \
    $(wildcard include/config/HARDENED_USERCOPY) \
    $(wildcard include/config/ODD_RT_SIGACTION) \
  /root/lk/include/linux/sem.h \
  /root/lk/include/uapi/linux/sem.h \
  /root/lk/include/linux/ipc.h \
  /root/lk/include/linux/rhashtable-types.h \
  /root/lk/include/uapi/linux/ipc.h \
  /root/lk/arch/x86/include/generated/uapi/asm/ipcbuf.h \
  /root/lk/include/uapi/asm-generic/ipcbuf.h \
  /root/lk/arch/x86/include/uapi/asm/sembuf.h \
  /root/lk/include/linux/socket.h \
  /root/lk/arch/x86/include/generated/uapi/asm/socket.h \
  /root/lk/include/uapi/asm-generic/socket.h \
  /root/lk/arch/x86/include/generated/uapi/asm/sockios.h \
  /root/lk/include/uapi/asm-generic/sockios.h \
  /root/lk/include/uapi/linux/sockios.h \
  /root/lk/include/linux/uio.h \
    $(wildcard include/config/ARCH_HAS_COPY_MC) \
  /root/lk/include/linux/ucopysize.h \
    $(wildcard include/config/HARDENED_USERCOPY_DEFAULT_ON) \
  /root/lk/include/uapi/linux/uio.h \
  /root/lk/include/uapi/linux/socket.h \
  /root/lk/include/uapi/linux/if.h \
  /root/lk/include/uapi/linux/libc-compat.h \
  /root/lk/include/uapi/linux/hdlc/ioctl.h \
  /root/lk/include/linux/fs.h \
    $(wildcard include/config/FANOTIFY_ACCESS_PERMISSIONS) \
    $(wildcard include/config/FS_POSIX_ACL) \
    $(wildcard include/config/CGROUP_WRITEBACK) \
    $(wildcard include/config/IMA) \
    $(wildcard include/config/FILE_LOCKING) \
    $(wildcard include/config/FSNOTIFY) \
    $(wildcard include/config/EPOLL) \
    $(wildcard include/config/FS_DAX) \
    $(wildcard include/config/BLOCK) \
    $(wildcard include/config/UNICODE) \
  /root/lk/include/linux/fs/super.h \
  /root/lk/include/linux/fs/super_types.h \
    $(wildcard include/config/QUOTA) \
    $(wildcard include/config/FS_ENCRYPTION) \
    $(wildcard include/config/FS_VERITY) \
  /root/lk/include/linux/fs_dirent.h \
  /root/lk/include/linux/errseq.h \
  /root/lk/include/linux/list_lru.h \
  /root/lk/include/linux/shrinker.h \
    $(wildcard include/config/SHRINKER_DEBUG) \
  /root/lk/include/linux/xarray.h \
    $(wildcard include/config/XARRAY_MULTI) \
  /root/lk/include/linux/sched/mm.h \
    $(wildcard include/config/MMU_LAZY_TLB_REFCOUNT) \
    $(wildcard include/config/ARCH_HAS_MEMBARRIER_CALLBACKS) \
    $(wildcard include/config/ARCH_HAS_SYNC_CORE_BEFORE_USERMODE) \
  /root/lk/include/linux/sync_core.h \
    $(wildcard include/config/ARCH_HAS_PREPARE_SYNC_CORE_CMD) \
  /root/lk/arch/x86/include/asm/sync_core.h \
  /root/lk/include/linux/sched/coredump.h \
  /root/lk/include/linux/list_bl.h \
  /root/lk/include/linux/bit_spinlock.h \
  /root/lk/include/linux/uuid.h \
  /root/lk/include/linux/percpu-rwsem.h \
  /root/lk/include/linux/rcuwait.h \
  /root/lk/include/linux/sched/signal.h \
    $(wildcard include/config/SCHED_AUTOGROUP) \
    $(wildcard include/config/BSD_PROCESS_ACCT) \
    $(wildcard include/config/TASKSTATS) \
    $(wildcard include/config/STACK_GROWSUP) \
  /root/lk/include/linux/signal.h \
    $(wildcard include/config/DYNAMIC_SIGFRAME) \
  /root/lk/include/linux/sched/jobctl.h \
  /root/lk/include/linux/sched/task.h \
    $(wildcard include/config/HAVE_EXIT_THREAD) \
    $(wildcard include/config/ARCH_WANTS_DYNAMIC_TASK_STRUCT) \
    $(wildcard include/config/HAVE_ARCH_THREAD_STRUCT_WHITELIST) \
  /root/lk/include/linux/uaccess.h \
    $(wildcard include/config/ARCH_HAS_SUBPAGE_FAULTS) \
    $(wildcard include/config/ARCH_MEMORY_ORDER_TSO) \
  /root/lk/include/linux/fault-inject-usercopy.h \
    $(wildcard include/config/FAULT_INJECTION_USERCOPY) \
  /root/lk/include/linux/nospec.h \
  /root/lk/arch/x86/include/asm/uaccess.h \
    $(wildcard include/config/CC_HAS_ASM_GOTO_OUTPUT) \
    $(wildcard include/config/CC_HAS_ASM_GOTO_TIED_OUTPUT) \
    $(wildcard include/config/X86_INTEL_USERCOPY) \
  /root/lk/include/linux/mmap_lock.h \
  /root/lk/arch/x86/include/asm/smap.h \
  /root/lk/arch/x86/include/asm/extable.h \
  /root/lk/arch/x86/include/asm/tlbflush.h \
  /root/lk/include/linux/mmu_notifier.h \
  /root/lk/include/linux/interval_tree.h \
  /root/lk/arch/x86/include/asm/invpcid.h \
  /root/lk/arch/x86/include/asm/pti.h \
  /root/lk/arch/x86/include/asm/pgtable.h \
    $(wildcard include/config/DEBUG_WX) \
    $(wildcard include/config/HAVE_ARCH_TRANSPARENT_HUGEPAGE_PUD) \
    $(wildcard include/config/ARCH_SUPPORTS_PMD_PFNMAP) \
    $(wildcard include/config/ARCH_SUPPORTS_PUD_PFNMAP) \
    $(wildcard include/config/HAVE_ARCH_SOFT_DIRTY) \
    $(wildcard include/config/ARCH_HAS_PTE_PROTNONE) \
    $(wildcard include/config/ARCH_HAS_PMD_SOFTLEAVES) \
    $(wildcard include/config/PAGE_TABLE_CHECK) \
    $(wildcard include/config/X86_SGX) \
  /root/lk/arch/x86/include/asm/pkru.h \
  /root/lk/arch/x86/include/asm/fpu/api.h \
  /root/lk/arch/x86/include/asm/coco.h \
  /root/lk/include/asm-generic/pgtable_uffd.h \
    $(wildcard include/config/PTE_MARKER_UFFD_WP) \
  /root/lk/include/linux/page_table_check.h \
  /root/lk/arch/x86/include/asm/pgtable_64.h \
  /root/lk/arch/x86/include/asm/fixmap.h \
    $(wildcard include/config/PROVIDE_OHCI1394_DMA_INIT) \
    $(wildcard include/config/X86_IO_APIC) \
    $(wildcard include/config/PCI_MMCONFIG) \
    $(wildcard include/config/ACPI_APEI_GHES) \
    $(wildcard include/config/INTEL_TXT) \
  /root/lk/arch/x86/include/uapi/asm/vsyscall.h \
  /root/lk/include/asm-generic/fixmap.h \
  /root/lk/arch/x86/include/asm/pgtable-invert.h \
  /root/lk/arch/x86/include/asm/uaccess_64.h \
  /root/lk/include/asm-generic/access_ok.h \
    $(wildcard include/config/ALTERNATE_USER_ADDRESS_SPACE) \
  /root/lk/include/linux/cred.h \
  /root/lk/include/linux/capability.h \
  /root/lk/include/uapi/linux/capability.h \
  /root/lk/include/linux/key.h \
    $(wildcard include/config/KEY_NOTIFICATIONS) \
    $(wildcard include/config/NET) \
  /root/lk/include/linux/assoc_array.h \
    $(wildcard include/config/ASSOCIATIVE_ARRAY) \
  /root/lk/include/linux/sched/user.h \
    $(wildcard include/config/VFIO_PCI_ZDEV_KVM) \
    $(wildcard include/config/IOMMUFD) \
    $(wildcard include/config/SECRETMEM) \
    $(wildcard include/config/WATCH_QUEUE) \
  /root/lk/include/linux/ratelimit.h \
  /root/lk/include/linux/pid.h \
  /root/lk/include/linux/posix-timers.h \
  /root/lk/include/linux/alarmtimer.h \
    $(wildcard include/config/RTC_CLASS) \
  /root/lk/include/linux/hrtimer.h \
    $(wildcard include/config/HIGH_RES_TIMERS) \
    $(wildcard include/config/TIME_LOW_RES) \
    $(wildcard include/config/TIMERFD) \
  /root/lk/include/linux/hrtimer_rearm.h \
    $(wildcard include/config/HRTIMER_REARM_DEFERRED) \
  /root/lk/include/linux/timerqueue.h \
  /root/lk/include/linux/rcuref.h \
  /root/lk/include/linux/rcu_sync.h \
  /root/lk/include/linux/quota.h \
    $(wildcard include/config/QUOTA_NETLINK_INTERFACE) \
  /root/lk/include/uapi/linux/dqblk_xfs.h \
  /root/lk/include/linux/dqblk_v1.h \
  /root/lk/include/linux/dqblk_v2.h \
  /root/lk/include/linux/dqblk_qtree.h \
  /root/lk/include/linux/projid.h \
  /root/lk/include/uapi/linux/quota.h \
  /root/lk/include/linux/unicode.h \
  /root/lk/include/linux/dcache.h \
  /root/lk/include/linux/rculist_bl.h \
  /root/lk/include/linux/lockref.h \
    $(wildcard include/config/ARCH_USE_CMPXCHG_LOCKREF) \
  /root/lk/include/linux/stringhash.h \
    $(wildcard include/config/DCACHE_WORD_ACCESS) \
  /root/lk/include/linux/hash.h \
    $(wildcard include/config/HAVE_ARCH_HASH) \
  /root/lk/include/linux/vfsdebug.h \
    $(wildcard include/config/DEBUG_VFS) \
  /root/lk/include/linux/wait_bit.h \
  /root/lk/include/linux/kdev_t.h \
  /root/lk/include/uapi/linux/kdev_t.h \
  /root/lk/include/linux/path.h \
  /root/lk/include/linux/radix-tree.h \
  /root/lk/include/linux/semaphore.h \
  /root/lk/include/linux/fcntl.h \
    $(wildcard include/config/ARCH_32BIT_OFF_T) \
  /root/lk/include/uapi/linux/fcntl.h \
  /root/lk/arch/x86/include/generated/uapi/asm/fcntl.h \
  /root/lk/include/uapi/asm-generic/fcntl.h \
  /root/lk/include/uapi/linux/openat2.h \
  /root/lk/include/linux/migrate_mode.h \
  /root/lk/include/linux/delayed_call.h \
  /root/lk/include/linux/ioprio.h \
  /root/lk/include/linux/sched/rt.h \
  /root/lk/include/linux/iocontext.h \
    $(wildcard include/config/BLK_ICQ) \
  /root/lk/include/uapi/linux/ioprio.h \
  /root/lk/include/linux/mount.h \
  /root/lk/include/linux/mnt_idmapping.h \
  /root/lk/include/linux/slab.h \
    $(wildcard include/config/FAILSLAB) \
    $(wildcard include/config/KFENCE) \
    $(wildcard include/config/SLUB_TINY) \
    $(wildcard include/config/SLUB_DEBUG) \
    $(wildcard include/config/KMALLOC_PARTITION_RANDOM) \
    $(wildcard include/config/KMALLOC_PARTITION_TYPED) \
    $(wildcard include/config/SLAB_BUCKETS) \
  /root/lk/include/linux/percpu-refcount.h \
  /root/lk/include/linux/kasan.h \
    $(wildcard include/config/KASAN_STACK) \
    $(wildcard include/config/KASAN_VMALLOC) \
  /root/lk/include/linux/kasan-enabled.h \
    $(wildcard include/config/ARCH_DEFER_KASAN) \
  /root/lk/include/linux/kasan-tags.h \
  /root/lk/include/linux/rw_hint.h \
  /root/lk/include/linux/file_ref.h \
  /root/lk/include/uapi/linux/fs.h \
  /root/lk/include/uapi/linux/aio_abi.h \
  /root/lk/include/uapi/linux/unistd.h \
  /root/lk/arch/x86/include/asm/unistd.h \
  /root/lk/arch/x86/include/uapi/asm/unistd.h \
  /root/lk/arch/x86/include/generated/uapi/asm/unistd_64.h \
  /root/lk/arch/x86/include/generated/asm/unistd_64_x32.h \
  /root/lk/arch/x86/include/generated/asm/unistd_32_ia32.h \
  /root/lk/arch/x86/include/asm/compat.h \
  /root/lk/include/linux/sched/task_stack.h \
    $(wildcard include/config/DEBUG_STACK_USAGE) \
  /root/lk/include/uapi/linux/magic.h \
  /root/lk/arch/x86/include/asm/user32.h \
  /root/lk/include/asm-generic/compat.h \
    $(wildcard include/config/COMPAT_FOR_U64_ALIGNMENT) \
  /root/lk/arch/x86/include/asm/syscall_wrapper.h \
  /root/lk/arch/x86/include/asm/user.h \
  /root/lk/arch/x86/include/asm/user_64.h \
  /root/lk/arch/x86/include/asm/fsgsbase.h \
  /root/lk/arch/x86/include/asm/vdso.h \
  /root/lk/include/uapi/linux/elf.h \
  /root/lk/include/uapi/linux/elf-em.h \
  /root/lk/include/linux/kobject.h \
    $(wildcard include/config/UEVENT_HELPER) \
    $(wildcard include/config/DEBUG_KOBJECT_RELEASE) \
  /root/lk/include/linux/sysfs.h \
  /root/lk/include/linux/kernfs.h \
    $(wildcard include/config/KERNFS) \
  /root/lk/include/linux/idr.h \
  /root/lk/include/linux/kobject_ns.h \
  /root/lk/include/linux/moduleparam.h \
    $(wildcard include/config/ALPHA) \
    $(wildcard include/config/PPC64) \
  /root/lk/include/linux/rbtree_latch.h \
  /root/lk/include/linux/error-injection.h \
  /root/lk/include/asm-generic/error-injection.h \
  /root/lk/include/linux/dynamic_debug.h \
  /root/lk/arch/x86/include/asm/module.h \
  /root/lk/include/asm-generic/module.h \
    $(wildcard include/config/HAVE_MOD_ARCH_SPECIFIC) \
  /root/lk/include/linux/build-salt.h \
    $(wildcard include/config/BUILD_SALT) \
  /root/lk/include/linux/elfnote.h \
  /root/lk/include/linux/elfnote-lto.h \
    $(wildcard include/config/LTO) \
  /root/lk/include/linux/vermagic.h \
    $(wildcard include/config/PREEMPT_BUILD) \
  /root/lk/include/generated/utsrelease.h \
  /root/lk/arch/x86/include/asm/vermagic.h \
    $(wildcard include/config/M586TSC) \
    $(wildcard include/config/M586MMX) \
    $(wildcard include/config/MATOM) \
    $(wildcard include/config/M686) \
    $(wildcard include/config/MPENTIUMII) \
    $(wildcard include/config/MPENTIUMIII) \
    $(wildcard include/config/MPENTIUMM) \
    $(wildcard include/config/MPENTIUM4) \
    $(wildcard include/config/MK6) \
    $(wildcard include/config/MK7) \
    $(wildcard include/config/MCRUSOE) \
    $(wildcard include/config/MEFFICEON) \
    $(wildcard include/config/MCYRIXIII) \
    $(wildcard include/config/MVIAC3_2) \
    $(wildcard include/config/MVIAC7) \
    $(wildcard include/config/MGEODEGX1) \
    $(wildcard include/config/MGEODE_LX) \

.module-common.o: $(deps_.module-common.o)

$(deps_.module-common.o):

.module-common.o: $(wildcard /root/lk/tools/objtool/objtool)
