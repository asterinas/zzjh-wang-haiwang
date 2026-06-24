// SPDX-License-Identifier: GPL-2.0
#include <linux/debugfs.h>
#include <linux/moduleparam.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <asm/perf_event.h>
#include <asm/kvm_pkvm.h>
#include <asm/fred.h>
#include <asm/pkvm.h>
#include "pkvm.h"
#include "pkvm_constants.h"
#include <linux/random.h>
#include "x86_ops.h"
#include "vmx.h"
#include "nested.h"
#include "pmu.h"
#include "posted_intr.h"
#include <trace/events/ipi.h>
#include "trace.h"

static DEFINE_PER_CPU(union pkvm_pv_param, pv_param);

struct pkvm_fuzz_ctrl {
	bool enabled;
	u32 func_id;
	u64 seed;
	u32 flags;
	u32 repeat;
	u64 case_id;
};

struct pkvm_fuzz_exec {
	bool active;
	u32 func_id;
	u32 flags;
	u64 case_id;
	u64 prng_state;
};

static DEFINE_SPINLOCK(pkvm_fuzz_ctrl_lock);
static struct pkvm_fuzz_ctrl pkvm_fuzz_ctrl = {
	.enabled = false,
	.func_id = 13,
	.seed = 1,
	.flags = 0,
	.repeat = 1,
	.case_id = 0,
};
static struct pkvm_fuzz_exec *pkvm_fuzz_current_exec;
static struct dentry *pkvm_fuzz_debugfs_dir;

#define PKVM_FUZZ_FLAG_RANDOM_FUNC	BIT(0)
#define PKVM_FUZZ_FLAG_ONCE_PER_BOOT	BIT(1)

#define get_this_pv_param(f)		(&per_cpu(pv_param, get_cpu()).f)
#define put_this_pv_param(ptr)		\
({					\
	memset(ptr, 0, sizeof(*ptr));	\
	ptr = NULL;			\
	put_cpu();			\
})

static u64 pkvm_fuzz_next_u64(u64 *state)
{
	u64 x = *state;

	if (!x)
		x = 0x9e3779b97f4a7c15ULL;
	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	*state = x;
	return x * 0x2545f4914f6cdd1dULL;
}

static void pkvm_fuzz_fill_bytes(void *buf, size_t len)
{
	size_t i;
	u8 *p = buf;

	for (i = 0; i < len; i += sizeof(u64)) {
		u64 value = pkvm_fuzz_next_u64(&pkvm_fuzz_current_exec->prng_state);
		size_t chunk = min_t(size_t, sizeof(value), len - i);

		memcpy(p + i, &value, chunk);
	}
}

static bool pkvm_fuzz_prepare_exec(struct pkvm_fuzz_exec *exec)
{
	unsigned long flags;

	memset(exec, 0, sizeof(*exec));

	spin_lock_irqsave(&pkvm_fuzz_ctrl_lock, flags);
	if (!pkvm_fuzz_ctrl.enabled) {
		spin_unlock_irqrestore(&pkvm_fuzz_ctrl_lock, flags);
		return false;
	}

	exec->active = true;
	exec->func_id = pkvm_fuzz_ctrl.func_id;
	exec->flags = pkvm_fuzz_ctrl.flags;
	exec->case_id = pkvm_fuzz_ctrl.case_id;
	exec->prng_state = pkvm_fuzz_ctrl.seed ? pkvm_fuzz_ctrl.seed : 1;

	if (pkvm_fuzz_ctrl.repeat)
		pkvm_fuzz_ctrl.repeat--;
	if (!pkvm_fuzz_ctrl.repeat)
		pkvm_fuzz_ctrl.enabled = false;

	spin_unlock_irqrestore(&pkvm_fuzz_ctrl_lock, flags);
	return true;
}

static ssize_t pkvm_fuzz_status_read(struct file *file, char __user *buf,
				     size_t len, loff_t *ppos)
{
	char tmp[160];
	unsigned long irqflags;
	int n;

	spin_lock_irqsave(&pkvm_fuzz_ctrl_lock, irqflags);
	n = scnprintf(tmp, sizeof(tmp),
		      "enabled=%u func=%u seed=0x%llx flags=0x%x repeat=%u case_id=%llu\n",
		      pkvm_fuzz_ctrl.enabled, pkvm_fuzz_ctrl.func_id,
		      pkvm_fuzz_ctrl.seed, pkvm_fuzz_ctrl.flags,
		      pkvm_fuzz_ctrl.repeat, pkvm_fuzz_ctrl.case_id);
	spin_unlock_irqrestore(&pkvm_fuzz_ctrl_lock, irqflags);

	return simple_read_from_buffer(buf, len, ppos, tmp, n);
}

static int pkvm_fuzz_parse_line(char *line, struct pkvm_fuzz_ctrl *ctrl)
{
	char *key, *val;
	int ret;

	key = strim(line);
	if (!*key)
		return 0;

	val = strchr(key, '=');
	if (!val)
		return -EINVAL;
	*val++ = '\0';
	val = strim(val);

	if (!strcmp(key, "enabled") || !strcmp(key, "enable"))
		return kstrtobool(val, &ctrl->enabled);
	if (!strcmp(key, "func") || !strcmp(key, "func_id"))
		return kstrtou32(val, 0, &ctrl->func_id);
	if (!strcmp(key, "seed"))
		return kstrtou64(val, 0, &ctrl->seed);
	if (!strcmp(key, "flags"))
		return kstrtou32(val, 0, &ctrl->flags);
	if (!strcmp(key, "repeat")) {
		ret = kstrtou32(val, 0, &ctrl->repeat);
		if (!ret && !ctrl->repeat)
			ctrl->repeat = 1;
		return ret;
	}
	if (!strcmp(key, "case_id"))
		return kstrtou64(val, 0, &ctrl->case_id);

	return -EINVAL;
}

static ssize_t pkvm_fuzz_control_write(struct file *file, const char __user *buf,
				       size_t len, loff_t *ppos)
{
	struct pkvm_fuzz_ctrl ctrl;
	char *kbuf, *line, *cursor;
	unsigned long flags;
	int ret = 0;

	if (!len || len > PAGE_SIZE)
		return -EINVAL;

	kbuf = memdup_user_nul(buf, len);
	if (IS_ERR(kbuf))
		return PTR_ERR(kbuf);

	spin_lock_irqsave(&pkvm_fuzz_ctrl_lock, flags);
	ctrl = pkvm_fuzz_ctrl;
	spin_unlock_irqrestore(&pkvm_fuzz_ctrl_lock, flags);

	cursor = kbuf;
	while ((line = strsep(&cursor, "\n")) != NULL) {
		ret = pkvm_fuzz_parse_line(line, &ctrl);
		if (ret)
			goto out;
	}

	if (ctrl.func_id > 86) {
		ret = -ERANGE;
		goto out;
	}

	spin_lock_irqsave(&pkvm_fuzz_ctrl_lock, flags);
	pkvm_fuzz_ctrl = ctrl;
	spin_unlock_irqrestore(&pkvm_fuzz_ctrl_lock, flags);

	pr_info("pkvm_fuzz: armed case_id=%llu func=%u seed=0x%llx flags=0x%x repeat=%u enabled=%u\n",
		ctrl.case_id, ctrl.func_id, ctrl.seed, ctrl.flags,
		ctrl.repeat, ctrl.enabled);
	ret = len;
out:
	kfree(kbuf);
	return ret;
}

static const struct file_operations pkvm_fuzz_control_fops = {
	.owner = THIS_MODULE,
	.read = pkvm_fuzz_status_read,
	.write = pkvm_fuzz_control_write,
	.llseek = default_llseek,
};

static int __init pkvm_fuzz_debugfs_init(void)
{
	pkvm_fuzz_debugfs_dir = debugfs_create_dir("pkvm_fuzz", NULL);
	if (IS_ERR_OR_NULL(pkvm_fuzz_debugfs_dir))
		return 0;

	debugfs_create_file("control", 0600, pkvm_fuzz_debugfs_dir, NULL,
			    &pkvm_fuzz_control_fops);
	debugfs_create_file("status", 0400, pkvm_fuzz_debugfs_dir, NULL,
			    &pkvm_fuzz_control_fops);
	return 0;
}
late_initcall(pkvm_fuzz_debugfs_init);

static void free_pml_buffer(struct vcpu_vmx *vmx)
{
	if (vmx->pml_pg) {
		free_page((unsigned long)vmx->pml_pg);
		vmx->pml_pg = NULL;
	}
}

static void free_ve_info(struct vcpu_vmx *vmx)
{
	if (vmx->ve_info) {
		free_page((unsigned long)vmx->ve_info);
		vmx->ve_info = NULL;
	}
}

static void mutate(void* in, size_t sz)
{
	if (!in || !sz)
		return;

	if (pkvm_fuzz_current_exec && pkvm_fuzz_current_exec->active) {
		pkvm_fuzz_fill_bytes(in, sz);
		return;
	}

	get_random_bytes(in, sz);
}



static void pkvm_free_loaded_vmcs(struct loaded_vmcs *loaded_vmcs)
{
	if (!loaded_vmcs->vmcs)
		return;
	free_vmcs(loaded_vmcs->vmcs);
	loaded_vmcs->vmcs = NULL;
	if (loaded_vmcs->msr_bitmap)
		free_page((unsigned long)loaded_vmcs->msr_bitmap);
	WARN_ON(loaded_vmcs->shadow_vmcs != NULL);
}

static int pkvm_alloc_loaded_vmcs(struct loaded_vmcs *loaded_vmcs)
{
	loaded_vmcs->vmcs = alloc_vmcs(false);
	if (!loaded_vmcs->vmcs)
		return -ENOMEM;

	loaded_vmcs->shadow_vmcs = NULL;
	loaded_vmcs->hv_timer_soft_disabled = false;
	loaded_vmcs->cpu = -1;

	if (cpu_has_vmx_msr_bitmap()) {
		loaded_vmcs->msr_bitmap = (unsigned long *)
				__get_free_page(GFP_KERNEL_ACCOUNT);
		if (!loaded_vmcs->msr_bitmap)
			goto out_vmcs;
	}

	memset(&loaded_vmcs->host_state, 0, sizeof(struct vmcs_host_state));
	memset(&loaded_vmcs->controls_shadow, 0,
		sizeof(struct vmcs_controls_shadow));

	return 0;

out_vmcs:
	pkvm_free_loaded_vmcs(loaded_vmcs);
	return -ENOMEM;
}

static void __pkvm_vcpu_unload(void *arg)
{
	struct kvm_vcpu *vcpu = arg;
	struct vcpu_vmx *vmx;

	pkvm_hypercall(vcpu_put, vcpu);

	vmx = to_vmx(vcpu);
	vmx->loaded_vmcs->cpu = -1;
}

static void pkvm_vcpu_unload(struct kvm_vcpu *vcpu)
{
	int cpu = to_vmx(vcpu)->loaded_vmcs->cpu;

	if (cpu != -1)
		smp_call_function_single(cpu, __pkvm_vcpu_unload, vcpu, 1);
}

static bool pkvm_segment_cache_test(struct vcpu_vmx *vmx, int seg, int field)
{
	u32 mask = 1 << (seg * SEG_FIELD_NR + field);

	if (!kvm_register_is_available(&vmx->vcpu, VCPU_EXREG_SEGMENTS)) {
		kvm_register_mark_available(&vmx->vcpu, VCPU_EXREG_SEGMENTS);
		vmx->segment_cache.bitmask = 0;
	}

	return vmx->segment_cache.bitmask & mask;
}

static void pkvm_segment_cache_set(struct vcpu_vmx *vmx, int seg, int field)
{
	u32 mask = 1 << (seg * SEG_FIELD_NR + field);

	if (!kvm_register_is_available(&vmx->vcpu, VCPU_EXREG_SEGMENTS)) {
		kvm_register_mark_available(&vmx->vcpu, VCPU_EXREG_SEGMENTS);
		vmx->segment_cache.bitmask = 0;
	}

	vmx->segment_cache.bitmask |= mask;
}

static void pkvm_cache_segment(struct vcpu_vmx *vmx, struct kvm_segment *var, int seg)
{
	struct kvm_save_segment *save = &vmx->segment_cache.seg[seg];

	save->selector = var->selector;
	pkvm_segment_cache_set(vmx, seg, SEG_FIELD_SEL);

	save->base = var->base;
	pkvm_segment_cache_set(vmx, seg, SEG_FIELD_BASE);

	save->limit = var->limit;
	pkvm_segment_cache_set(vmx, seg, SEG_FIELD_LIMIT);

	save->ar = (var->unusable << 16) |
		      (var->g << 15)	 |
		      (var->db << 14)	 |
		      (var->l << 13)	 |
		      (var->avl << 12)	 |
		      (var->present << 7)	 |
		      (var->dpl << 5)	 |
		      (var->s << 4)	 |
		      var->type;
	pkvm_segment_cache_set(vmx, seg, SEG_FIELD_AR);
}

static fastpath_t pkvm_exit_handlers_fastpath(struct kvm_vcpu *vcpu)
{
	switch (to_vmx(vcpu)->exit_reason.basic) {
	case EXIT_REASON_MSR_WRITE:
		return handle_fastpath_set_msr_irqoff(vcpu);
	default:
		return EXIT_FASTPATH_NONE;
	}
}

static int handle_exception_nmi(struct kvm_vcpu *vcpu)
{
	struct vcpu_vmx *vmx = to_vmx(vcpu);
	struct kvm_run *kvm_run = vcpu->run;
	u32 intr_info, ex_no, error_code;
	unsigned long dr6;
	u32 vect_info;

	vect_info = vmx->idt_vectoring_info;
	intr_info = vmx_get_intr_info(vcpu);

	/*
	 * Machine checks are handled by handle_exception_irqoff(), or by
	 * pkvm_vcpu_run() if a #MC occurs on VM-Entry.  NMIs are handled by
	 * pkvm_vcpu_run().
	 */
	if (is_machine_check(intr_info) || is_nmi(intr_info))
		return 1;

	if (pkvm_is_protected_vcpu(vcpu))
		return 1;

	if (is_invalid_opcode(intr_info))
		return handle_ud(vcpu);

	error_code = 0;
	if (intr_info & INTR_INFO_DELIVER_CODE_MASK)
		error_code = vmx->error_code;

	/*
	 * The #PF with PFEC.RSVD = 1 indicates the guest is accessing
	 * MMIO, it is better to report an internal error.
	 * See the comments in __pkvm_handle_exit.
	 */
	if ((vect_info & VECTORING_INFO_VALID_MASK) &&
	    !(is_page_fault(intr_info) && !(error_code & PFERR_RSVD_MASK))) {
		vcpu->run->exit_reason = KVM_EXIT_INTERNAL_ERROR;
		vcpu->run->internal.suberror = KVM_INTERNAL_ERROR_SIMUL_EX;
		vcpu->run->internal.ndata = 4;
		vcpu->run->internal.data[0] = vect_info;
		vcpu->run->internal.data[1] = intr_info;
		vcpu->run->internal.data[2] = error_code;
		vcpu->run->internal.data[3] = vcpu->arch.last_vmentry_cpu;
		return 0;
	}

	ex_no = intr_info & INTR_INFO_VECTOR_MASK;
	switch (ex_no) {
	case DB_VECTOR:
		dr6 = vmx_get_exit_qual(vcpu);
		if (WARN_ON_ONCE(!(vcpu->guest_debug &
			      (KVM_GUESTDBG_SINGLESTEP | KVM_GUESTDBG_USE_HW_BP))))
			break;
		kvm_run->debug.arch.dr6 = dr6 | DR6_ACTIVE_LOW;
		if (vcpu->guest_debug & KVM_GUESTDBG_USE_HW_BP)
			kvm_run->debug.arch.dr7 = vcpu->arch.guest_debug_dr7;
		else
			kvm_run->debug.arch.dr7 = vcpu->arch.dr7;
		fallthrough;
	case BP_VECTOR:
		kvm_run->exit_reason = KVM_EXIT_DEBUG;
		kvm_run->debug.arch.pc = kvm_get_linear_rip(vcpu);
		kvm_run->debug.arch.exception = ex_no;
		break;
	case AC_VECTOR:
		if (vmx_guest_inject_ac(vcpu)) {
			kvm_queue_exception_e(vcpu, AC_VECTOR, error_code);
			return 1;
		}

		/*
		 * Handle split lock. Depending on detection mode this will
		 * either warn and disable split lock detection for this
		 * task or force SIGBUS on it.
		 */
		if (handle_guest_split_lock(kvm_rip_read(vcpu)))
			return 1;
		fallthrough;
	default:
		pr_warn("pkvm_high: Unsupported exception_nmi: intr_info 0x%x\n", intr_info);
		kvm_run->exit_reason = KVM_EXIT_EXCEPTION;
		kvm_run->ex.exception = ex_no;
		kvm_run->ex.error_code = error_code;
		break;
	}

	return 0;
}

static __always_inline int handle_external_interrupt(struct kvm_vcpu *vcpu)
{
	++vcpu->stat.irq_exits;
	return 1;
}

static int handle_triple_fault(struct kvm_vcpu *vcpu)
{
	vcpu->run->exit_reason = KVM_EXIT_SHUTDOWN;
	vcpu->mmio_needed = 0;
	return 0;
}

static int handle_nmi_window(struct kvm_vcpu *vcpu)
{
	++vcpu->stat.nmi_window_exits;
	kvm_make_request(KVM_REQ_EVENT, vcpu);

	return 1;
}

static int pkvm_complete_fast_pio_out(struct kvm_vcpu *vcpu)
{
	vcpu->arch.pio.count = 0;

	return pkvm_is_protected_vcpu(vcpu) ? 1 : kvm_skip_emulated_instruction(vcpu);
}

static int pkvm_fast_pio_out(struct kvm_vcpu *vcpu, int size,
			    unsigned short port)
{
	struct x86_emulate_ctxt *ctxt = vcpu->arch.emulate_ctxt;
	unsigned long val = kvm_rax_read(vcpu);
	int ret;

	ret = ctxt->ops->pio_out_emulated(ctxt, size, port, &val, 1);
	if (ret)
		return ret;

	vcpu->arch.complete_userspace_io = pkvm_complete_fast_pio_out;
	return 0;
}

static int pkvm_complete_fast_pio_in(struct kvm_vcpu *vcpu)
{
	unsigned int count = vcpu->arch.pio.count;
	int size = vcpu->arch.pio.size;
	unsigned long val;

	/* We should only ever be called with arch.pio.count equal to 1 */
	BUG_ON(vcpu->arch.pio.count != 1);

	/* For size less than 4 we merge, else we zero extend */
	val = (vcpu->arch.pio.size < 4) ? kvm_rax_read(vcpu) : 0;
	memcpy(&val, vcpu->arch.pio_data, size * count);

	trace_kvm_pio(KVM_PIO_IN, vcpu->arch.pio.port, size, count, vcpu->arch.pio_data);
	vcpu->arch.pio.count = 0;
	kvm_rax_write(vcpu, val);

	return pkvm_is_protected_vcpu(vcpu) ? 1 : kvm_skip_emulated_instruction(vcpu);
}

static int pkvm_fast_pio_in(struct kvm_vcpu *vcpu, int size,
			    unsigned short port)
{
	struct x86_emulate_ctxt *ctxt = vcpu->arch.emulate_ctxt;
	unsigned long val;
	int ret;

	/* For size less than 4 we merge, else we zero extend */
	val = (size < 4) ? kvm_rax_read(vcpu) : 0;

	ret = ctxt->ops->pio_in_emulated(ctxt, size, port, &val, 1);
	if (ret) {
		kvm_rax_write(vcpu, val);
		return ret;
	}

	vcpu->arch.complete_userspace_io = pkvm_complete_fast_pio_in;
	return 0;
}

static int handle_io(struct kvm_vcpu *vcpu)
{
	unsigned long exit_qualification;
	int size, in, string;
	unsigned int port;
	int ret;

	exit_qualification = vmx_get_exit_qual(vcpu);
	string = (exit_qualification & 16) != 0;

	++vcpu->stat.io_exits;

	if (string)
		return kvm_emulate_instruction(vcpu, 0);

	port = exit_qualification >> 16;
	size = (exit_qualification & 7) + 1;
	in = (exit_qualification & 8) != 0;

	ret = in ? pkvm_fast_pio_in(vcpu, size, port) :
		   pkvm_fast_pio_out(vcpu, size, port);

	return pkvm_is_protected_vcpu(vcpu) ?
			ret : (ret && kvm_skip_emulated_instruction(vcpu));
}

static int handle_dr(struct kvm_vcpu *vcpu)
{
	if ((vcpu->arch.guest_debug_dr7 & DR7_GD) &&
	    (vcpu->guest_debug & KVM_GUESTDBG_USE_HW_BP)) {
		vcpu->run->debug.arch.dr6 = DR6_BD | DR6_ACTIVE_LOW;
		vcpu->run->debug.arch.dr7 = vcpu->arch.guest_debug_dr7;
		vcpu->run->debug.arch.pc = kvm_get_linear_rip(vcpu);
		vcpu->run->debug.arch.exception = DB_VECTOR;
		vcpu->run->exit_reason = KVM_EXIT_DEBUG;

		return 0;
	}

	return 1;
}

static int handle_tpr_below_threshold(struct kvm_vcpu *vcpu)
{
	kvm_apic_update_ppr(vcpu);
	return 1;
}

static int handle_interrupt_window(struct kvm_vcpu *vcpu)
{
	kvm_make_request(KVM_REQ_EVENT, vcpu);

	++vcpu->stat.irq_window_exits;
	return 1;
}

static int handle_apic_eoi_induced(struct kvm_vcpu *vcpu)
{
	unsigned long exit_qualification = vmx_get_exit_qual(vcpu);
	int vector = exit_qualification & 0xff;

	/* EOI-induced VM exit is trap-like and thus no need to adjust IP */
	kvm_apic_set_eoi_accelerated(vcpu, vector);
	return 1;
}

static int handle_apic_write(struct kvm_vcpu *vcpu)
{
	unsigned long exit_qualification = vmx_get_exit_qual(vcpu);

	/*
	 * APIC-write VM-Exit is trap-like, KVM doesn't need to advance RIP and
	 * hardware has done any necessary aliasing, offset adjustments, etc...
	 * for the access.  I.e. the correct value has already been  written to
	 * the vAPIC page for the correct 16-byte chunk.  KVM needs only to
	 * retrieve the register value and emulate the access.
	 */
	u32 offset = exit_qualification & 0xff0;

	kvm_apic_write_nodecode(vcpu, offset);
	return 1;
}

static int handle_machine_check(struct kvm_vcpu *vcpu)
{
	/* handled by pkvm_vcpu_run() */
	return 1;
}

static int handle_ept_violation(struct kvm_vcpu *vcpu)
{
	unsigned long exit_qualification;
	gpa_t gpa;
	u64 error_code;

	exit_qualification = vmx_get_exit_qual(vcpu);

	gpa = to_vmx(vcpu)->exit_gpa;
	trace_kvm_page_fault(vcpu, gpa, exit_qualification);

	/* Is it a read fault? */
	error_code = (exit_qualification & EPT_VIOLATION_ACC_READ)
		     ? PFERR_USER_MASK : 0;
	/* Is it a write fault? */
	error_code |= (exit_qualification & EPT_VIOLATION_ACC_WRITE)
		      ? PFERR_WRITE_MASK : 0;
	/* Is it a fetch fault? */
	error_code |= (exit_qualification & EPT_VIOLATION_ACC_INSTR)
		      ? PFERR_FETCH_MASK : 0;
	/* ept page table entry is present? */
	error_code |= (exit_qualification & EPT_VIOLATION_RWX_MASK)
		      ? PFERR_PRESENT_MASK : 0;

	error_code |= (exit_qualification & EPT_VIOLATION_GVA_TRANSLATED) != 0 ?
	       PFERR_GUEST_FINAL_MASK : PFERR_GUEST_PAGE_MASK;

	return kvm_mmu_page_fault(vcpu, gpa, error_code, NULL, 0);
}

static int pkvm_check_emulate_instruction(struct kvm_vcpu *vcpu, int emul_type,
					  void *insn, int insn_len);

static int handle_ept_misconfig(struct kvm_vcpu *vcpu)
{
	gpa_t gpa;

	if (pkvm_check_emulate_instruction(vcpu, EMULTYPE_PF, NULL, 0))
		return 1;

	gpa = to_vmx(vcpu)->exit_gpa;
	if (!kvm_io_bus_write(vcpu, KVM_FAST_MMIO_BUS, gpa, 0, NULL)) {
		trace_kvm_fast_mmio(gpa);
		return kvm_skip_emulated_instruction(vcpu);
	}

	return kvm_mmu_page_fault(vcpu, gpa, PFERR_RSVD_MASK, NULL, 0);
}

/*
 * Indicate a busy-waiting vcpu in spinlock. We do not enable the PAUSE
 * exiting, so only get here on cpu with PAUSE-Loop-Exiting.
 */
static int handle_pause(struct kvm_vcpu *vcpu)
{
	/*
	 * Intel sdm vol3 ch-25.1.3 says: The "PAUSE-loop exiting"
	 * VM-execution control is ignored if CPL > 0. OTOH, KVM
	 * never set PAUSE_EXITING and just set PLE if supported,
	 * so the vcpu must be CPL=0 if it gets a PAUSE exit.
	 */
	kvm_vcpu_on_spin(vcpu, true);

	return 1;
}

static int handle_bus_lock_vmexit(struct kvm_vcpu *vcpu)
{
	/*
	 * The bus_lock_detected flag is set when got the vmexit reason from the
	 * pkvm hypervisor. Nothing to do here.
	 */
	return 1;
}

static int handle_notify(struct kvm_vcpu *vcpu)
{
	unsigned long exit_qual = vmx_get_exit_qual(vcpu);
	bool context_invalid = exit_qual & NOTIFY_VM_CONTEXT_INVALID;

	++vcpu->stat.notify_window_exits;

	if (vcpu->kvm->arch.notify_vmexit_flags & KVM_X86_NOTIFY_VMEXIT_USER ||
	    context_invalid) {
		vcpu->run->exit_reason = KVM_EXIT_NOTIFY;
		vcpu->run->notify.flags = context_invalid ?
					  KVM_NOTIFY_CONTEXT_INVALID : 0;
		return 0;
	}

	return 1;
}

static int handle_halt(struct kvm_vcpu *vcpu)
{
	return kvm_emulate_halt_noskip(vcpu);
}

static void wbinvd_ipi(void *garbage)
{
	wbinvd();
}

static inline bool pkvm_has_vmx_wbinvd_exit(void)
{
	/* FIXME: Check with the pkvm hypervisor */
	return true;
}

static int handle_wbinvd(struct kvm_vcpu *vcpu)
{
	if (!kvm_arch_has_noncoherent_dma(vcpu->kvm))
		return 1;

	if (pkvm_has_vmx_wbinvd_exit()) {
		int cpu = get_cpu();

		cpumask_set_cpu(cpu, vcpu->arch.wbinvd_dirty_mask);
		on_each_cpu_mask(vcpu->arch.wbinvd_dirty_mask,
				wbinvd_ipi, NULL, 1);
		put_cpu();
		cpumask_clear(vcpu->arch.wbinvd_dirty_mask);
	} else
		wbinvd();

	return 1;
}

/*
 * The exit handlers return 1 if the exit was handled fully and guest execution
 * may resume.  Otherwise they set the kvm_run parameter to indicate what needs
 * to be done to userspace and return 0.
 */
static int (*pkvm_vmx_exit_handlers[])(struct kvm_vcpu *vcpu) = {
	[EXIT_REASON_EXCEPTION_NMI]           = handle_exception_nmi,
	[EXIT_REASON_EXTERNAL_INTERRUPT]      = handle_external_interrupt,
	[EXIT_REASON_TRIPLE_FAULT]            = handle_triple_fault,
	[EXIT_REASON_NMI_WINDOW]	      = handle_nmi_window,
	[EXIT_REASON_IO_INSTRUCTION]          = handle_io,
	[EXIT_REASON_DR_ACCESS]               = handle_dr,
	[EXIT_REASON_MSR_READ]                = kvm_emulate_rdmsr,
	[EXIT_REASON_MSR_WRITE]               = kvm_emulate_wrmsr,
	[EXIT_REASON_INTERRUPT_WINDOW]        = handle_interrupt_window,
	[EXIT_REASON_HLT]                     = handle_halt,
	[EXIT_REASON_VMCALL]                  = kvm_emulate_hypercall,
	[EXIT_REASON_TPR_BELOW_THRESHOLD]     = handle_tpr_below_threshold,
	[EXIT_REASON_APIC_WRITE]              = handle_apic_write,
	[EXIT_REASON_EOI_INDUCED]             = handle_apic_eoi_induced,
	[EXIT_REASON_WBINVD]                  = handle_wbinvd,
	[EXIT_REASON_MCE_DURING_VMENTRY]      = handle_machine_check,
	[EXIT_REASON_EPT_VIOLATION]	      = handle_ept_violation,
	[EXIT_REASON_EPT_MISCONFIG]           = handle_ept_misconfig,
	[EXIT_REASON_PAUSE_INSTRUCTION]       = handle_pause,
	[EXIT_REASON_BUS_LOCK]                = handle_bus_lock_vmexit,
	[EXIT_REASON_NOTIFY]		      = handle_notify,
};

static const int pkvm_vmx_max_exit_handlers =
	ARRAY_SIZE(pkvm_vmx_exit_handlers);

static int __pkvm_handle_exit(struct kvm_vcpu *vcpu, fastpath_t exit_fastpath)
{
	struct vcpu_vmx *vmx = to_vmx(vcpu);
	union vmx_exit_reason exit_reason;
	u16 exit_handler_index;
	u32 vectoring_info;

	exit_reason = vmx->exit_reason;

	if (exit_reason.failed_vmentry) {
		vcpu->run->exit_reason = KVM_EXIT_FAIL_ENTRY;
		vcpu->run->fail_entry.hardware_entry_failure_reason
			= exit_reason.full;
		vcpu->run->fail_entry.cpu = vcpu->arch.last_vmentry_cpu;
		return 0;
	}

	if (unlikely(vmx->fail)) {
		vcpu->run->exit_reason = KVM_EXIT_FAIL_ENTRY;
		vcpu->run->fail_entry.hardware_entry_failure_reason
			= vmx->error_code;
		vcpu->run->fail_entry.cpu = vcpu->arch.last_vmentry_cpu;
		return 0;
	}

	vectoring_info = vmx->idt_vectoring_info;
	/*
	 * Note:
	 * Do not try to fix EXIT_REASON_EPT_MISCONFIG if it caused by
	 * delivery event since it indicates guest is accessing MMIO.
	 * The vm-exit can be triggered again after return to guest that
	 * will cause infinite loop.
	 */
	if ((vectoring_info & VECTORING_INFO_VALID_MASK) &&
	    (exit_reason.basic != EXIT_REASON_EXCEPTION_NMI &&
	     exit_reason.basic != EXIT_REASON_EPT_VIOLATION &&
	     exit_reason.basic != EXIT_REASON_PML_FULL &&
	     exit_reason.basic != EXIT_REASON_APIC_ACCESS &&
	     exit_reason.basic != EXIT_REASON_TASK_SWITCH &&
	     exit_reason.basic != EXIT_REASON_NOTIFY)) {
		int ndata = 3;

		vcpu->run->exit_reason = KVM_EXIT_INTERNAL_ERROR;
		vcpu->run->internal.suberror = KVM_INTERNAL_ERROR_DELIVERY_EV;
		vcpu->run->internal.data[0] = vectoring_info;
		vcpu->run->internal.data[1] = exit_reason.full;
		vcpu->run->internal.data[2] = vmx_get_exit_qual(vcpu);
		if (exit_reason.basic == EXIT_REASON_EPT_MISCONFIG)
			vcpu->run->internal.data[ndata++] = vmx->exit_gpa;
		vcpu->run->internal.data[ndata++] = vcpu->arch.last_vmentry_cpu;
		vcpu->run->internal.ndata = ndata;
		return 0;
	}

	if (exit_fastpath != EXIT_FASTPATH_NONE)
		return 1;

	if (exit_reason.basic >= pkvm_vmx_max_exit_handlers)
		goto unexpected_vmexit;
#ifdef CONFIG_MITIGATION_RETPOLINE
	if (exit_reason.basic == EXIT_REASON_MSR_WRITE)
		return kvm_emulate_wrmsr(vcpu);
	else if (exit_reason.basic == EXIT_REASON_INTERRUPT_WINDOW)
		return handle_interrupt_window(vcpu);
	else if (exit_reason.basic == EXIT_REASON_EXTERNAL_INTERRUPT)
		return handle_external_interrupt(vcpu);
	else if (exit_reason.basic == EXIT_REASON_HLT)
		return handle_halt(vcpu);
	else if (exit_reason.basic == EXIT_REASON_EPT_MISCONFIG)
		return handle_ept_misconfig(vcpu);
#endif

	exit_handler_index = array_index_nospec((u16)exit_reason.basic,
						pkvm_vmx_max_exit_handlers);
	if (!pkvm_vmx_exit_handlers[exit_handler_index])
		goto unexpected_vmexit;

	return pkvm_vmx_exit_handlers[exit_handler_index](vcpu);

unexpected_vmexit:
	vcpu_unimpl(vcpu, "vmx: unexpected exit reason 0x%x\n",
		    exit_reason.full);
	vcpu->run->exit_reason = KVM_EXIT_INTERNAL_ERROR;
	vcpu->run->internal.suberror =
			KVM_INTERNAL_ERROR_UNEXPECTED_EXIT_REASON;
	vcpu->run->internal.ndata = 2;
	vcpu->run->internal.data[0] = exit_reason.full;
	vcpu->run->internal.data[1] = vcpu->arch.last_vmentry_cpu;
	return 0;
}

static int pkvm_check_processor_compat(void)
{
	return pkvm_hypercall(check_processor_compatibility);
}

static int pkvm_enable_virtualization_cpu(void)
{
	unsigned long pv_param_pa = __pa(this_cpu_ptr(&pv_param));
	int r;

	r = pkvm_hypercall(enable_virtualization_cpu, pv_param_pa);
	if (r)
		return r;

	intel_pt_handle_vmx(1);
	return 0;
}

static void pkvm_disable_virtualization_cpu(void)
{
	intel_pt_handle_vmx(0);
	pkvm_hypercall(disable_virtualization_cpu);
}

static void pkvm_emergency_disable_virtualization_cpu(void) { /* TODO */ }

static bool pkvm_has_emulated_msr(struct kvm *kvm, u32 index)
{
	switch (index) {
	case MSR_KVM_WALL_CLOCK:
	case MSR_KVM_WALL_CLOCK_NEW:
	case MSR_KVM_SYSTEM_TIME:
	case MSR_KVM_SYSTEM_TIME_NEW:
	case MSR_KVM_ASYNC_PF_EN:
	case MSR_KVM_ASYNC_PF_INT:
	case MSR_KVM_ASYNC_PF_ACK:
	case MSR_KVM_STEAL_TIME:
	case MSR_KVM_PV_EOI_EN:
	case MSR_KVM_POLL_CONTROL:
	case MSR_IA32_TSC_ADJUST:
	case MSR_IA32_TSC:
	case MSR_IA32_APICBASE:
	case APIC_BASE_MSR ... APIC_BASE_MSR + 0xff:
	case MSR_IA32_TSC_DEADLINE:
		return true;
	default:
		/*
		 * All other emulated MSRs are directly emulated by the pKVM
		 * hypervisor.
		 */
		break;
	}

	return false;
}

static int pkvm_vm_init(struct kvm *kvm)
{
	pr_info("Initializing pkvm VM\n");
	struct kvm_protected_vm *pkvm = &kvm->arch.pkvm;
	size_t pkvm_vm_sz;
	void *pkvm_vm;
	void *vm_init_pool;
	int ret;

	ret = vmx_vm_init(kvm);
	if (ret)
		return ret;

	INIT_LIST_HEAD(&pkvm->pinned_pages);
	spin_lock_init(&pkvm->pinned_page_lock);
	mutex_init(&pkvm->finalized_lock);
	pkvm->pvmfw_load_addr = INVALID_GPA;

	pkvm_vm_sz = PAGE_ALIGN(PKVM_SHADOW_VM_SIZE);
	pkvm_vm = alloc_pages_exact(pkvm_vm_sz, GFP_KERNEL_ACCOUNT);
	if (!pkvm_vm)
		return -ENOMEM;

	/* Single page for per VM pool init */
	vm_init_pool = (void *)__get_free_page(GFP_KERNEL_ACCOUNT);
	if (!vm_init_pool) {
		ret = -ENOMEM;
		goto free_page;
	}

	kvm_account_pgtable_pages(vm_init_pool, 1);

	ret = kvm_share_hyp(kvm, (void *)kvm + sizeof(struct kvm_vmx));
	if (ret)
		goto free_pgtable_page;

	// get_random_u32
	// mutate_log(pkvm_vm, pkvm_vm_sz);
	ret = pkvm_hypercall(vm_init, kvm, __pa(pkvm_vm), __pa(vm_init_pool));
	if (ret < 0)
		goto unshare;

	pkvm->pkvm_vm_handle = ret;

	if (pkvm_is_protected_vm(kvm))
		kvm->arch.has_protected_state = true;

	pr_info("pkvm protected %d\n", pkvm_is_protected_vm(kvm));
	return 0;

unshare:
	kvm_unshare_hyp(kvm, (void *)kvm + sizeof(struct kvm_vmx));
free_pgtable_page:
	kvm_account_pgtable_pages(vm_init_pool, -1);
	free_page((unsigned long)vm_init_pool);
free_page:
	free_pages_exact(pkvm_vm, pkvm_vm_sz);
	return ret;
}

static void pkvm_vm_destroy(struct kvm *kvm)
{
	struct kvm_protected_vm *pkvm = &kvm->arch.pkvm;
	struct kvm_pinned_page *ppage, *n;
	int ret;

	// mutate_log((void *)pkvm->pkvm_vm_handle, sizeof(pkvm->pkvm_vm_handle));
	ret = pkvm_hypercall(vm_destroy, pkvm->pkvm_vm_handle);
	if (ret)
		return;

	kvm_unshare_hyp(kvm, (void *)kvm + sizeof(struct kvm_vmx));

	free_pkvm_memcache(&pkvm->teardown_mc);
	free_pkvm_memcache(&pkvm->guest_mmu_teardown_mc);

	list_for_each_entry_safe(ppage, n, &pkvm->pinned_pages, list) {
		list_del(&ppage->list);
		put_page(ppage->page);
		kfree(ppage);
	}

	vmx_vm_destroy(kvm);
}

static void pkvm_unshare_vcpu(struct kvm_vcpu *vcpu)
{
	struct kvm_lapic *apic = vcpu->arch.apic;

	if (apic) {
		kvm_unshare_hyp(apic->regs, apic->regs + PAGE_SIZE);
		kvm_unshare_hyp(apic, (void *)apic + sizeof(struct kvm_lapic));
	}

	kvm_unshare_hyp(vcpu, (void *)vcpu + sizeof(struct vcpu_vmx));
}

static int pkvm_share_vcpu(struct kvm_vcpu *vcpu)
{
	struct kvm_lapic *apic = vcpu->arch.apic;
	int ret;

	ret = kvm_share_hyp(vcpu, (void *)vcpu + sizeof(struct vcpu_vmx));
	if (ret || !apic)
		return ret;

	ret = kvm_share_hyp(apic, (void *)apic + sizeof(struct kvm_lapic));
	if (ret)
		goto unshare_vcpu;

	ret = kvm_share_hyp(apic->regs, apic->regs + PAGE_SIZE);
	if (ret)
		goto unshare_apic;

	return 0;

unshare_apic:
	kvm_unshare_hyp(apic, (void *)apic + sizeof(struct kvm_lapic));
unshare_vcpu:
	kvm_unshare_hyp(vcpu, (void *)vcpu + sizeof(struct vcpu_vmx));
	return ret;
}

// phys_addr_t pkvm_virt_to_phys(void *v)
// {
//     return __pa(v);
// }
// void *next;
static int pkvm_vcpu_create(struct kvm_vcpu *vcpu)
{
	size_t pkvm_vcpu_sz, fpu_sz;
	void *pkvm_vcpu, *fpu;
	struct vcpu_vmx *vmx;
	struct page *page;
	int ret;

	BUILD_BUG_ON(offsetof(struct vcpu_vmx, vcpu) != 0);
	vmx = to_vmx(vcpu);

	INIT_LIST_HEAD(&vmx->pi_wakeup_list);

	/*
	 * If PML is turned on, failure on enabling PML just results in failure
	 * of creating the vcpu, therefore we can simplify PML logic (by
	 * avoiding dealing with cases, such as enabling PML partially on vcpus
	 * for the guest), etc.
	 */
	if (enable_pml) {
		page = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);
		if (!page)
			return -ENOMEM;
		vmx->pml_pg = page_to_virt(page);
	}

	ret = pkvm_alloc_loaded_vmcs(&vmx->vmcs01);
	if (ret < 0)
		goto free_pml;

	vmx->loaded_vmcs = &vmx->vmcs01;
	vmx->loaded_vmcs->cpu = -1;

	ret = -ENOMEM;

	if (vmcs_config.cpu_based_2nd_exec_ctrl & SECONDARY_EXEC_EPT_VIOLATION_VE) {
		BUILD_BUG_ON(sizeof(*vmx->ve_info) > PAGE_SIZE);

		/* ve_info must be page aligned. */
		page = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);
		if (!page)
			goto free_vmcs;

		vmx->ve_info = page_to_virt(page);
	}

	pkvm_vcpu_sz = PAGE_ALIGN(PKVM_SHADOW_VCPU_STATE_SIZE);
	pkvm_vcpu = alloc_pages_exact(pkvm_vcpu_sz, GFP_KERNEL_ACCOUNT);
	if (!pkvm_vcpu)
		goto free_ve;

	fpu_sz = pkvm_guest_initial_fpstate_size(vcpu->kvm);
	fpu = alloc_pages_exact(fpu_sz, GFP_KERNEL_ACCOUNT);
	if (!fpu)
		goto free_vcpu;

	ret = pkvm_share_vcpu(vcpu);
	if (ret)
		goto free_fpu;

	// mutate_log(pkvm_vcpu, pkvm_vcpu_sz);
	// mutate_log(fpu, fpu_sz);
	ret = pkvm_hypercall(vcpu_create, vcpu, __pa(pkvm_vcpu), __pa(fpu));
	if (ret < 0)
		goto unshare;

	vcpu->arch.pkvm_vcpu.handle = ret;

	// void* test = (void *)__get_free_page(GFP_KERNEL_ACCOUNT);
	// if (!test) {
	// 	ret = -ENOMEM;
	// 	goto unshare;
	// }

	// struct page *pages = alloc_pages(GFP_KERNEL, 1);  // order=1，两页连续
	// void *test = page_address(pages);   
	// next = page_address(pages + 1);

	// if (!test && !next) {
	// 	ret = -ENOMEM;
	// 	goto unshare;
	// }

	// // here we can control the memcache
	// memset(next, 0xAA, PAGE_SIZE);
	// // 验证
	// int corrupted = 0;
	// for (int i = 0; i < 0x800; i++) {
	// 	if (((char *)next)[i] != 0x00) {
	// 		corrupted = 1;
	// 		break;
	// 	}
	// }
	// pr_info("pkvm_fuzzer: next page first 0x800 bytes %s\n",
	// 		corrupted ? "NOT zeroed (HV did not cross page)" 
	// 				: "zeroed! cross-page memset confirmed");

	// // 检查第二页后半是否还是 0xAA（应该没被动）
	// int intact = 1;
	// for (int i = 0x800; i < PAGE_SIZE; i++) {
	// 	if (((char *)next)[i] != 0xAA) {
	// 		intact = 0;
	// 		break;
	// 	}
	// }
	// pr_info("pkvm_fuzzer: next page second 0x800 bytes %s\n",
	// 		intact ? "intact (0xAA)" : "corrupted");
	// pr_info("pkvm: test memcache with page %p %llx %p %llx\n", test, pkvm_virt_to_phys(test), next, pkvm_virt_to_phys(next));
	init_pkvm_mmu_memcache(&vcpu->arch.pkvm_vcpu.guest_mmu_memcache);
	// push_pkvm_memcache(&vcpu->arch.pkvm_vcpu.guest_mmu_memcache, test + 0x800, pkvm_virt_to_phys);


	return 0;

unshare:
	pkvm_unshare_vcpu(vcpu);
free_fpu:
	free_pages_exact(fpu, fpu_sz);
free_vcpu:
	free_pages_exact(pkvm_vcpu, pkvm_vcpu_sz);
free_ve:
	free_ve_info(vmx);
free_vmcs:
	pkvm_free_loaded_vmcs(vmx->loaded_vmcs);
free_pml:
	free_pml_buffer(vmx);
	return ret;
}

static void pkvm_vcpu_free(struct kvm_vcpu *vcpu)
{
	struct vcpu_vmx *vmx = to_vmx(vcpu);
	int ret;

	pkvm_vcpu_unload(vcpu);

	// mutate
	ret = pkvm_hypercall(vcpu_free, vcpu);
	if (ret) {
		pr_err("pkvm: failed to free pkvm_vcpu, err %d\n", ret);
		return;
	}

	pkvm_unshare_vcpu(vcpu);

	free_pkvm_memcache(&vcpu->kvm->arch.pkvm.teardown_mc);

	if (enable_pml)
		free_pml_buffer(vmx);
	pkvm_free_loaded_vmcs(vmx->loaded_vmcs);
	free_ve_info(vmx);
}

static void pkvm_vcpu_reset(struct kvm_vcpu *vcpu, bool init_event)
{
	struct vcpu_vmx *vmx = to_vmx(vcpu);
	// pr_info("pkvm: vcpu reset\n");
	if (!vcpu->arch.guest_state_protected && init_event){
		pkvm_hypercall(vcpu_reset, vcpu, init_event);
		// pr_info("pkvm: vcpu reset2\n");
	}
		
	// pr_info("pkvm: vcpu reset\n");
	/*
	 * The host response to inject interrupts to the guest. The pi_desc is
	 * the key structure for the host to inject interrupts via the posted
	 * interrupt mechanism. Its physical address is used for the
	 * POSTED_INTR_DESC_ADDR in the VMCS by the pkvm hypervisor. Initialize
	 * the pi_desc when reset vcpu.
	 */
	vmx->pi_desc.nv = POSTED_INTR_VECTOR;
	__pi_set_sn(&vmx->pi_desc);
	// pr_info("pkvm: vcpu reset\n");
	/*
	 * The CR0/CR4 guest-owned/rsvd bits are controlled by the pkvm
	 * hypervisor. The host VMM can assume all the bits in CR0/CR4 are owned
	 * by the guest.
	 */
	vcpu->arch.cr0_guest_owned_bits = ~0;
	vcpu->arch.cr4_guest_owned_bits = ~0;
	vcpu->arch.cr4_guest_rsvd_bits = 0;
	// pr_info("pkvm: vcpu reset\n");
	kvm_set_cr8(vcpu, 0);
	kvm_make_request(KVM_REQ_APIC_PAGE_RELOAD, vcpu);

	/* Enable x2apic by default */
	if (pkvm_is_protected_vcpu(vcpu)) {
		struct msr_data apic_base_msr;

		apic_base_msr.data = APIC_DEFAULT_PHYS_BASE |
				     LAPIC_MODE_X2APIC |
				     (kvm_vcpu_is_reset_bsp(vcpu) ? MSR_IA32_APICBASE_BSP : 0);
		apic_base_msr.host_initiated = true;
		// pr_info("pkvm: vcpu reset1\n");
		kvm_set_apic_base(vcpu, &apic_base_msr);
	}
	// pr_info("pkvm: vcpu reset\n");
}

static void pkvm_prepare_switch_to_guest(struct kvm_vcpu *vcpu) {}

