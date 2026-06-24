	.file	"kvm-asm-offsets.c"
# GNU C11 (Ubuntu 11.4.0-1ubuntu1~22.04) version 11.4.0 (x86_64-linux-gnu)
#	compiled by GNU C version 11.4.0, GMP version 6.2.1, MPFR version 4.1.0, MPC version 1.2.1, isl version isl-0.24-GMP

# GGC heuristics: --param ggc-min-expand=100 --param ggc-min-heapsize=131072
# options passed: -mno-sse -mno-mmx -mno-sse2 -mno-3dnow -mno-avx -m64 -mno-80387 -mno-fp-ret-in-387 -mpreferred-stack-boundary=3 -mskip-rax-setup -mtune=generic -mno-red-zone -mcmodel=kernel -mindirect-branch=thunk-extern -mindirect-branch-register -mindirect-branch-cs-prefix -mfunction-return=thunk-extern -mharden-sls=all -march=x86-64 -O2 -std=gnu11 -fshort-wchar -funsigned-char -fno-common -fno-PIE -fno-strict-aliasing -fcf-protection=branch -falign-jumps=1 -falign-loops=1 -fno-asynchronous-unwind-tables -fno-jump-tables -fpatchable-function-entry=16,16 -fno-delete-null-pointer-checks -fno-allow-store-data-races -fstack-protector-strong -fno-omit-frame-pointer -fno-optimize-sibling-calls -fno-stack-clash-protection -falign-functions=16 -fno-strict-overflow -fstack-check=no -fconserve-stack -fno-stack-protector
	.text
	.p2align 4
	.section	__patchable_function_entries,"awo",@progbits,common
	.align 8
	.quad	.LPFE1
	.text
.LPFE1:
	nop	
	nop	
	nop	
	nop	
	nop	
	nop	
	nop	
	nop	
	nop	
	nop	
	nop	
	nop	
	nop	
	nop	
	nop	
	nop	
	.type	common, @function
common:
	endbr64	
# arch/x86/kvm/vmx/pkvm/hyp/../../../kvm-asm-offsets.c:26: 		BLANK();
#APP
# 26 "arch/x86/kvm/vmx/pkvm/hyp/../../../kvm-asm-offsets.c" 1
	
.ascii "->"
# 0 "" 2
# arch/x86/kvm/vmx/pkvm/hyp/../../../kvm-asm-offsets.c:27: 		OFFSET(VMX_spec_ctrl, vcpu_vmx, spec_ctrl);
# 27 "arch/x86/kvm/vmx/pkvm/hyp/../../../kvm-asm-offsets.c" 1
	
.ascii "->VMX_spec_ctrl $6720 offsetof(struct vcpu_vmx, spec_ctrl)"	#
# 0 "" 2
# arch/x86/kvm/vmx/pkvm/hyp/../../../kvm-asm-offsets.c:29: }
#NO_APP
	jmp	__x86_return_thunk
	.size	common, .-common
	.ident	"GCC: (Ubuntu 11.4.0-1ubuntu1~22.04) 11.4.0"
	.section	.note.GNU-stack,"",@progbits
	.section	.note.gnu.property,"a"
	.align 8
	.long	1f - 0f
	.long	4f - 1f
	.long	5
0:
	.string	"GNU"
1:
	.align 8
	.long	0xc0000002
	.long	3f - 2f
2:
	.long	0x1
3:
	.align 8
4:
