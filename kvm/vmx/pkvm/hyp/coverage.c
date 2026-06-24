/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/bitops.h>
#include <linux/string.h>
#include <asm/kvm_pkvm.h>
#include <asm/pkvm_spinlock.h>
#include <pkvm.h>
#include "coverage.h"
#include "debug.h"

/*
 * memset/memcpy can be re-defined by include/linux/fortify-string.h, which
 * may introduce additional linux kernel symbols. Undefine them to force
 * use the implementation in pkvm/hyp/lib/
 */
#undef memset
#undef memcpy

struct pkvm_cov_bitmap {
	pkvm_spinlock_t lock;
	unsigned long bits[BITS_TO_LONGS(PKVM_COV_BITMAP_BITS)];
};

struct pkvm_cov_ctrl {
	bool on;
	unsigned int generation;
};

static struct pkvm_cov_bitmap pkvm_cov_map;
static DEFINE_PER_CPU(struct pkvm_cov_ctrl, pkvm_cov_ctrl);

static inline void __pkvm_cov_set_bit(u32 bit)
{
	__set_bit(bit, pkvm_cov_map.bits);
}

static inline bool pkvm_cov_enabled(void)
{
	return this_cpu_read(pkvm_cov_ctrl.on);
}

void pkvm_cov_hit_func(u32 func_id)
{
	if (!pkvm_cov_enabled())
		return;

	pkvm_spin_lock(&pkvm_cov_map.lock);
	__pkvm_cov_set_bit(func_id % PKVM_COV_FUNC_BITS);
	pkvm_spin_unlock(&pkvm_cov_map.lock);
}

void pkvm_cov_hit_point(u32 func_id, u32 point_id)
{
	if (!pkvm_cov_enabled())
		return;

	pkvm_spin_lock(&pkvm_cov_map.lock);
	__pkvm_cov_set_bit(pkvm_cov_hash(func_id, point_id));
	pkvm_spin_unlock(&pkvm_cov_map.lock);
}

void pkvm_handle_set_coverage(bool en)
{
	struct pkvm_cov_ctrl *ctrl = this_cpu_ptr(&pkvm_cov_ctrl);
	int cpu = raw_smp_processor_id();

	if (en && !ctrl->on) {
		ctrl->generation++;
		ctrl->on = true;
		pkvm_dbg("%s: CPU%d enable coverage\n", __func__, cpu);
		return;
	}

	if (!en && ctrl->on) {
		ctrl->on = false;
		pkvm_dbg("%s: CPU%d disable coverage\n", __func__, cpu);
	}
}

void pkvm_handle_reset_coverage(void)
{
	pkvm_spin_lock(&pkvm_cov_map.lock);
	memset(pkvm_cov_map.bits, 0, sizeof(pkvm_cov_map.bits));
	pkvm_spin_unlock(&pkvm_cov_map.lock);
}

unsigned long pkvm_handle_dump_coverage(unsigned long pa, unsigned long size)
{
	void *dst;
	unsigned long dump_size = min_t(unsigned long, size, PKVM_COV_BITMAP_BYTES);

	if (!VALID_PAGE(pa))
		return 0;

	dst = __pkvm_va(pa);
	pkvm_spin_lock(&pkvm_cov_map.lock);
	memcpy(dst, pkvm_cov_map.bits, dump_size);
	pkvm_spin_unlock(&pkvm_cov_map.lock);

	return dump_size;
}