static void pkvm_vcpu_load(struct kvm_vcpu *vcpu, int cpu)
{
	struct vcpu_vmx *vmx = to_vmx(vcpu);
	bool already_loaded;

	already_loaded = vmx->loaded_vmcs->cpu == cpu;
	if (!already_loaded)
		pkvm_vcpu_unload(vcpu);

	// mutate_log(vcpu, sizeof(*vcpu));
	pkvm_hypercall(vcpu_load, vcpu, cpu);

	if (!already_loaded)
		vmx->loaded_vmcs->cpu = cpu;

	vmx_vcpu_pi_load(vcpu, cpu);
}

static void pkvm_vcpu_put(struct kvm_vcpu *vcpu)
{
	vmx_vcpu_pi_put(vcpu);
}

static void pkvm_update_exception_bitmap(struct kvm_vcpu *vcpu)
{
	if (vcpu->arch.guest_state_protected)
		return;

	pkvm_hypercall(update_exception_bitmap, vcpu);
}

static int pkvm_get_feature_msr(u32 msr, u64 *data)
{
	switch (msr) {
	case KVM_FIRST_EMULATED_VMX_MSR ... KVM_LAST_EMULATED_VMX_MSR:
		return 1;
	default:
		return KVM_MSR_RET_UNSUPPORTED;
	}
}

static int pkvm_get_msr(struct kvm_vcpu *vcpu, struct msr_data *msr_info)
{
	if (pkvm_has_emulated_msr(vcpu->kvm, msr_info->index))
		return kvm_get_msr_common(vcpu, msr_info);

	// 保护状态下，无法直接读取MSR，需要通过hypervisor调用
	// 但是保护状态的检查是在host侧完成的，host不在可信侧，完全无意义
	if (!vcpu->arch.guest_state_protected) {
		struct msr_data *msr = get_this_pv_param(msr);
		int ret;

		*msr = *msr_info;
		// 发起vmcall 进入vmx root
		ret = pkvm_hypercall(get_msr, vcpu, msr);
		msr_info->data = msr->data;
		put_this_pv_param(msr);

		return ret;
	}

	// pkvm_hypercall()
	return 1;
}

static int pkvm_set_msr(struct kvm_vcpu *vcpu, struct msr_data *msr_info)
{
	if (pkvm_has_emulated_msr(vcpu->kvm, msr_info->index))
		return kvm_set_msr_common(vcpu, msr_info);

	if (!vcpu->arch.guest_state_protected) {
		struct msr_data *msr = get_this_pv_param(msr);
		int ret;

		*msr = *msr_info;
		ret = pkvm_hypercall(set_msr, vcpu, msr);
		put_this_pv_param(msr);

		return ret;
	}

	return 1;
}

static u64 pkvm_get_segment_base(struct kvm_vcpu *vcpu, int seg)
{
	struct vcpu_vmx *vmx = to_vmx(vcpu);
	ulong *p;

	if (vcpu->arch.guest_state_protected)
		return 0;

	p = &vmx->segment_cache.seg[seg].base;

	if (!pkvm_segment_cache_test(vmx, seg, SEG_FIELD_BASE)) {
		*p = pkvm_hypercall(get_segment_base, vcpu, seg);
		pkvm_segment_cache_set(vmx, seg, SEG_FIELD_BASE);
	}

	return *p;
}

static void pkvm_get_segment(struct kvm_vcpu *vcpu, struct kvm_segment *var, int seg)
{
	struct vcpu_vmx *vmx = to_vmx(vcpu);
	struct kvm_save_segment *segment;
	u32 ar;

	if (vcpu->arch.guest_state_protected) {
		memset(var, 0, sizeof(*var));
		return;
	}

	if (!pkvm_segment_cache_test(vmx, seg, SEG_FIELD_SEL) ||
	    !pkvm_segment_cache_test(vmx, seg, SEG_FIELD_BASE) ||
	    !pkvm_segment_cache_test(vmx, seg, SEG_FIELD_LIMIT) ||
	    !pkvm_segment_cache_test(vmx, seg, SEG_FIELD_AR)) {
		struct kvm_segment *pkvm_var = get_this_pv_param(seg);

		// mutate_log(pkvm_var, sizeof(*pkvm_var));
		// mutate_log(seg, sizeof(seg));
		pkvm_hypercall(get_segment, vcpu, pkvm_var, seg);

		pkvm_cache_segment(vmx, pkvm_var, seg);

		put_this_pv_param(pkvm_var);
	}

	segment = &vmx->segment_cache.seg[seg];
	var->selector = segment->selector;
	var->base = segment->base;
	var->limit = segment->limit;
	ar = segment->ar;
	var->unusable = (ar >> 16) & 1;
	var->type = ar & 15;
	var->s = (ar >> 4) & 1;
	var->dpl = (ar >> 5) & 3;
	/*
	 * Some userspaces do not preserve unusable property. Since usable
	 * segment has to be present according to VMX spec we can use present
	 * property to amend userspace bug by making unusable segment always
	 * nonpresent. vmx_segment_access_rights() already marks nonpresent
	 * segment as unusable.
	 */
	var->present = !var->unusable;
	var->avl = (ar >> 12) & 1;
	var->l = (ar >> 13) & 1;
	var->db = (ar >> 14) & 1;
	var->g = (ar >> 15) & 1;
}

static void pkvm_set_segment(struct kvm_vcpu *vcpu, struct kvm_segment *var, int seg)
{
	struct kvm_segment *pkvm_var;

	if (vcpu->arch.guest_state_protected)
		return;

	pkvm_var = get_this_pv_param(seg);
	*pkvm_var = *var;
	pkvm_hypercall(set_segment, vcpu, pkvm_var, seg);
	put_this_pv_param(pkvm_var);
}

static int pkvm_get_cpl(struct kvm_vcpu *vcpu)
{
	struct vcpu_vmx *vmx = to_vmx(vcpu);
	int seg = VCPU_SREG_SS;
	u32 ar;

	if (vcpu->arch.guest_state_protected ||
	    WARN_ON_ONCE(!pkvm_segment_cache_test(vmx, seg, SEG_FIELD_AR)))
		return 0;

	ar = vmx->segment_cache.seg[seg].ar;
	return VMX_AR_DPL(ar);
}

static void pkvm_get_cs_db_l_bits(struct kvm_vcpu *vcpu, int *db, int *l)
{
	struct vcpu_vmx *vmx = to_vmx(vcpu);
	int seg = VCPU_SREG_CS;
	u32 ar;

	if (vcpu->arch.guest_state_protected ||
	    WARN_ON_ONCE(!pkvm_segment_cache_test(vmx, seg, SEG_FIELD_AR))) {
		*db = *l = 0;
		return;
	}

	ar = vmx->segment_cache.seg[seg].ar;
	*db = (ar >> 14) & 1;
	*l = (ar >> 13) & 1;
}

static bool pkvm_is_valid_cr0(struct kvm_vcpu *vcpu, unsigned long cr0)
{
	return true;
}

static void pkvm_set_cr0(struct kvm_vcpu *vcpu, unsigned long cr0)
{
	if (!vcpu->arch.guest_state_protected)
		pkvm_hypercall(set_cr0, vcpu, cr0);

	vcpu->arch.cr0 = cr0;
}

static void pkvm_post_set_cr3(struct kvm_vcpu *vcpu, unsigned long cr3)
{
	if (vcpu->arch.guest_state_protected)
		return;

	pkvm_hypercall(post_set_cr3, vcpu, cr3);
}

static bool pkvm_is_valid_cr4(struct kvm_vcpu *vcpu, unsigned long cr4)
{
	/* No VMX emulation in the pkvm hypervisor */
	if (cr4 & X86_CR4_VMXE)
		return false;

	return true;
}

static void pkvm_set_cr4(struct kvm_vcpu *vcpu, unsigned long cr4)
{
	if (!vcpu->arch.guest_state_protected)
		pkvm_hypercall(set_cr4, vcpu, cr4);

	vcpu->arch.cr4 = cr4;
}

static int pkvm_set_efer(struct kvm_vcpu *vcpu, u64 efer)
{
	int ret = -EINVAL;

	if (!vcpu->arch.guest_state_protected)
		ret = pkvm_hypercall(set_efer, vcpu, efer);

	vcpu->arch.efer = efer;
	return ret;
}

static void pkvm_access_idt_gdt(struct kvm_vcpu *vcpu, struct desc_ptr *dt,
				bool set, bool idt)
{
	struct desc_ptr *desc;

	if (vcpu->arch.guest_state_protected) {
		if (!set)
			memset(dt, 0, sizeof(*dt));
		return;
	}

	desc = get_this_pv_param(desc);

	if (set) {
		desc->size = dt->size;
		desc->address = dt->address;
		if (idt)
			pkvm_hypercall(set_idt, vcpu, desc);
		else
			pkvm_hypercall(set_gdt, vcpu, desc);
	} else {
		if (idt)
			pkvm_hypercall(get_idt, vcpu, desc);
		else
			pkvm_hypercall(get_gdt, vcpu, desc);
		dt->size = desc->size;
		dt->address = desc->address;
	}

	put_this_pv_param(desc);
}

static void pkvm_get_idt(struct kvm_vcpu *vcpu, struct desc_ptr *dt)
{
	pkvm_access_idt_gdt(vcpu, dt, false, true);
}

static void pkvm_set_idt(struct kvm_vcpu *vcpu, struct desc_ptr *dt)
{
	pkvm_access_idt_gdt(vcpu, dt, true, true);
}

static void pkvm_get_gdt(struct kvm_vcpu *vcpu, struct desc_ptr *dt)
{
	pkvm_access_idt_gdt(vcpu, dt, false, false);
}

static void pkvm_set_gdt(struct kvm_vcpu *vcpu, struct desc_ptr *dt)
{
	pkvm_access_idt_gdt(vcpu, dt, true, false);
}

static void pkvm_set_dr7(struct kvm_vcpu *vcpu, unsigned long val)
{
	if (vcpu->arch.guest_state_protected)
		return;

	pkvm_hypercall(set_dr7, vcpu, val);
}

static void pkvm_sync_dirty_debug_regs(struct kvm_vcpu *vcpu) {}

static void pkvm_cache_reg(struct kvm_vcpu *vcpu, enum kvm_reg reg)
{
	kvm_register_mark_available(vcpu, reg);

	if (vcpu->arch.guest_state_protected)
		return;

	switch (reg) {
	case VCPU_REGS_RSP:
	case VCPU_REGS_RIP:
	case VCPU_EXREG_PDPTR:
	case VCPU_EXREG_CR0:
	case VCPU_EXREG_CR3:
	case VCPU_EXREG_CR4:
		pkvm_hypercall(cache_reg, vcpu, reg);
		break;
	default:
		KVM_BUG_ON(1, vcpu->kvm);
		break;
	}
}

static unsigned long pkvm_get_rflags(struct kvm_vcpu *vcpu)
{
	struct vcpu_vmx *vmx = to_vmx(vcpu);

	if (!kvm_register_is_available(vcpu, VCPU_EXREG_RFLAGS)) {
		kvm_register_mark_available(vcpu, VCPU_EXREG_RFLAGS);
		if (vcpu->arch.guest_state_protected)
			vmx->rflags = 0;
		else
			vmx->rflags = pkvm_hypercall(get_rflags, vcpu);
	}

	return vmx->rflags;
}

static void pkvm_set_rflags(struct kvm_vcpu *vcpu, unsigned long rflags)
{
	kvm_register_mark_available(vcpu, VCPU_EXREG_RFLAGS);
	to_vmx(vcpu)->rflags = rflags;
	if (vcpu->arch.guest_state_protected)
		return;
	pkvm_hypercall(set_rflags, vcpu, rflags);
}

static bool pkvm_get_if_flag(struct kvm_vcpu *vcpu)
{
	return pkvm_get_rflags(vcpu) & X86_EFLAGS_IF;
}

static void pkvm_flush_tlb_all(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(flush_tlb_all, vcpu);
}

static void pkvm_flush_tlb_current(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(flush_tlb_current, vcpu);
}

static void pkvm_flush_tlb_gva(struct kvm_vcpu *vcpu, gva_t addr)
{
	pkvm_hypercall(flush_tlb_gva, vcpu, addr);
}

static void pkvm_flush_tlb_guest(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(flush_tlb_guest, vcpu);
}

void vmx_do_nmi_irqoff(void);

static int pkvm_vcpu_pre_run(struct kvm_vcpu *vcpu)
{
	struct kvm_protected_vm *pkvm = &vcpu->kvm->arch.pkvm;
	int ret;

	if (unlikely(pkvm_is_protected_vcpu(vcpu) && !kvm_vcpu_has_run(vcpu) &&
		     kvm_vcpu_is_reset_bsp(vcpu))) {
		mutex_lock(&pkvm->finalized_lock);
		ret = pkvm_hypercall(vm_finalize, pkvm->pkvm_vm_handle);
		mutex_unlock(&pkvm->finalized_lock);
		if (ret < 0)
			return ret;
	}

	return 1;
}

// pr_info("pkvm mutate %s size=%zu val=0x%llx\n",           \
//         #ptr, (size_t)(sz),                           \
//         (sz) <= 8 ? (u64)(*(unsigned long long *)(ptr)) \
//                   : *(u64 *)(ptr));                   \

