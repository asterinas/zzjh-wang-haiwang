savedcmd_arch/x86/kvm/vmx/pkvm/hyp/idt.pkvm.o := gcc -Wp,-MMD,arch/x86/kvm/vmx/pkvm/hyp/.idt.pkvm.o.d -nostdinc -I./arch/x86/include -I./arch/x86/include/generated  -I./include -I./arch/x86/include/uapi -I./arch/x86/include/generated/uapi -I./include/uapi -I./include/generated/uapi -include ./include/linux/compiler-version.h -include ./include/linux/kconfig.h -D__KERNEL__ -fmacro-prefix-map=./= -D__ASSEMBLY__ -fno-PIE -m64 -DCC_USING_FENTRY -g -D__DISABLE_EXPORTS -D__PKVM_HYP__ -I ./arch/x86/kvm -I ./arch/x86/kvm/vmx/pkvm/include -include ./arch/x86/kvm/pkvm/def.h    -DKBUILD_MODFILE='"arch/x86/kvm/vmx/pkvm/hyp/idt.pkvm"' -DKBUILD_MODNAME='"idt.pkvm"' -D__KBUILD_MODNAME=kmod_idt.pkvm -c -o arch/x86/kvm/vmx/pkvm/hyp/idt.pkvm.o arch/x86/kvm/vmx/pkvm/hyp/idt.S 

source_arch/x86/kvm/vmx/pkvm/hyp/idt.pkvm.o := arch/x86/kvm/vmx/pkvm/hyp/idt.S

deps_arch/x86/kvm/vmx/pkvm/hyp/idt.pkvm.o := \
  include/linux/compiler-version.h \
    $(wildcard include/config/CC_VERSION_TEXT) \
  include/linux/kconfig.h \
    $(wildcard include/config/CPU_BIG_ENDIAN) \
    $(wildcard include/config/BOOGER) \
    $(wildcard include/config/FOO) \
  arch/x86/kvm/pkvm/def.h \
    $(wildcard include/config/DEBUG_PREEMPT) \
    $(wildcard include/config/PKVM_INTEL_DEBUG) \
    $(wildcard include/config/PRINTK) \
    $(wildcard include/config/DYNAMIC_DEBUG) \
    $(wildcard include/config/DYNAMIC_DEBUG_CORE) \
    $(wildcard include/config/TRACING) \
    $(wildcard include/config/BUG) \
    $(wildcard include/config/GENERIC_BUG) \
    $(wildcard include/config/PARAVIRT) \
    $(wildcard include/config/PARAVIRT_XXL) \
    $(wildcard include/config/PARAVIRT_SPINLOCKS) \
    $(wildcard include/config/TRACEPOINTS) \
    $(wildcard include/config/TRACE_IRQFLAGS) \
    $(wildcard include/config/DEBUG_IRQFLAGS) \
    $(wildcard include/config/X86_SGX_KVM) \
    $(wildcard include/config/PREEMPT_COUNT) \
    $(wildcard include/config/CALL_THUNKS_DEBUG) \
    $(wildcard include/config/USE_X86_SEG_SUPPORT) \
    $(wildcard include/config/X86_DEBUG_FPU) \
  include/linux/linkage.h \
    $(wildcard include/config/FUNCTION_ALIGNMENT) \
    $(wildcard include/config/ARCH_USE_SYM_ANNOTATIONS) \
  include/linux/compiler_types.h \
    $(wildcard include/config/DEBUG_INFO_BTF) \
    $(wildcard include/config/PAHOLE_HAS_BTF_TAG) \
    $(wildcard include/config/CC_HAS_SANE_FUNCTION_ALIGNMENT) \
    $(wildcard include/config/X86_64) \
    $(wildcard include/config/ARM64) \
    $(wildcard include/config/LD_DEAD_CODE_DATA_ELIMINATION) \
    $(wildcard include/config/LTO_CLANG) \
    $(wildcard include/config/HAVE_ARCH_COMPILER_H) \
    $(wildcard include/config/UBSAN_SIGNED_WRAP) \
    $(wildcard include/config/CC_HAS_ASM_INLINE) \
  include/linux/stringify.h \
  include/linux/export.h \
    $(wildcard include/config/MODVERSIONS) \
    $(wildcard include/config/64BIT) \
  include/linux/compiler.h \
    $(wildcard include/config/TRACE_BRANCH_PROFILING) \
    $(wildcard include/config/PROFILE_ALL_BRANCHES) \
    $(wildcard include/config/OBJTOOL) \
  arch/x86/include/generated/asm/rwonce.h \
  include/asm-generic/rwonce.h \
  arch/x86/include/asm/linkage.h \
    $(wildcard include/config/X86_32) \
    $(wildcard include/config/CALL_PADDING) \
    $(wildcard include/config/MITIGATION_RETHUNK) \
    $(wildcard include/config/MITIGATION_RETPOLINE) \
    $(wildcard include/config/MITIGATION_SLS) \
    $(wildcard include/config/FUNCTION_PADDING_BYTES) \
    $(wildcard include/config/UML) \
  arch/x86/include/asm/ibt.h \
    $(wildcard include/config/X86_KERNEL_IBT) \
  include/linux/types.h \
    $(wildcard include/config/HAVE_UID16) \
    $(wildcard include/config/UID16) \
    $(wildcard include/config/ARCH_DMA_ADDR_T_64BIT) \
    $(wildcard include/config/PHYS_ADDR_T_64BIT) \
    $(wildcard include/config/ARCH_32BIT_USTAT_F_TINODE) \
  include/uapi/linux/types.h \
  arch/x86/include/generated/uapi/asm/types.h \
  include/uapi/asm-generic/types.h \
  include/asm-generic/int-ll64.h \
  include/uapi/asm-generic/int-ll64.h \
  arch/x86/include/uapi/asm/bitsperlong.h \
  include/asm-generic/bitsperlong.h \
  include/uapi/asm-generic/bitsperlong.h \
  arch/x86/include/asm/asm.h \
    $(wildcard include/config/KPROBES) \
  arch/x86/include/asm/extable_fixup_types.h \
  arch/x86/include/asm/unwind_hints.h \
  include/linux/objtool.h \
    $(wildcard include/config/FRAME_POINTER) \
    $(wildcard include/config/NOINSTR_VALIDATION) \
    $(wildcard include/config/MITIGATION_UNRET_ENTRY) \
    $(wildcard include/config/MITIGATION_SRSO) \
  include/linux/objtool_types.h \
  arch/x86/include/asm/orc_types.h \
  arch/x86/include/asm/trapnr.h \
  arch/x86/kvm/vmx/pkvm/include/GEN-for-each-exc.h \

arch/x86/kvm/vmx/pkvm/hyp/idt.pkvm.o: $(deps_arch/x86/kvm/vmx/pkvm/hyp/idt.pkvm.o)

$(deps_arch/x86/kvm/vmx/pkvm/hyp/idt.pkvm.o):
