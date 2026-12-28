// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal CONNSYS power-on diagnostic module.
 *
 * This intentionally does not create/use /dev/wmtWifi.  It only performs the
 * platform power-on path so the MCU signature and power sequencing can be
 * checked without entering the WMT/BTIF state machine.
 */

#include <linux/module.h>
#include <linux/kernel.h>

extern int mtk_wcn_consys_hw_pwr_on(unsigned int co_clock_type);
extern int mtk_wcn_consys_hw_pwr_off(unsigned int co_clock_type);

static int __init wmt_pwr_test_init(void)
{
	int ret;

	pr_info("[WMT-PWR-TEST] powering CONNSYS on without WMT/BTIF\n");
	ret = mtk_wcn_consys_hw_pwr_on(0);
	pr_info("[WMT-PWR-TEST] power-on result=%d\n", ret);
	return ret;
}

static void __exit wmt_pwr_test_exit(void)
{
	pr_info("[WMT-PWR-TEST] powering CONNSYS off\n");
	mtk_wcn_consys_hw_pwr_off(0);
}

module_init(wmt_pwr_test_init);
module_exit(wmt_pwr_test_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MT6785 CONNSYS power-only diagnostic");