void random_call(struct kvm_vcpu *vcpu, unsigned int func_id);
#define mutate_log(ptr, sz) do {                          \
    mutate((ptr), (sz));                                  \
	pr_info("pkvm mutate %s size=%zu val=0x%llx\n",           \
        #ptr, (size_t)(sz),                           \
        (sz) <= 8 ? (u64)(*(unsigned long long *)(ptr)) \
                  : *(u64 *)(ptr));                   \
} while (0)
static fastpath_t pkvm_vcpu_run(struct kvm_vcpu *vcpu, u64 run_flags)
{
	struct pkvm_fuzz_exec fuzz_exec;
	bool force_immediate_exit = run_flags & KVM_RUN_FORCE_IMMEDIATE_EXIT;
	struct vcpu_vmx *vmx = to_vmx(vcpu);
	unsigned long reqs_to_host;
	fastpath_t exit_fastpath;

	// random call
	/* Record the guest's net vcpu time for enforced NMI injections. */
	if (unlikely(!enable_vnmi &&
		     vmx->loaded_vmcs->soft_vnmi_blocked))
		vmx->loaded_vmcs->entry_time = ktime_get();

	trace_kvm_entry(vcpu, force_immediate_exit);

	kvm_wait_lapic_expire(vcpu);

	guest_state_enter_irqoff();

	vcpu->arch.nmi_injected = false;
	kvm_clear_exception_queue(vcpu);
	kvm_clear_interrupt_queue(vcpu);

	vmx->exit_reason.full = 0xdead;
	vmx->fail = 0;

	vcpu->arch.regs_avail &= ~VMX_REGS_LAZY_LOAD_SET;
	// unsigned long guest_rip = kvm_rip_read(vcpu);

	// pr_info("pkvm_vcpu_run: vcpu_id %d, PC (RIP) %lx\n", vcpu->vcpu_id, guest_rip);
	// pkvm_high.c, pkvm_vcpu_run() 里，pkvm_hypercall(vcpu_run) 之前
	if (!kvm_vcpu_has_run(vcpu)) {
		// unsigned long guest_rip = vmcs_readl(GUEST_RIP);  // = 0x0，就是 GPA

		// // GPA → HVA：通过 memslot 查
		// struct kvm_memory_slot *slot = gfn_to_memslot(vcpu->kvm,
		// 								gpa_to_gfn(guest_rip));
		// unsigned long hva = gfn_to_hva(vcpu->kvm, gpa_to_gfn(guest_rip));

		// struct page *page = NULL;
		// int npages = get_user_pages_fast(hva, 1, 0, &page);
		// if (npages == 1) {
		// 	unsigned long hpa = page_to_phys(page) | (hva & ~PAGE_MASK);
		// 	pr_info("pkvm: HPA=0x%lx\n", hpa);
		// 	put_page(page);
		// }

		// pr_info("pkvm: first entry GPA=0x%lx HVA=0x%lx\n",
		// 		guest_rip, hva);
	}else{

		// int corrupted = 0;
		// for (int i = 0; i < 0x800; i++) {
		// 	if (((char *)next)[i] != 0x00) {
		// 		corrupted = 1;
		// 		break;
		// 	}
		// }
		// pr_info("pkvm_fuzzer: next page first 0x800 bytes %s\n",
		// 		corrupted ? "NOT zeroed (HV did not cross page)" 
		// 				: "zeroed! cross-page memset confirmed");

		// // 检查第二页后半是否还是 0xAA（应该没被动）
		// int intact = 1;
		// for (int i = 0x800; i < PAGE_SIZE; i++) {
		// 	if (((char *)next)[i] != 0xAA) {
		// 		intact = 0;
		// 		break;
		// 	}
		// }
		// pr_info("pkvm_fuzzer: next page second 0x800 bytes %s\n",
		// 		intact ? "intact (0xAA)" : "corrupted");
		// pr_info("pkvm_vcpu_run: vcpu_id %d\n", vcpu->vcpu_id);

		if (pkvm_fuzz_prepare_exec(&fuzz_exec)) {
			pkvm_fuzz_current_exec = &fuzz_exec;
			pr_info("pkvm_fuzz: case_id=%llu func=%u flags=0x%x\n",
				fuzz_exec.case_id, fuzz_exec.func_id, fuzz_exec.flags);
			random_call(vcpu, fuzz_exec.func_id);
			pkvm_fuzz_current_exec = NULL;
		} else {
			unsigned int func_id;

			mutate_log(&func_id, sizeof(int));
			random_call(vcpu, func_id);
		}
	}
	
	reqs_to_host = pkvm_hypercall(vcpu_run, vcpu, force_immediate_exit);   //HYPERCALL
	vcpu->arch.regs_dirty = 0;

	/*
	 * FIXME: The host still needs to pre-configure pVM's vcpu state for
	 * booting. Once the vcpu has started running, this will be dis-allowed
	 * by the pkvm hypervisor. So the guest_state_protected flag has to be
	 * set after the vcpu has started running. This is a temporary solution.
	 * Once the host doesn't need to do so, then the guest_state_protected
	 * can be enabled earlier.
	 */
	if (unlikely(vcpu->kvm->arch.has_protected_state &&
		     !vcpu->arch.guest_state_protected)) {
		vcpu->arch.guest_state_protected = true;
		/*
		 * Mark the guest_fpu as confidential to avoid the host VM
		 * switching FPU for the pVM as this will be done by the pkvm
		 * hypervisor.
		 */
		fpstate_set_confidential(&vcpu->arch.guest_fpu);
	}

	if (unlikely(vmx->exit_reason.full == 0xdead)) {
		vmx->fail = 1;
	} else if ((u16)vmx->exit_reason.basic == EXIT_REASON_EXCEPTION_NMI &&
	    is_nmi(vmx_get_intr_info(vcpu))) {
		kvm_before_interrupt(vcpu, KVM_HANDLING_NMI);
		if (cpu_feature_enabled(X86_FEATURE_FRED))
			fred_entry_from_kvm(EVENT_TYPE_NMI, NMI_VECTOR);
		else
			vmx_do_nmi_irqoff();
		kvm_after_interrupt(vcpu);
	}

	guest_state_exit_irqoff();

	if (unlikely(vmx->fail))
		return EXIT_FASTPATH_NONE;

	if (unlikely((u16)vmx->exit_reason.basic == EXIT_REASON_MCE_DURING_VMENTRY))
		kvm_machine_check();

	trace_kvm_exit(vcpu, KVM_ISA_VMX);

	if (unlikely(vmx->exit_reason.failed_vmentry))
		return EXIT_FASTPATH_NONE;

	if (unlikely(!enable_vnmi &&
		     vmx->loaded_vmcs->soft_vnmi_blocked))
		vmx->loaded_vmcs->vnmi_blocked_time +=
			ktime_to_ns(ktime_sub(ktime_get(),
					      vmx->loaded_vmcs->entry_time));

	if (vcpu->arch.exception.pending || vcpu->arch.exception.injected)
		kvm_make_request(KVM_REQ_EVENT, vcpu);

	exit_fastpath = EXIT_FASTPATH_EXIT_HANDLED;
	if (reqs_to_host) {
		if (test_and_clear_bit(HOST_HANDLE_EXIT, &reqs_to_host))
			exit_fastpath = EXIT_FASTPATH_NONE;

		if (test_and_clear_bit(HOST_RESET_MMU, &reqs_to_host))
			kvm_mmu_reset_context(vcpu);

		if (test_and_clear_bit(HOST_INIT_MMU, &reqs_to_host))
			kvm_init_mmu(vcpu);

		if (test_and_clear_bit(HOST_HANDLE_GUESTDBG_SINGLESTEP, &reqs_to_host)) {
			struct kvm_run *kvm_run = vcpu->run;

			kvm_run->debug.arch.dr6 = DR6_BS | DR6_ACTIVE_LOW;
			kvm_run->debug.arch.pc = kvm_get_linear_rip(vcpu);
			kvm_run->debug.arch.exception = DB_VECTOR;
			kvm_run->exit_reason = KVM_EXIT_DEBUG;

			exit_fastpath = EXIT_FASTPATH_EXIT_USERSPACE;
		}
	}

	if (exit_fastpath == EXIT_FASTPATH_EXIT_HANDLED ||
	    exit_fastpath == EXIT_FASTPATH_EXIT_USERSPACE)
		return exit_fastpath;

	return pkvm_exit_handlers_fastpath(vcpu);
}

static int pkvm_handle_exit(struct kvm_vcpu *vcpu, fastpath_t exit_fastpath)
{
	int ret = __pkvm_handle_exit(vcpu, exit_fastpath);

	/*
	 * Exit to user space when bus lock detected to inform that there is
	 * a bus lock in guest.
	 */
	if (to_vmx(vcpu)->exit_reason.bus_lock_detected) {
		if (ret > 0)
			vcpu->run->exit_reason = KVM_EXIT_X86_BUS_LOCK;

		vcpu->run->flags |= KVM_RUN_X86_BUS_LOCK;
		return 0;
	}
	return ret;
}

static int pkvm_skip_emulated_instruction(struct kvm_vcpu *vcpu)
{
	if (vcpu->arch.guest_state_protected)
		return 1;

	if (vcpu->arch.event_exit_inst_len) {
		unsigned long rip, orig_rip;

		orig_rip = kvm_rip_read(vcpu);
		rip = orig_rip + vcpu->arch.event_exit_inst_len;
#ifdef CONFIG_X86_64
		/*
		 * We need to mask out the high 32 bits of RIP if not in 64-bit
		 * mode, but just finding out that we are in 64-bit mode is
		 * quite expensive.  Only do it if there was a carry.
		 */
		if (unlikely(((rip ^ orig_rip) >> 31) == 3) && !is_64_bit_mode(vcpu))
			rip = (u32)rip;
#endif
		kvm_rip_write(vcpu, rip);
	} else if (!kvm_emulate_instruction(vcpu, EMULTYPE_SKIP)) {
		return 0;
	}

	/* skipping an emulated instruction also counts */
	pkvm_hypercall(set_interrupt_shadow, vcpu, 0);

	return 1;
}

static void pkvm_update_emulated_instruction(struct kvm_vcpu *vcpu) {}

static void pkvm_set_interrupt_shadow(struct kvm_vcpu *vcpu, int mask)
{
	if (vcpu->arch.guest_state_protected)
		return;

	pkvm_hypercall(set_interrupt_shadow, vcpu, mask);
}

static u32 pkvm_get_interrupt_shadow(struct kvm_vcpu *vcpu)
{
	if (vcpu->arch.guest_state_protected)
		return 0;

	return pkvm_hypercall(get_interrupt_shadow, vcpu);
}

static void pkvm_inject_irq(struct kvm_vcpu *vcpu, bool reinjected)
{
	trace_kvm_inj_virq(vcpu->arch.interrupt.nr,
			   vcpu->arch.interrupt.soft, reinjected);

	++vcpu->stat.irq_injections;

	pkvm_hypercall(inject_irq, vcpu);
}

static void pkvm_inject_nmi(struct kvm_vcpu *vcpu)
{
	++vcpu->stat.nmi_injections;

	pkvm_hypercall(inject_nmi, vcpu);
}

static void pkvm_inject_exception(struct kvm_vcpu *vcpu)
{
	KVM_BUG_ON(pkvm_is_protected_vcpu(vcpu), vcpu->kvm);

	pkvm_hypercall(inject_exception, vcpu);
}

static void pkvm_cancel_injection(struct kvm_vcpu *vcpu)
{
	vcpu->arch.nmi_injected = false;
	kvm_clear_exception_queue(vcpu);
	kvm_clear_interrupt_queue(vcpu);

	pkvm_hypercall(cancel_injection, vcpu);

	if (vcpu->arch.nmi_injected ||
	    vcpu->arch.interrupt.injected ||
	    vcpu->arch.exception.injected)
		kvm_make_request(KVM_REQ_EVENT, vcpu);
}

static int pkvm_interrupt_allowed(struct kvm_vcpu *vcpu, bool for_injection)
{
	return pkvm_hypercall(interrupt_allowed, vcpu, for_injection);
}

static int pkvm_nmi_allowed(struct kvm_vcpu *vcpu, bool for_injection)
{
	return pkvm_hypercall(nmi_allowed, vcpu, for_injection);
}

static bool pkvm_get_nmi_mask(struct kvm_vcpu *vcpu)
{
	return pkvm_hypercall(get_nmi_mask, vcpu);
}

static void pkvm_set_nmi_mask(struct kvm_vcpu *vcpu, bool masked)
{
	if (vcpu->arch.guest_state_protected)
		return;

	pkvm_hypercall(set_nmi_mask, vcpu, masked);
}

static void pkvm_enable_nmi_window(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(enable_nmi_window, vcpu);
}

static void pkvm_enable_irq_window(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(enable_irq_window, vcpu);
}

static void pkvm_update_cr8_intercept(struct kvm_vcpu *vcpu, int tpr, int irr)
{
	pkvm_hypercall(update_cr8_intercept, vcpu, tpr, irr);
}

static void pkvm_set_virtual_apic_mode(struct kvm_vcpu *vcpu)
{
	if (!lapic_in_kernel(vcpu))
		return;

	pkvm_hypercall(set_virtual_apic_mode, vcpu, vcpu->arch.apic_base);
}

static void pkvm_set_apic_access_page_addr(struct kvm_vcpu *vcpu)
{
	/* No virtual apic access support in the pkvm hypervisor */
}

static void pkvm_refresh_apicv_exec_ctrl(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(refresh_apicv_exec_ctrl, vcpu);
}

static void pkvm_load_eoi_exitmap(struct kvm_vcpu *vcpu, u64 *eoi_exit_bitmap)
{
	u64 *exitmap;

	if (!kvm_vcpu_apicv_active(vcpu))
		return;

	exitmap = get_this_pv_param(eoi_exit_bitmap[0]);

	exitmap[0] = eoi_exit_bitmap[0];
	exitmap[1] = eoi_exit_bitmap[1];
	exitmap[2] = eoi_exit_bitmap[2];
	exitmap[3] = eoi_exit_bitmap[3];

	pkvm_hypercall(load_eoi_exitmap, vcpu, exitmap);

	put_this_pv_param(exitmap);
}

static void pkvm_hwapic_irr_update(struct kvm_vcpu *vcpu, int max_irr)
{
	pkvm_hypercall(hwapic_irr_update, vcpu, max_irr);
}

static void pkvm_hwapic_isr_update(struct kvm_vcpu *vcpu, int max_isr)
{
	pkvm_hypercall(hwapic_isr_update, vcpu, max_isr);
}

static int pkvm_sync_pir_to_irr(struct kvm_vcpu *vcpu)
{
	struct vcpu_vmx *vmx = to_vmx(vcpu);
	int max_irr;
	bool got_posted_interrupt;

	if (KVM_BUG_ON(!enable_apicv, vcpu->kvm))
		return -EIO;

	if (pi_test_on(&vmx->pi_desc)) {
		pi_clear_on(&vmx->pi_desc);
		/*
		 * IOMMU can write to PID.ON, so the barrier matters even on UP.
		 * But on x86 this is just a compiler barrier anyway.
		 */
		smp_mb__after_atomic();
		got_posted_interrupt =
			kvm_apic_update_irr(vcpu, vmx->pi_desc.pir, &max_irr);
	} else {
		max_irr = kvm_lapic_find_highest_irr(vcpu);
		got_posted_interrupt = false;
	}

	/*
	 * Newly recognized interrupts are injected via either virtual interrupt
	 * delivery (RVI) or KVM_REQ_EVENT.  Virtual interrupt delivery is
	 * disabled in two cases:
	 *
	 * 1) If L2 is running and the vCPU has a new pending interrupt.  If L1
	 * wants to exit on interrupts, KVM_REQ_EVENT is needed to synthesize a
	 * VM-Exit to L1.  If L1 doesn't want to exit, the interrupt is injected
	 * into L2, but KVM doesn't use virtual interrupt delivery to inject
	 * interrupts into L2, and so KVM_REQ_EVENT is again needed.
	 *
	 * 2) If APICv is disabled for this vCPU, assigned devices may still
	 * attempt to post interrupts.  The posted interrupt vector will cause
	 * a VM-Exit and the subsequent entry will call sync_pir_to_irr.
	 */
	if (!is_guest_mode(vcpu) && kvm_vcpu_apicv_active(vcpu) && max_irr != -1)
		pkvm_hypercall(hwapic_irr_update, vcpu, max_irr);
	else if (got_posted_interrupt)
		kvm_make_request(KVM_REQ_EVENT, vcpu);

	return max_irr;
}

static void pkvm_get_exit_info(struct kvm_vcpu *vcpu, u32 *reason, u64 *info1,
			       u64 *info2, u32 *intr_info, u32 *error_code)
{
	struct vcpu_vmx *vmx = to_vmx(vcpu);

	*reason = vmx->exit_reason.full;
	*info1 = vmx_get_exit_qual(vcpu);
	if (!(vmx->exit_reason.failed_vmentry)) {
		*info2 = vmx->idt_vectoring_info;
		*intr_info = vmx->exit_intr_info;
		if (is_exception_with_error_code(*intr_info))
			*error_code = vmx->error_code;
		else
			*error_code = 0;
	} else {
		*info2 = 0;
		*intr_info = 0;
		*error_code = 0;
	}
}

static int pkvm_vcpu_realloc_fpstate(struct kvm_vcpu *vcpu)
{
	unsigned long old_fpspa;
	size_t fpsize;
	void *fps;

	fpsize = PAGE_ALIGN(vcpu->arch.guest_fpu.fpstate->size +
			    ALIGN(offsetof(struct fpstate, regs), 64));
	fps = alloc_pages_exact(fpsize, GFP_KERNEL_ACCOUNT);
	if (!fps)
		return -ENOMEM;

	old_fpspa = pkvm_hypercall(vcpu_add_fpstate, vcpu, __pa(fps), fpsize);
	if (old_fpspa == __pa(fps)) {
		free_pages_exact(fps, fpsize);
	} else if (VALID_PAGE(old_fpspa)) {
		fps = __va(old_fpspa);
		fpsize = *(size_t *)fps;
		free_pages_exact(fps, fpsize);
	}

	return 0;
}

