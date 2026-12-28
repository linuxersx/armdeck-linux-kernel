// SPDX-License-Identifier: GPL-2.0
/* Minimal BTIF-only diagnostic.  Does not start WMT or WLAN. */

#include <linux/module.h>
#include <linux/kernel.h>

extern int mtk_wcn_btif_open(char *owner, unsigned long *id);
extern int mtk_wcn_btif_close(unsigned long id);
extern int mtk_wcn_btif_write(unsigned long id,
			      const unsigned char *buf, unsigned int len);

static unsigned long btif_id;
static int btif_ret;

static int __init btif_test_init(void)
{
	unsigned char probe[2] = { 0x01, 0x02 };

	pr_info("[BTIF-TEST] opening BTIF\n");
	btif_ret = mtk_wcn_btif_open("BTIF_TEST", &btif_id);
	pr_info("[BTIF-TEST] open ret=%d id=%lu\n", btif_ret, btif_id);
	if (!btif_ret) {
		btif_ret = mtk_wcn_btif_write(btif_id, probe, sizeof(probe));
		pr_info("[BTIF-TEST] write ret=%d\n", btif_ret);
	}
	return 0;
}

static void __exit btif_test_exit(void)
{
	if (!btif_ret && btif_id)
		mtk_wcn_btif_close(btif_id);
}

module_init(btif_test_init);
module_exit(btif_test_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MT6785 BTIF-only diagnostic");
