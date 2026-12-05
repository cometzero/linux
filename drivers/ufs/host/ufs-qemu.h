/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _UFS_QEMU_H_
#define _UFS_QEMU_H_

#include <ufs/ufshcd.h>

/* PCI and platform QEMU controllers expose one contiguous HCI window. */
static inline int ufs_qemu_mcq_config_resource(struct ufs_hba *hba)
{
	hba->mcq_base = hba->mmio_base + ufshcd_mcq_queue_cfg_addr(hba);
	return 0;
}

static inline int ufs_qemu_op_runtime_config(struct ufs_hba *hba)
{
	static const u32 regs[OPR_MAX] = {
		[OPR_SQD] = REG_SQDAO,
		[OPR_SQIS] = REG_SQISAO,
		[OPR_CQD] = REG_CQDAO,
		[OPR_CQIS] = REG_CQISAO,
	};
	int i;

	for (i = 0; i < OPR_MAX; i++) {
		struct ufshcd_mcq_opr_info_t *opr = &hba->mcq_opr[i];

		opr->offset = ufsmcq_readl(hba, regs[i]);
		opr->stride = 0x30;
		opr->base = hba->mmio_base + opr->offset;
	}
	return 0;
}

#endif