static void pkvm_vcpu_after_set_cpuid(struct kvm_vcpu *vcpu)
{
	struct kvm_cpuid_entry2 *e2 = vcpu->arch.cpuid_entries;
	int nent = vcpu->arch.cpuid_nent;
	unsigned long unused_pa;
	void *entries;
	size_t size;

	/*
	 * XSAVES is effectively enabled if and only if XSAVE is also exposed
	 * to the guest.  XSAVES depends on CR4.OSXSAVE, and CR4.OSXSAVE can be
	 * set if and only if XSAVE is supported.
	 */
	if (boot_cpu_has(X86_FEATURE_XSAVE) &&
	    guest_cpuid_has(vcpu, X86_FEATURE_XSAVE))
		kvm_governed_feature_check_and_set(vcpu, X86_FEATURE_XSAVES);

	kvm_governed_feature_check_and_set(vcpu, X86_FEATURE_LAM);

	if (vcpu->arch.guest_state_protected || !e2 || !nent)
		return;

	/*
	 * With exposing the FPU dynamic feature via the cpuid, the fpstate
	 * allocated when creating the vcpu may not be sufficient for the
	 * guest. As the pVM's FPU state is managed by the pkvm hypervisor
	 * while the npVM's FPU state is managed by the host, re-allocating the
	 * fpstate is only necessary for the pVM, and should be done before
	 * adding the new cpuid entries to the pkvm hypervisor.
	 */
	if ((vcpu->arch.guest_fpu.xfeatures & XFEATURE_MASK_USER_DYNAMIC) &&
	    pkvm_is_protected_vcpu(vcpu) &&
	    pkvm_vcpu_realloc_fpstate(vcpu))
		return;

	size = sizeof(struct kvm_cpuid_entry2) * nent;
	entries = alloc_pages_exact(size, GFP_KERNEL_ACCOUNT);
	if (!entries) {
		kvm_err("Failed to allocate cpuid pages for pkvm vcpu\n");
		return;
	}

	memcpy(entries, (void *)e2, size);

	unused_pa = pkvm_hypercall(vcpu_after_set_cpuid, vcpu,
				  __pa(entries), PAGE_ALIGN(size));
	if (unused_pa == __pa(entries)) {
		kvm_err("Failed to set cpuid pages for pkvm vcpu\n");
		free_pages_exact(entries, size);
	} else if (VALID_PAGE(unused_pa)) {
		entries = __va(unused_pa);
		size = *(size_t *)entries;
		free_pages_exact(entries, size);
	}
}

static u64 pkvm_get_l2_tsc_offset(struct kvm_vcpu *vcpu)
{
	return 0;
}

static u64 pkvm_get_l2_tsc_multiplier(struct kvm_vcpu *vcpu)
{
	return kvm_caps.default_tsc_scaling_ratio;
}

static void pkvm_write_tsc_offset(struct kvm_vcpu *vcpu)
{
	/*
	 * TODO: Not to write tsc_offset if the PV interface can be secure
	 * enforced.
	 */
	pkvm_hypercall(write_tsc_offset, vcpu, vcpu->arch.tsc_offset);
}

static void pkvm_write_tsc_multiplier(struct kvm_vcpu *vcpu)
{
	/*
	 * TODO: Not to write tsc_multiplier if the PV interface can be secure
	 * enforced.
	 */
	pkvm_hypercall(write_tsc_multiplier, vcpu, vcpu->arch.tsc_scaling_ratio);
}

static void pkvm_load_mmu_pgd(struct kvm_vcpu *vcpu, hpa_t root_hpa, int root_level)
{
	pkvm_hypercall(load_mmu_pgd, vcpu, root_hpa, root_level);
}

static int pkvm_check_intercept(struct kvm_vcpu *vcpu,
				struct x86_instruction_info *info,
				enum x86_intercept_stage stage,
				struct x86_exception *exception)
{
	return X86EMUL_UNHANDLEABLE;
}

static void pkvm_setup_mce(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(setup_mce, vcpu, vcpu->arch.mcg_cap);
}

#ifdef CONFIG_KVM_SMM
static int pkvm_smi_allowed(struct kvm_vcpu *vcpu, bool for_injection)
{
	return false;
}

static int pkvm_enter_smm(struct kvm_vcpu *vcpu, union kvm_smram *smram)
{
	return -EINVAL;
}

static int pkvm_leave_smm(struct kvm_vcpu *vcpu, const union kvm_smram *smram)
{
	return -EINVAL;
}

static void pkvm_enable_smi_window(struct kvm_vcpu *vcpu) {}
#endif

static bool pkvm_apic_init_signal_blocked(struct kvm_vcpu *vcpu)
{
	return false;
}

static void pkvm_migrate_timers(struct kvm_vcpu *vcpu) {}

static int pkvm_check_emulate_instruction(struct kvm_vcpu *vcpu, int emul_type,
					  void *insn, int insn_len)
{
	/*
	 * This can only be triggered when the host is emulating a MMIO
	 * instruction. For the pVM, this shouldn't happen if the pVM is
	 * enlighted to use hypercall to access MMIO. Or the pVM still expects
	 * receiving #VE, then returns X86EMUL_RETRY_INSTR to let the pVM to retry
	 * after clearing the suppress #VE bit in the shadow EPT.
	 */
	if (pkvm_is_protected_vcpu(vcpu))
		return X86EMUL_RETRY_INSTR;

	/* For npVM, the instruction can be emulated */
	return X86EMUL_CONTINUE;
}

static void pkvm_msr_filter_changed(struct kvm_vcpu *vcpu) {}

static int pkvm_complete_emulated_msr(struct kvm_vcpu *vcpu, int err)
{
	if (err)
		return pkvm_hypercall(complete_emulated_msr, vcpu, err);

	return pkvm_is_protected_vcpu(vcpu) ? 1 : kvm_skip_emulated_instruction(vcpu);
}

static void pkvm_update_cpuid_runtime(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(update_cpuid_runtime, vcpu);
}

#define VMX_REQUIRED_APICV_INHIBITS				\
	(BIT(APICV_INHIBIT_REASON_DISABLED) |			\
	 BIT(APICV_INHIBIT_REASON_ABSENT) |			\
	 BIT(APICV_INHIBIT_REASON_HYPERV) |			\
	 BIT(APICV_INHIBIT_REASON_BLOCKIRQ) |			\
	 BIT(APICV_INHIBIT_REASON_PHYSICAL_ID_ALIASED) |	\
	 BIT(APICV_INHIBIT_REASON_APIC_ID_MODIFIED) |		\
	 BIT(APICV_INHIBIT_REASON_APIC_BASE_MODIFIED))

static void pkvm_leave_nested(struct kvm_vcpu *vcpu) {}
static bool pkvm_nested_is_exception_vmexit(struct kvm_vcpu *vcpu, u8 vector,
					    u32 error_code)
{
	return false;
}
static int pkvm_check_nested_events(struct kvm_vcpu *vcpu) { return 0; }
static void pkvm_nested_triple_fault(struct kvm_vcpu *vcpu) {}
static bool pkvm_get_nested_state_pages(struct kvm_vcpu *vcpu) { return true; }
static int pkvm_nested_write_pml_buffer(struct kvm_vcpu *vcpu, gpa_t gpa) { return 0; }

static struct kvm_x86_nested_ops pkvm_nested_ops = {
	.leave_nested = pkvm_leave_nested,
	.is_exception_vmexit = pkvm_nested_is_exception_vmexit,
	.check_events = pkvm_check_nested_events,
	.triple_fault = pkvm_nested_triple_fault,
	.get_nested_state_pages = pkvm_get_nested_state_pages,
	.write_log_dirty = pkvm_nested_write_pml_buffer,
};

struct kvm_x86_ops pkvm_host_x86_ops __initdata = {
	.name = KBUILD_MODNAME,

	.check_processor_compatibility = pkvm_check_processor_compat,

	.hardware_unsetup = vmx_hardware_unsetup,

	.enable_virtualization_cpu = pkvm_enable_virtualization_cpu,
	.disable_virtualization_cpu = pkvm_disable_virtualization_cpu,
	.emergency_disable_virtualization_cpu = pkvm_emergency_disable_virtualization_cpu,

	.has_emulated_msr = pkvm_has_emulated_msr,

	.vm_size = sizeof(struct kvm_vmx),
	.vm_init = pkvm_vm_init,
	.vm_destroy = pkvm_vm_destroy,

	.vcpu_precreate = vmx_vcpu_precreate,
	.vcpu_create = pkvm_vcpu_create,
	.vcpu_free = pkvm_vcpu_free,
	.vcpu_reset = pkvm_vcpu_reset,

	.prepare_switch_to_guest = pkvm_prepare_switch_to_guest,
	.vcpu_load = pkvm_vcpu_load,
	.vcpu_put = pkvm_vcpu_put,

	.update_exception_bitmap = pkvm_update_exception_bitmap,
	.get_feature_msr = pkvm_get_feature_msr,
	.get_msr = pkvm_get_msr,
	.set_msr = pkvm_set_msr,
	.get_segment_base = pkvm_get_segment_base,
	.get_segment = pkvm_get_segment,
	.set_segment = pkvm_set_segment,
	.get_cpl = pkvm_get_cpl,
	.get_cs_db_l_bits = pkvm_get_cs_db_l_bits,
	.is_valid_cr0 = pkvm_is_valid_cr0,
	.set_cr0 = pkvm_set_cr0,
	.post_set_cr3 = pkvm_post_set_cr3,
	.is_valid_cr4 = pkvm_is_valid_cr4,
	.set_cr4 = pkvm_set_cr4,
	.set_efer = pkvm_set_efer,
	.get_idt = pkvm_get_idt,
	.set_idt = pkvm_set_idt,
	.get_gdt = pkvm_get_gdt,
	.set_gdt = pkvm_set_gdt,
	.set_dr7 = pkvm_set_dr7,
	.sync_dirty_debug_regs = pkvm_sync_dirty_debug_regs,
	.cache_reg = pkvm_cache_reg,
	.get_rflags = pkvm_get_rflags,
	.set_rflags = pkvm_set_rflags,
	.get_if_flag = pkvm_get_if_flag,

	.flush_tlb_all = pkvm_flush_tlb_all,
	.flush_tlb_current = pkvm_flush_tlb_current,
	.flush_tlb_gva = pkvm_flush_tlb_gva,
	.flush_tlb_guest = pkvm_flush_tlb_guest,

	.vcpu_pre_run = pkvm_vcpu_pre_run,
	.vcpu_run = pkvm_vcpu_run,
	.handle_exit = pkvm_handle_exit,
	.skip_emulated_instruction = pkvm_skip_emulated_instruction,
	.update_emulated_instruction = pkvm_update_emulated_instruction,
	.set_interrupt_shadow = pkvm_set_interrupt_shadow,
	.get_interrupt_shadow = pkvm_get_interrupt_shadow,
	.patch_hypercall = vmx_patch_hypercall,
	.inject_irq = pkvm_inject_irq,
	.inject_nmi = pkvm_inject_nmi,
	.inject_exception = pkvm_inject_exception,
	.cancel_injection = pkvm_cancel_injection,
	.interrupt_allowed = pkvm_interrupt_allowed,
	.nmi_allowed = pkvm_nmi_allowed,
	.get_nmi_mask = pkvm_get_nmi_mask,
	.set_nmi_mask = pkvm_set_nmi_mask,
	.enable_nmi_window = pkvm_enable_nmi_window,
	.enable_irq_window = pkvm_enable_irq_window,
	.update_cr8_intercept = pkvm_update_cr8_intercept,

	.x2apic_icr_is_split = false,
	.set_virtual_apic_mode = pkvm_set_virtual_apic_mode,
	.set_apic_access_page_addr = pkvm_set_apic_access_page_addr,
	.refresh_apicv_exec_ctrl = pkvm_refresh_apicv_exec_ctrl,
	.load_eoi_exitmap = pkvm_load_eoi_exitmap,
	.apicv_pre_state_restore = vmx_apicv_pre_state_restore,
	.required_apicv_inhibits = VMX_REQUIRED_APICV_INHIBITS,
	.hwapic_irr_update = pkvm_hwapic_irr_update,
	.hwapic_isr_update = pkvm_hwapic_isr_update,
	.sync_pir_to_irr = pkvm_sync_pir_to_irr,
	.deliver_interrupt = vmx_deliver_interrupt,
	.dy_apicv_has_pending_interrupt = pi_has_pending_interrupt,

	.set_tss_addr = vmx_set_tss_addr,
	.set_identity_map_addr = vmx_set_identity_map_addr,
	.get_mt_mask = vmx_get_mt_mask,

	.get_exit_info = pkvm_get_exit_info,

	.vcpu_after_set_cpuid = pkvm_vcpu_after_set_cpuid,

	.has_wbinvd_exit = pkvm_has_vmx_wbinvd_exit,

	.get_l2_tsc_offset = pkvm_get_l2_tsc_offset,
	.get_l2_tsc_multiplier = pkvm_get_l2_tsc_multiplier,
	.write_tsc_offset = pkvm_write_tsc_offset,
	.write_tsc_multiplier = pkvm_write_tsc_multiplier,

	.load_mmu_pgd = pkvm_load_mmu_pgd,

	.check_intercept = pkvm_check_intercept,
	.handle_exit_irqoff = vmx_handle_exit_irqoff,

	.cpu_dirty_log_size = PML_ENTITY_NUM,
	.update_cpu_dirty_logging = vmx_update_cpu_dirty_logging,

	.nested_ops = &pkvm_nested_ops,

	.pi_update_irte = vmx_pi_update_irte,
	.pi_start_assignment = vmx_pi_start_assignment,

#ifdef CONFIG_X86_64
	.set_hv_timer = vmx_set_hv_timer,
	.cancel_hv_timer = vmx_cancel_hv_timer,
#endif

	.setup_mce = pkvm_setup_mce,

#ifdef CONFIG_KVM_SMM
	.smi_allowed = pkvm_smi_allowed,
	.enter_smm = pkvm_enter_smm,
	.leave_smm = pkvm_leave_smm,
	.enable_smi_window = pkvm_enable_smi_window,
#endif

	.check_emulate_instruction = pkvm_check_emulate_instruction,
	.apic_init_signal_blocked = pkvm_apic_init_signal_blocked,
	.migrate_timers = pkvm_migrate_timers,

	.msr_filter_changed = pkvm_msr_filter_changed,
	.complete_emulated_msr = pkvm_complete_emulated_msr,

	.vcpu_deliver_sipi_vector = kvm_vcpu_deliver_sipi_vector,

	.get_untagged_addr = vmx_get_untagged_addr,

	.update_cpuid_runtime = pkvm_update_cpuid_runtime,
};

static struct kvm_pmc *pkvm_intel_rdpmc_ecx_to_pmc(struct kvm_vcpu *vcpu,
						   unsigned int idx, u64 *mask)
{
	return NULL;
}
static struct kvm_pmc *pkvm_intel_msr_idx_to_pmc(struct kvm_vcpu *vcpu, u32 msr) { return NULL; }
static bool pkvm_intel_is_valid_msr(struct kvm_vcpu *vcpu, u32 msr) { return false; }
static int pkvm_intel_pmu_get_msr(struct kvm_vcpu *vcpu, struct msr_data *msr_info) { return 1; }
static int pkvm_intel_pmu_set_msr(struct kvm_vcpu *vcpu, struct msr_data *msr_info) { return 1; }
static void pkvm_intel_pmu_refresh(struct kvm_vcpu *vcpu) {}
static void pkvm_intel_pmu_init(struct kvm_vcpu *vcpu) {}
static void pkvm_intel_pmu_reset(struct kvm_vcpu *vcpu) {}
static void pkvm_intel_pmu_deliver_pmi(struct kvm_vcpu *vcpu) {}
static void pkvm_intel_pmu_cleanup(struct kvm_vcpu *vcpu) {}

static struct kvm_pmu_ops pkvm_intel_pmu_ops __initdata = {
	.rdpmc_ecx_to_pmc = pkvm_intel_rdpmc_ecx_to_pmc,
	.msr_idx_to_pmc = pkvm_intel_msr_idx_to_pmc,
	.is_valid_msr = pkvm_intel_is_valid_msr,
	.get_msr = pkvm_intel_pmu_get_msr,
	.set_msr = pkvm_intel_pmu_set_msr,
	.refresh = pkvm_intel_pmu_refresh,
	.init = pkvm_intel_pmu_init,
	.reset = pkvm_intel_pmu_reset,
	.deliver_pmi = pkvm_intel_pmu_deliver_pmi,
	.cleanup = pkvm_intel_pmu_cleanup,
	.EVENTSEL_EVENT = ARCH_PERFMON_EVENTSEL_EVENT,
	.MAX_NR_GP_COUNTERS = 0,
	.MIN_NR_GP_COUNTERS = 0,
};

struct kvm_x86_init_ops pkvm_host_init_ops __initdata = {
	.hardware_setup = vmx_hardware_setup,
	.handle_intel_pt_intr = NULL,

	.runtime_ops = &pkvm_host_x86_ops,
	.pmu_ops = &pkvm_intel_pmu_ops,
};




static void fake_pkvm_check_processor_compat(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(check_processor_compatibility);
}

