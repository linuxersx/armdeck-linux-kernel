/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MTK_CLKBUF_BRIDGE_COMPAT_H
#define _MTK_CLKBUF_BRIDGE_COMPAT_H
#include <mtk_clkbuf_ctl.h>
/* Compatibility with the vendor adapter's expected symbol. */
static inline void clk_buf_ctrl(enum clk_buf_id id, bool onoff)
{
	clk_buf_ctrl_combine(id, onoff);
}
#endif
