	.file	"pkvm_constants.c"
# GNU C11 (Ubuntu 11.4.0-1ubuntu1~22.04) version 11.4.0 (x86_64-linux-gnu)
#	compiled by GNU C version 11.4.0, GMP version 6.2.1, MPFR version 4.1.0, MPC version 1.2.1, isl version isl-0.24-GMP

# GGC heuristics: --param ggc-min-expand=100 --param ggc-min-heapsize=131072
# options passed: -mno-sse -mno-mmx -mno-sse2 -mno-3dnow -mno-avx -m64 -mno-80387 -mno-fp-ret-in-387 -mpreferred-stack-boundary=3 -mskip-rax-setup -mtune=generic -mno-red-zone -mcmodel=kernel -mindirect-branch=thunk-extern -mindirect-branch-register -mindirect-branch-cs-prefix -mfunction-return=thunk-extern -mharden-sls=all -mrecord-mcount -mfentry -march=x86-64 -O2 -std=gnu11 -p -fshort-wchar -funsigned-char -fno-common -fno-PIE -fno-strict-aliasing -fcf-protection=branch -falign-jumps=1 -falign-loops=1 -fno-asynchronous-unwind-tables -fno-jump-tables -fpatchable-function-entry=16,16 -fno-delete-null-pointer-checks -fno-allow-store-data-races -fstack-protector-strong -fno-omit-frame-pointer -fno-optimize-sibling-calls -fno-stack-clash-protection -falign-functions=16 -fno-strict-overflow -fstack-check=no -fconserve-stack -fstack-protector-strong
	.text
	.section	.text.startup,"ax",@progbits
	.p2align 4
	.globl	main
	.section	__patchable_function_entries,"awo",@progbits,main
	.align 8
	.quad	.LPFE1
	.section	.text.startup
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
	.type	main, @function
main:
	endbr64
1:	call	__fentry__
	.section __mcount_loc, "a",@progbits
	.quad 1b
	.previous
	pushq	%rbp	#
	movq	%rsp, %rbp	#,
# arch/x86/kvm/vmx/pkvm/pkvm_constants.c:18: 	DEFINE(PKVM_VMEMMAP_ENTRY_SIZE, sizeof(struct hyp_page));
#APP
# 18 "arch/x86/kvm/vmx/pkvm/pkvm_constants.c" 1
	
.ascii "->PKVM_VMEMMAP_ENTRY_SIZE $4 sizeof(struct hyp_page)"	#
# 0 "" 2
# arch/x86/kvm/vmx/pkvm/pkvm_constants.c:19: 	DEFINE(PKVM_SHADOW_VM_SIZE, sizeof(struct pkvm_vm) + sizeof(struct pkvm_vm_vmx));
# 19 "arch/x86/kvm/vmx/pkvm/pkvm_constants.c" 1
	
.ascii "->PKVM_SHADOW_VM_SIZE $94496 sizeof(struct pkvm_vm) + sizeof(struct pkvm_vm_vmx)"	#
# 0 "" 2
# arch/x86/kvm/vmx/pkvm/pkvm_constants.c:20: 	DEFINE(PKVM_SHADOW_VCPU_STATE_SIZE, sizeof(struct pkvm_vcpu) +
# 20 "arch/x86/kvm/vmx/pkvm/pkvm_constants.c" 1
	
.ascii "->PKVM_SHADOW_VCPU_STATE_SIZE $21760 sizeof(struct pkvm_vcpu) + sizeof(struct pkvm_vcpu_vmx) + MCE_BANKS_SIZE + MCI_CTL2_BANKS_SIZE"	#
# 0 "" 2
# arch/x86/kvm/vmx/pkvm/pkvm_constants.c:24: 	DEFINE(PKVM_IOMMU_NUM, PKVM_MAX_IOMMU_NUM);
# 24 "arch/x86/kvm/vmx/pkvm/pkvm_constants.c" 1
	
.ascii "->PKVM_IOMMU_NUM $32 PKVM_MAX_IOMMU_NUM"	#
# 0 "" 2
# arch/x86/kvm/vmx/pkvm/pkvm_constants.c:25: 	DEFINE(PKVM_PASIDDEV_NUM, PKVM_MAX_PASID_PDEV_NUM);
# 25 "arch/x86/kvm/vmx/pkvm/pkvm_constants.c" 1
	
.ascii "->PKVM_PASIDDEV_NUM $32 PKVM_MAX_PASID_PDEV_NUM"	#
# 0 "" 2
# arch/x86/kvm/vmx/pkvm/pkvm_constants.c:26: 	DEFINE(PKVM_PDEV_NUM, PKVM_MAX_PDEV_NUM);
# 26 "arch/x86/kvm/vmx/pkvm/pkvm_constants.c" 1
	
.ascii "->PKVM_PDEV_NUM $512 PKVM_MAX_PDEV_NUM"	#
# 0 "" 2
# arch/x86/kvm/vmx/pkvm/pkvm_constants.c:27: 	DEFINE(PKVM_IOMMU_QI_DESC_SIZE, PKVM_QI_DESC_ALIGNED_SIZE);
# 27 "arch/x86/kvm/vmx/pkvm/pkvm_constants.c" 1
	
.ascii "->PKVM_IOMMU_QI_DESC_SIZE $8192 PKVM_QI_DESC_ALIGNED_SIZE"	#
# 0 "" 2
# arch/x86/kvm/vmx/pkvm/pkvm_constants.c:28: 	DEFINE(PKVM_IOMMU_QI_DESC_STATUS_SIZE, PKVM_QI_DESC_STATUS_ALIGNED_SIZE);
# 28 "arch/x86/kvm/vmx/pkvm/pkvm_constants.c" 1
	
.ascii "->PKVM_IOMMU_QI_DESC_STATUS_SIZE $4096 PKVM_QI_DESC_STATUS_ALIGNED_SIZE"	#
# 0 "" 2
# arch/x86/kvm/vmx/pkvm/pkvm_constants.c:30: }
#NO_APP
	xorl	%eax, %eax	#
	popq	%rbp	#
	jmp	__x86_return_thunk
	.size	main, .-main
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