static void fake_pkvm_enable_virtualization_cpu(struct kvm_vcpu *vcpu)
{
	unsigned long pv_param_pa;
	mutate_log(&pv_param_pa, sizeof(pv_param_pa));
	pkvm_hypercall(enable_virtualization_cpu, pv_param_pa);
}

static void fake_pkvm_disable_virtualization_cpu(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(disable_virtualization_cpu);
}

static void fake_pkvm_emergency_disable_virtualization_cpu(struct kvm_vcpu *vcpu)
{
	/* 原始实现为空，直接调用也是空 */
}

/* --- VM 属性查询 --- */

static void fake_pkvm_has_emulated_msr(struct kvm_vcpu *vcpu)
{
	u32 index;
	mutate_log(&index, sizeof(index));
	/* 返回值不使用，目的是覆盖 HV 的 msr 分发路径 */
	pkvm_has_emulated_msr(vcpu->kvm, index);
}

/* --- VM lifecycle --- */

static void fake_pkvm_vm_init(struct kvm_vcpu *vcpu)
{
	void *pkvm_vm, *vm_init_pool;
	size_t pkvm_vm_sz = PAGE_ALIGN(PKVM_SHADOW_VM_SIZE);

	pkvm_vm = alloc_pages_exact(pkvm_vm_sz, GFP_KERNEL_ACCOUNT);
	if (!pkvm_vm)
		return;
	vm_init_pool = (void *)__get_free_page(GFP_KERNEL_ACCOUNT);
	if (!vm_init_pool) {
		free_pages_exact(pkvm_vm, pkvm_vm_sz);
		return;
	}

	/* [A][D] 随机化 shadow_vm 和 pool 内容 */
	mutate_log(pkvm_vm, pkvm_vm_sz);
	mutate_log(vm_init_pool, PAGE_SIZE);

	/* kvm 指针传真实值，让 HV 读到有意义的内容 */
	pkvm_hypercall(vm_init, vcpu->kvm, __pa(pkvm_vm), __pa(vm_init_pool));

	free_pages_exact(pkvm_vm, pkvm_vm_sz);
	free_page((unsigned long)vm_init_pool);
}

static void fake_pkvm_vm_destroy(struct kvm_vcpu *vcpu)
{
	int vm_handle;
	/* [B] 随机 handle，测 HV 对无效 handle 的防御 */
	mutate_log(&vm_handle, sizeof(vm_handle));
	pkvm_hypercall(vm_destroy, vm_handle);
}

/* --- vCPU lifecycle --- */

static void fake_pkvm_vcpu_create(struct kvm_vcpu *vcpu)
{
	void *pkvm_vcpu, *fpu;
	size_t pkvm_vcpu_sz = PAGE_ALIGN(PKVM_SHADOW_VCPU_STATE_SIZE);
	size_t fpu_sz = pkvm_guest_initial_fpstate_size(vcpu->kvm);

	pkvm_vcpu = alloc_pages_exact(pkvm_vcpu_sz, GFP_KERNEL_ACCOUNT);
	if (!pkvm_vcpu)
		return;
	fpu = alloc_pages_exact(fpu_sz, GFP_KERNEL_ACCOUNT);
	if (!fpu) {
		free_pages_exact(pkvm_vcpu, pkvm_vcpu_sz);
		return;
	}

	/* [A] 随机化 shadow_vcpu 和 fpu 内容 */
	mutate_log(pkvm_vcpu, pkvm_vcpu_sz);
	mutate_log(fpu, fpu_sz);

	pkvm_hypercall(vcpu_create, vcpu, __pa(pkvm_vcpu), __pa(fpu));

	free_pages_exact(pkvm_vcpu, pkvm_vcpu_sz);
	free_pages_exact(fpu, fpu_sz);
}

static void fake_pkvm_vcpu_free(struct kvm_vcpu *vcpu)
{
	/* 直接用真实 vcpu 指针，测 double-free 防御 */
	pkvm_hypercall(vcpu_free, vcpu);
	/* double free: [B] */
	pkvm_hypercall(vcpu_free, vcpu);
}

// static void fake_pkvm_vcpu_reset(struct kvm_vcpu *vcpu)
// {
// 	bool init_event;
// 	/* [C] init_event 应为 bool，随机化测非 0/1 值 */
// 	mutate_log(&init_event, sizeof(init_event));
// 	pkvm_hypercall(vcpu_reset, vcpu, init_event);
// }

static void fake_pkvm_prepare_switch_to_guest(struct kvm_vcpu *vcpu)
{
	/* 原始实现为空 */
}

static void fake_pkvm_vcpu_load(struct kvm_vcpu *vcpu)
{
	int cpu;
	/* [C] cpu id 越界 */
	mutate_log(&cpu, sizeof(cpu));
	pkvm_hypercall(vcpu_load, vcpu, cpu);
}

static void fake_pkvm_vcpu_put(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(vcpu_put, vcpu);
}

/* --- 异常 / MSR bitmap --- */

// static void fake_pkvm_update_exception_bitmap(struct kvm_vcpu *vcpu)
// {
// 	pkvm_hypercall(update_exception_bitmap, vcpu);
// }

static void fake_pkvm_get_feature_msr(struct kvm_vcpu *vcpu)
{
	u32 msr;
	u64 data;
	mutate_log(&msr, sizeof(msr));
	/* 直接调真实函数，测 MSR 范围校验 */
	pkvm_get_feature_msr(msr, &data);
}

/* --- MSR 读写 --- */

// static void fake_pkvm_get_msr(struct kvm_vcpu *vcpu)
// {
// 	struct msr_data *msr = get_this_pv_param(msr);
// 	/* [D] 随机 MSR index 和数据 */
// 	mutate_log(msr, sizeof(*msr));
// 	pkvm_hypercall(get_msr, vcpu, msr);
// 	put_this_pv_param(msr);
// }

// static void fake_pkvm_set_msr(struct kvm_vcpu *vcpu)
// {
// 	struct msr_data *msr = get_this_pv_param(msr);
// 	/* [D] 随机 MSR index 和写入值 */
// 	mutate_log(msr, sizeof(*msr));
// 	pkvm_hypercall(set_msr, vcpu, msr);
// 	put_this_pv_param(msr);
// }

/* --- 段寄存器 --- */

// static void fake_pkvm_get_segment_base(struct kvm_vcpu *vcpu)
// {
// 	int seg;
// 	/* [C] 段索引越界：正常 0..VCPU_SREG_LDTR */
// 	mutate_log(&seg, sizeof(seg));
// 	pkvm_hypercall(get_segment_base, vcpu, seg);
// }

// static void fake_pkvm_get_segment(struct kvm_vcpu *vcpu)
// {
// 	struct kvm_segment *pkvm_var = get_this_pv_param(seg);
// 	int seg;
// 	mutate_log(&seg, sizeof(seg));
// 	/* [A] 随机化 pv_param 内容 */
// 	mutate_log(pkvm_var, sizeof(*pkvm_var));
// 	pkvm_hypercall(get_segment, vcpu, pkvm_var, seg);
// 	put_this_pv_param(pkvm_var);
// }

// static void fake_pkvm_set_segment(struct kvm_vcpu *vcpu)
// {
// 	struct kvm_segment *pkvm_var = get_this_pv_param(seg);
// 	int seg;
// 	mutate_log(&seg, sizeof(seg));
// 	/* [A][C] 随机化 segment 描述符内容 + 越界段索引 */
// 	mutate_log(pkvm_var, sizeof(*pkvm_var));
// 	pkvm_hypercall(set_segment, vcpu, pkvm_var, seg);
// 	put_this_pv_param(pkvm_var);
// }

static void fake_pkvm_get_cpl(struct kvm_vcpu *vcpu)
{
	/* 直接调真实函数路径 */
	pkvm_get_cpl(vcpu);
}

static void fake_pkvm_get_cs_db_l_bits(struct kvm_vcpu *vcpu)
{
	int db, l;
	pkvm_get_cs_db_l_bits(vcpu, &db, &l);
}

/* --- 控制寄存器 --- */

static void fake_pkvm_is_valid_cr0(struct kvm_vcpu *vcpu)
{
	unsigned long cr0;
	mutate_log(&cr0, sizeof(cr0));
	pkvm_is_valid_cr0(vcpu, cr0);
}

// static void fake_pkvm_set_cr0(struct kvm_vcpu *vcpu)
// {
// 	unsigned long cr0;
// 	/* [D] 非法位组合：保留位、PE/PG 互斥等 */
// 	mutate_log(&cr0, sizeof(cr0));
// 	pkvm_hypercall(set_cr0, vcpu, cr0);
// }

// static void fake_pkvm_post_set_cr3(struct kvm_vcpu *vcpu)
// {
// 	unsigned long cr3;
// 	/* [A] 任意物理地址作为 CR3 */
// 	mutate_log(&cr3, sizeof(cr3));
// 	pkvm_hypercall(post_set_cr3, vcpu, cr3);
// }

static void fake_pkvm_is_valid_cr4(struct kvm_vcpu *vcpu)
{
	unsigned long cr4;
	mutate_log(&cr4, sizeof(cr4));
	pkvm_is_valid_cr4(vcpu, cr4);
}

// static void fake_pkvm_set_cr4(struct kvm_vcpu *vcpu)
// {
// 	unsigned long cr4;
// 	/* [D] 非法位组合 */
// 	mutate_log(&cr4, sizeof(cr4));
// 	pkvm_hypercall(set_cr4, vcpu, cr4);
// }

// static void fake_pkvm_set_efer(struct kvm_vcpu *vcpu)
// {
// 	u64 efer;
// 	/* [D] 随机 EFER，测 LME/LMA/SCE 非法组合 */
// 	mutate_log(&efer, sizeof(efer));
// 	pkvm_hypercall(set_efer, vcpu, efer);
// }

// /* --- IDT / GDT --- */

// static void fake_pkvm_get_idt(struct kvm_vcpu *vcpu)
// {
// 	struct desc_ptr *desc = get_this_pv_param(desc);
// 	/* [A] 随机化 desc 内容后让 HV 读 */
// 	mutate_log(desc, sizeof(*desc));
// 	pkvm_hypercall(get_idt, vcpu, desc);
// 	put_this_pv_param(desc);
// }

// static void fake_pkvm_set_idt(struct kvm_vcpu *vcpu)
// {
// 	struct desc_ptr *desc = get_this_pv_param(desc);
// 	/* [A][D] 随机 IDT base/limit */
// 	mutate_log(desc, sizeof(*desc));
// 	pkvm_hypercall(set_idt, vcpu, desc);
// 	put_this_pv_param(desc);
// }

// static void fake_pkvm_get_gdt(struct kvm_vcpu *vcpu)
// {
// 	struct desc_ptr *desc = get_this_pv_param(desc);
// 	mutate_log(desc, sizeof(*desc));
// 	pkvm_hypercall(get_gdt, vcpu, desc);
// 	put_this_pv_param(desc);
// }

// static void fake_pkvm_set_gdt(struct kvm_vcpu *vcpu)
// {
// 	struct desc_ptr *desc = get_this_pv_param(desc);
// 	/* [A][D] 随机 GDT base/limit */
// 	mutate_log(desc, sizeof(*desc));
// 	pkvm_hypercall(set_gdt, vcpu, desc);
// 	put_this_pv_param(desc);
// }

// /* --- Debug 寄存器 --- */

// static void fake_pkvm_set_dr7(struct kvm_vcpu *vcpu)
// {
// 	unsigned long val;
// 	/* [D] DR7 保留位 */
// 	mutate_log(&val, sizeof(val));
// 	pkvm_hypercall(set_dr7, vcpu, val);
// }

static void fake_pkvm_sync_dirty_debug_regs(struct kvm_vcpu *vcpu)
{
	/* 原始实现为空 */
}

// static void fake_pkvm_cache_reg(struct kvm_vcpu *vcpu)
// {
// 	/*
// 	 * cache_reg 只接受固定几个枚举值，其他值触发 KVM_BUG_ON。
// 	 * 50% 传合法值，50% 传越界值测 HV 是否先校验。
// 	 */
// 	static const enum kvm_reg valid[] = {
// 		VCPU_REGS_RSP, VCPU_REGS_RIP,
// 		VCPU_EXREG_PDPTR, VCPU_EXREG_CR0,
// 		VCPU_EXREG_CR3, VCPU_EXREG_CR4,
// 	};
// 	u8 r;
// 	mutate_log(&r, sizeof(r));
// 	if (r & 1)
// 		pkvm_hypercall(cache_reg, vcpu,
// 			      valid[r % ARRAY_SIZE(valid)]);
// 	else
// 		pkvm_hypercall(cache_reg, vcpu, (enum kvm_reg)(r % 64));
// }

/* --- RFLAGS --- */

// static void fake_pkvm_get_rflags(struct kvm_vcpu *vcpu)
// {
// 	pkvm_hypercall(get_rflags, vcpu);
// }

// static void fake_pkvm_set_rflags(struct kvm_vcpu *vcpu)
// {
// 	unsigned long rflags;
// 	/* [D] 非法 RFLAGS 位组合 */
// 	mutate_log(&rflags, sizeof(rflags));
// 	pkvm_hypercall(set_rflags, vcpu, rflags);
// }

static void fake_pkvm_get_if_flag(struct kvm_vcpu *vcpu)
{
	pkvm_get_if_flag(vcpu);
}

/* --- TLB flush --- */

// static void fake_pkvm_flush_tlb_all(struct kvm_vcpu *vcpu)
// {
// 	pkvm_hypercall(flush_tlb_all, vcpu);
// }

// static void fake_pkvm_flush_tlb_current(struct kvm_vcpu *vcpu)
// {
// 	pkvm_hypercall(flush_tlb_current, vcpu);
// }

// static void fake_pkvm_flush_tlb_gva(struct kvm_vcpu *vcpu)
// {
// 	gva_t addr;
// 	/* [D] 任意 GVA，包括内核/用户边界 */
// 	mutate_log(&addr, sizeof(addr));
// 	pkvm_hypercall(flush_tlb_gva, vcpu, addr);
// }

// static void fake_pkvm_flush_tlb_guest(struct kvm_vcpu *vcpu)
// {
// 	pkvm_hypercall(flush_tlb_guest, vcpu);
// }

/* --- vCPU run 相关 --- */

// static void fake_pkvm_vcpu_pre_run(struct kvm_vcpu *vcpu)
// {
// 	/*
// 	 * vm_finalize 只应调用一次，这里跳过；
// 	 * 直接调会导致 HV 拒绝并返回错误。
// 	 */
// 	int vm_handle;
// 	mutate_log(&vm_handle, sizeof(vm_handle));
// 	pkvm_hypercall(vm_finalize, vm_handle);
// }

// static void fake_pkvm_vcpu_run(struct kvm_vcpu *vcpu)
// {
// 	bool force_immediate_exit;
// 	mutate_log(&force_immediate_exit, sizeof(force_immediate_exit));
// 	pkvm_hypercall(vcpu_run, vcpu, force_immediate_exit);
// }

// static void fake_pkvm_handle_exit(struct kvm_vcpu *vcpu)
// {
// 	/* handle_exit 不直接下发 hypercall，这里走真实路径 */
// 	pkvm_handle_exit(vcpu, EXIT_FASTPATH_NONE);
// }

static void fake_pkvm_skip_emulated_instruction(struct kvm_vcpu *vcpu)
{
	pkvm_skip_emulated_instruction(vcpu);
}

static void fake_pkvm_update_emulated_instruction(struct kvm_vcpu *vcpu)
{
	/* 原始实现为空 */
}

/* --- 中断阴影 --- */

// static void fake_pkvm_set_interrupt_shadow(struct kvm_vcpu *vcpu)
// {
// 	int mask;
// 	/* [D] 非法 shadow mask 位 */
// 	mutate_log(&mask, sizeof(mask));
// 	pkvm_hypercall(set_interrupt_shadow, vcpu, mask);
// }

// static void fake_pkvm_get_interrupt_shadow(struct kvm_vcpu *vcpu)
// {
// 	pkvm_hypercall(get_interrupt_shadow, vcpu);
// }

/* --- 中断注入 --- */

static void fake_pkvm_inject_irq(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(inject_irq, vcpu);
}

static void fake_pkvm_inject_nmi(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(inject_nmi, vcpu);
}

