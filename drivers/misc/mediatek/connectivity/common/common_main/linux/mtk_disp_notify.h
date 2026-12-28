/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MTK_DISP_NOTIFY_COMPAT_H
#define _MTK_DISP_NOTIFY_COMPAT_H
#include <linux/notifier.h>
#define MTK_DISP_EVENT_BLANK 0x01
#define MTK_DISP_BLANK_UNBLANK 1
#define MTK_DISP_BLANK_POWERDOWN 0
static inline int mtk_disp_notifier_register(const char *name,
					     struct notifier_block *nb)
{
	(void)name; (void)nb;
	return 0;
}
static inline void mtk_disp_notifier_unregister(struct notifier_block *nb)
{
	(void)nb;
}
#endif
