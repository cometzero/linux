// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include "ufshcd-pltfrm.h"
#include "ufs-qemu.h"

static int ufs_qemu_init(struct ufs_hba *hba)
{
	hba->caps |= UFSHCD_CAP_WB_EN | UFSHCD_CAP_TEMP_NOTIF;
	return 0;
}

static int ufs_qemu_link_startup(struct ufs_hba *hba,
				 enum ufs_notify_change_status status)
{
	u32 mode;
	int ret;

	if (status != POST_CHANGE)
		return 0;

	/* Both PWM and HS link startup use one lane at Gear 1. */
	ret = ufshcd_dme_get(hba, UIC_ARG_MIB(PA_PWRMODE), &mode);
	if (ret)
		return ret;
	if (mode == (SLOWAUTO_MODE << PWRMODE_RX_OFFSET | SLOWAUTO_MODE))
		return 0;
	if (mode != (FAST_MODE << PWRMODE_RX_OFFSET | FAST_MODE))
		return -EINVAL;

	hba->pwr_info.pwr_rx = FAST_MODE;
	hba->pwr_info.pwr_tx = FAST_MODE;
	return ufshcd_dme_get(hba, UIC_ARG_MIB(PA_HSSERIES),
			      &hba->pwr_info.hs_rate);
}

static int ufs_qemu_pwr_change(struct ufs_hba *hba,
			       enum ufs_notify_change_status status,
			       struct ufs_pa_layer_attr *pwr)
{
	if (status == PRE_CHANGE && ufshcd_is_hs_mode(pwr) &&
	    pwr->gear_tx == UFS_HS_G5)
		return ufshcd_dme_configure_adapt(hba, pwr->gear_tx,
						 PA_INITIAL_ADAPT);

	return 0;
}

static const struct ufs_hba_variant_ops ufs_qemu_vops = {
	.name = "qemu",
	.init = ufs_qemu_init,
	.link_startup_notify = ufs_qemu_link_startup,
	.pwr_change_notify = ufs_qemu_pwr_change,
	.mcq_config_resource = ufs_qemu_mcq_config_resource,
	.op_runtime_config = ufs_qemu_op_runtime_config,
};

static int ufs_qemu_probe(struct platform_device *pdev)
{
	return ufshcd_pltfrm_init(pdev, &ufs_qemu_vops);
}

static const struct of_device_id ufs_qemu_of_match[] = {
	{ .compatible = "qemu,ufs-hci" },
	{ }
};
MODULE_DEVICE_TABLE(of, ufs_qemu_of_match);

static const struct dev_pm_ops ufs_qemu_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(ufshcd_system_suspend, ufshcd_system_resume)
	SET_RUNTIME_PM_OPS(ufshcd_runtime_suspend, ufshcd_runtime_resume, NULL)
	.prepare = ufshcd_suspend_prepare,
	.complete = ufshcd_resume_complete,
};

static struct platform_driver ufs_qemu_driver = {
	.probe = ufs_qemu_probe,
	.remove = ufshcd_pltfrm_remove,
	.driver = {
		.name = "ufs-qemu",
		.of_match_table = ufs_qemu_of_match,
		.pm = pm_ptr(&ufs_qemu_pm_ops),
	},
};
module_platform_driver(ufs_qemu_driver);

MODULE_DESCRIPTION("QEMU UFS platform host controller driver");
MODULE_LICENSE("GPL");