// static void fake_pkvm_inject_exception(struct kvm_vcpu *vcpu)
// {
// 	pkvm_hypercall(inject_exception, vcpu);
// }

static void fake_pkvm_cancel_injection(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(cancel_injection, vcpu);
}

static void fake_pkvm_interrupt_allowed(struct kvm_vcpu *vcpu)
{
	bool for_injection;
	mutate_log(&for_injection, sizeof(for_injection));
	pkvm_hypercall(interrupt_allowed, vcpu, for_injection);
}

static void fake_pkvm_nmi_allowed(struct kvm_vcpu *vcpu)
{
	bool for_injection;
	mutate_log(&for_injection, sizeof(for_injection));
	pkvm_hypercall(nmi_allowed, vcpu, for_injection);
}

static void fake_pkvm_get_nmi_mask(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(get_nmi_mask, vcpu);
}

// static void fake_pkvm_set_nmi_mask(struct kvm_vcpu *vcpu)
// {
// 	bool masked;
// 	mutate_log(&masked, sizeof(masked));
// 	pkvm_hypercall(set_nmi_mask, vcpu, masked);
// }

static void fake_pkvm_enable_nmi_window(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(enable_nmi_window, vcpu);
}

static void fake_pkvm_enable_irq_window(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(enable_irq_window, vcpu);
}

/* --- CR8 / TPR --- */

static void fake_pkvm_update_cr8_intercept(struct kvm_vcpu *vcpu)
{
	int tpr, irr;
	/* [C] tpr/irr 正常 0-15，随机化测越界 */
	mutate_log(&tpr, sizeof(tpr));
	mutate_log(&irr, sizeof(irr));
	pkvm_hypercall(update_cr8_intercept, vcpu, tpr, irr);
}

/* --- APIC --- */

static void fake_pkvm_set_virtual_apic_mode(struct kvm_vcpu *vcpu)
{
	u64 apic_base;
	/* [D] 非法 APIC base 地址/模式位组合 */
	mutate_log(&apic_base, sizeof(apic_base));
	pkvm_hypercall(set_virtual_apic_mode, vcpu, apic_base);
}

static void fake_pkvm_set_apic_access_page_addr(struct kvm_vcpu *vcpu)
{
	/* 原始实现为空（HV 不支持 virtual APIC access） */
}

static void fake_pkvm_refresh_apicv_exec_ctrl(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(refresh_apicv_exec_ctrl, vcpu);
}

static void fake_pkvm_load_eoi_exitmap(struct kvm_vcpu *vcpu)
{
	u64 *exitmap = get_this_pv_param(eoi_exit_bitmap[0]);
	/* [D] 随机化 EOI exitmap bitmap */
	mutate_log(exitmap, sizeof(u64) * 4);
	pkvm_hypercall(load_eoi_exitmap, vcpu, exitmap);
	put_this_pv_param(exitmap);
}

static void fake_pkvm_hwapic_irr_update(struct kvm_vcpu *vcpu)
{
	int max_irr;
	/* [C] vector 正常 0-255，随机化测越界 */
	mutate_log(&max_irr, sizeof(max_irr));
	pkvm_hypercall(hwapic_irr_update, vcpu, max_irr);
}

static void fake_pkvm_hwapic_isr_update(struct kvm_vcpu *vcpu)
{
	int max_isr;
	mutate_log(&max_isr, sizeof(max_isr));
	pkvm_hypercall(hwapic_isr_update, vcpu, max_isr);
}

static void fake_pkvm_sync_pir_to_irr(struct kvm_vcpu *vcpu)
{
	/* 走真实路径，内部会调 hwapic_irr_update hypercall */
	pkvm_sync_pir_to_irr(vcpu);
}

static void fake_pkvm_get_exit_info(struct kvm_vcpu *vcpu)
{
	u32 reason, intr_info, error_code;
	u64 info1, info2;
	pkvm_get_exit_info(vcpu, &reason, &info1, &info2,
			   &intr_info, &error_code);
}

/* --- CPUID / FPU --- */

// static void fake_pkvm_vcpu_after_set_cpuid(struct kvm_vcpu *vcpu)
// {
// 	void *entries;
// 	int nent;
// 	size_t size;

// 	/* [C][D] 随机 nent（包括 0 和极大值） */
// 	mutate_log(&nent, sizeof(nent));
// 	nent = nent % (KVM_MAX_CPUID_ENTRIES * 4);

// 	size = sizeof(struct kvm_cpuid_entry2) * max(nent, 1);
// 	entries = alloc_pages_exact(size, GFP_KERNEL_ACCOUNT);
// 	if (!entries)
// 		return;

// 	/* [A] 随机化 CPUID 表内容 */
// 	mutate_log(entries, size);

// 	pkvm_hypercall(vcpu_after_set_cpuid, vcpu, __pa(entries), nent);
// 	free_pages_exact(entries, size);
// }

static void fake_pkvm_has_vmx_wbinvd_exit(struct kvm_vcpu *vcpu)
{
	pkvm_has_vmx_wbinvd_exit();
}

/* --- TSC --- */

static void fake_pkvm_get_l2_tsc_offset(struct kvm_vcpu *vcpu)
{
	pkvm_get_l2_tsc_offset(vcpu);
}

static void fake_pkvm_get_l2_tsc_multiplier(struct kvm_vcpu *vcpu)
{
	pkvm_get_l2_tsc_multiplier(vcpu);
}

static void fake_pkvm_write_tsc_offset(struct kvm_vcpu *vcpu)
{
	u64 offset;
	/* [D] 极端 TSC offset，包括负数和溢出值 */
	mutate_log(&offset, sizeof(offset));
	pkvm_hypercall(write_tsc_offset, vcpu, offset);
}

static void fake_pkvm_write_tsc_multiplier(struct kvm_vcpu *vcpu)
{
	u64 multiplier;
	/* [D] 0 / 极大值 / 负数 */
	mutate_log(&multiplier, sizeof(multiplier));
	pkvm_hypercall(write_tsc_multiplier, vcpu, multiplier);
}

/* --- MMU --- */

static void fake_pkvm_load_mmu_pgd(struct kvm_vcpu *vcpu)
{
	hpa_t root_hpa;
	int root_level;
	/* [A] 任意物理地址作为 EPT root */
	mutate_log(&root_hpa, sizeof(root_hpa));
	/* [C] root_level 正常 1-4，随机化测越界 */
	mutate_log(&root_level, sizeof(root_level));
	pkvm_hypercall(load_mmu_pgd, vcpu, root_hpa, root_level);
}

/* --- 其他 --- */

static void fake_pkvm_check_intercept(struct kvm_vcpu *vcpu)
{
	/* 原始实现直接返回 X86EMUL_UNHANDLEABLE，无 hypercall */
}

static void fake_pkvm_setup_mce(struct kvm_vcpu *vcpu)
{
	u64 mcg_cap;
	/* [D] 非法 MCG_CAP 位，如超过硬件最大 bank 数 */
	mutate_log(&mcg_cap, sizeof(mcg_cap));
	pkvm_hypercall(setup_mce, vcpu, mcg_cap);
}

static void fake_pkvm_check_emulate_instruction(struct kvm_vcpu *vcpu)
{
	/* 走真实路径，无 hypercall */
	pkvm_check_emulate_instruction(vcpu, 0, NULL, 0);
}

static void fake_pkvm_apic_init_signal_blocked(struct kvm_vcpu *vcpu)
{
	/* 原始实现直接返回 false，无 hypercall */
}

static void fake_pkvm_migrate_timers(struct kvm_vcpu *vcpu)
{
	/* 原始实现为空 */
}

static void fake_pkvm_msr_filter_changed(struct kvm_vcpu *vcpu)
{
	/* 原始实现为空 */
}

static void fake_pkvm_complete_emulated_msr(struct kvm_vcpu *vcpu)
{
	int err;
	/* [D] err 随机，测 HV 对非标准 errno 的处理 */
	mutate_log(&err, sizeof(err));
	pkvm_hypercall(complete_emulated_msr, vcpu, err);
}

static void fake_pkvm_update_cpuid_runtime(struct kvm_vcpu *vcpu)
{
	pkvm_hypercall(update_cpuid_runtime, vcpu);
}

#ifdef CONFIG_KVM_SMM
static void fake_pkvm_smi_allowed(struct kvm_vcpu *vcpu)
{
	bool for_injection;
	mutate_log(&for_injection, sizeof(for_injection));
	/* 原始返回 false，但调用路径可以 fuzz */
	pkvm_smi_allowed(vcpu, for_injection);
}

static void fake_pkvm_enter_smm(struct kvm_vcpu *vcpu)
{
	union kvm_smram smram;
	/* [A] 随机化 smram 内容 */
	mutate_log(&smram, sizeof(smram));
	pkvm_enter_smm(vcpu, &smram);
}

static void fake_pkvm_leave_smm(struct kvm_vcpu *vcpu)
{
	union kvm_smram smram;
	mutate_log(&smram, sizeof(smram));
	pkvm_leave_smm(vcpu, &smram);
}

static void fake_pkvm_enable_smi_window(struct kvm_vcpu *vcpu)
{
	/* 原始实现为空 */
}
#endif

/* ==================== random_call 函数 ==================== */

void random_call(struct kvm_vcpu *vcpu, unsigned int func_id)
{
	if (pkvm_fuzz_current_exec &&
	    (pkvm_fuzz_current_exec->flags & PKVM_FUZZ_FLAG_RANDOM_FUNC)) {
		u64 next = pkvm_fuzz_next_u64(&pkvm_fuzz_current_exec->prng_state);

		func_id = (u32)next;
	}

	if (!vcpu)
		return;
	func_id %= 87 + 14;
	pr_info("pkvm random call func_id %u case_id=%llu\n", func_id,
		pkvm_fuzz_current_exec ? pkvm_fuzz_current_exec->case_id : 0);
	switch (func_id) {
	case 0: fake_pkvm_check_processor_compat(vcpu); break;
	case 1: fake_pkvm_enable_virtualization_cpu(vcpu); break;
	case 2: fake_pkvm_disable_virtualization_cpu(vcpu); break;
	case 3: fake_pkvm_emergency_disable_virtualization_cpu(vcpu); break;
	case 4: fake_pkvm_has_emulated_msr(vcpu); break;
	case 5: fake_pkvm_vm_init(vcpu); break;
	case 6: fake_pkvm_vm_destroy(vcpu); break;
	case 7: fake_pkvm_vcpu_create(vcpu); break;
	case 8: fake_pkvm_vcpu_free(vcpu); break;
	// case 9: fake_pkvm_vcpu_reset(vcpu); break;
	case 10: fake_pkvm_prepare_switch_to_guest(vcpu); break;
	case 11: fake_pkvm_vcpu_load(vcpu); break;
	case 12: fake_pkvm_vcpu_put(vcpu); break;
	// case 13: fake_pkvm_update_exception_bitmap(vcpu); break;
	case 14: fake_pkvm_get_feature_msr(vcpu); break;
	// case 15: fake_pkvm_get_msr(vcpu); break;
	// case 16: fake_pkvm_set_msr(vcpu); break;
	// case 17: fake_pkvm_get_segment_base(vcpu); break;
	// case 18: fake_pkvm_get_segment(vcpu); break;
	// case 19: fake_pkvm_set_segment(vcpu); break;
	case 20: fake_pkvm_get_cpl(vcpu); break;
	case 21: fake_pkvm_get_cs_db_l_bits(vcpu); break;
	case 22: fake_pkvm_is_valid_cr0(vcpu); break;
	// case 23: fake_pkvm_set_cr0(vcpu); break;
	// case 24: fake_pkvm_post_set_cr3(vcpu); break;
	case 25: fake_pkvm_is_valid_cr4(vcpu); break;
	// case 26: fake_pkvm_set_cr4(vcpu); break;
	// case 27: fake_pkvm_set_efer(vcpu); break;
	// case 28: fake_pkvm_get_idt(vcpu); break;
	// case 29: fake_pkvm_set_idt(vcpu); break;
	// case 30: fake_pkvm_get_gdt(vcpu); break;
	// case 31: fake_pkvm_set_gdt(vcpu); break;
	// case 32: fake_pkvm_set_dr7(vcpu); break;
	case 33: fake_pkvm_sync_dirty_debug_regs(vcpu); break;
	// case 34: fake_pkvm_cache_reg(vcpu); break;
	// case 35: fake_pkvm_get_rflags(vcpu); break;
	// case 36: fake_pkvm_set_rflags(vcpu); break;
	case 37: fake_pkvm_get_if_flag(vcpu); break;
	// case 38: fake_pkvm_flush_tlb_all(vcpu); break;
	// case 39: fake_pkvm_flush_tlb_current(vcpu); break;
	// case 40: fake_pkvm_flush_tlb_gva(vcpu); break;
	// case 41: fake_pkvm_flush_tlb_guest(vcpu); break;
	// case 42: fake_pkvm_vcpu_pre_run(vcpu); break;
	// case 43: fake_pkvm_vcpu_run(vcpu); break;
	// case 44: fake_pkvm_handle_exit(vcpu); break;
	case 45: fake_pkvm_skip_emulated_instruction(vcpu); break;
	case 46: fake_pkvm_update_emulated_instruction(vcpu); break;
	// case 47: fake_pkvm_set_interrupt_shadow(vcpu); break;
	// case 48: fake_pkvm_get_interrupt_shadow(vcpu); break;
	case 49: fake_pkvm_inject_irq(vcpu); break;
	case 50: fake_pkvm_inject_nmi(vcpu); break;
	// case 51: fake_pkvm_inject_exception(vcpu); break;
	case 52: fake_pkvm_cancel_injection(vcpu); break;
	case 53: fake_pkvm_interrupt_allowed(vcpu); break;
	case 54: fake_pkvm_nmi_allowed(vcpu); break;
	case 55: fake_pkvm_get_nmi_mask(vcpu); break;
	// case 56: fake_pkvm_set_nmi_mask(vcpu); break;
	case 57: fake_pkvm_enable_nmi_window(vcpu); break;
	case 58: fake_pkvm_enable_irq_window(vcpu); break;
	case 59: fake_pkvm_update_cr8_intercept(vcpu); break;
	case 60: fake_pkvm_set_virtual_apic_mode(vcpu); break;
	case 61: fake_pkvm_set_apic_access_page_addr(vcpu); break;
	case 62: fake_pkvm_refresh_apicv_exec_ctrl(vcpu); break;
	case 63: fake_pkvm_load_eoi_exitmap(vcpu); break;
	case 64: fake_pkvm_hwapic_irr_update(vcpu); break;
	case 65: fake_pkvm_hwapic_isr_update(vcpu); break;
	case 66: fake_pkvm_sync_pir_to_irr(vcpu); break;
	case 67: fake_pkvm_get_exit_info(vcpu); break;
	// case 68: fake_pkvm_vcpu_after_set_cpuid(vcpu); break;
	case 69: fake_pkvm_has_vmx_wbinvd_exit(vcpu); break;
	case 70: fake_pkvm_get_l2_tsc_offset(vcpu); break;
	case 71: fake_pkvm_get_l2_tsc_multiplier(vcpu); break;
	case 72: fake_pkvm_write_tsc_offset(vcpu); break;
	case 73: fake_pkvm_write_tsc_multiplier(vcpu); break;
	case 74: fake_pkvm_load_mmu_pgd(vcpu); break;
	case 75: fake_pkvm_check_intercept(vcpu); break;
	case 76: fake_pkvm_setup_mce(vcpu); break;
	case 77: fake_pkvm_check_emulate_instruction(vcpu); break;
	case 78: fake_pkvm_apic_init_signal_blocked(vcpu); break;
	case 79: fake_pkvm_migrate_timers(vcpu); break;
	case 80: fake_pkvm_msr_filter_changed(vcpu); break;
	case 81: fake_pkvm_complete_emulated_msr(vcpu); break;
	case 82: fake_pkvm_update_cpuid_runtime(vcpu); break;

#ifdef CONFIG_KVM_SMM
	case 83: fake_pkvm_smi_allowed(vcpu); break;
	case 84: fake_pkvm_enter_smm(vcpu); break;
	case 85: fake_pkvm_leave_smm(vcpu); break;
	case 86: fake_pkvm_enable_smi_window(vcpu); break;
#endif

	default: break;
	}
}
