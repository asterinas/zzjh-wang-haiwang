/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _PKVM_X86_HYP_COVERAGE_H_
#define _PKVM_X86_HYP_COVERAGE_H_

#include <pkvm_coverage.h>

void pkvm_cov_hit_func(u32 func_id);
void pkvm_cov_hit_point(u32 func_id, u32 point_id);
void pkvm_handle_set_coverage(bool en);
void pkvm_handle_reset_coverage(void);
unsigned long pkvm_handle_dump_coverage(unsigned long pa, unsigned long size);

#endif
