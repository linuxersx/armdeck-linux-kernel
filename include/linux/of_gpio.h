/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_OF_GPIO_COMPAT_H
#define _LINUX_OF_GPIO_COMPAT_H
#include <linux/of.h>
#include <linux/errno.h>
/* Compatibility shim for the vendor MT6785 tree.  The legacy integer GPIO
 * API was removed from recent kernels; until the caller is converted use a
 * non-fatal negative value. */
static inline int of_get_named_gpio(const struct device_node *np,
				    const char *propname, int index)
{
	(void)np; (void)propname; (void)index;
	return -ENOSYS;
}
#endif
