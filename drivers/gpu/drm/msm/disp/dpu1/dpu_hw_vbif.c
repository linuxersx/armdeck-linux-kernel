// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2026 ArmDeck
/* Copyright (c) 2015-2018, The Linux Foundation. All rights reserved.
 */

#include <drm/drm_managed.h>
#include <linux/delay.h>

#include "dpu_hwio.h"
#include "dpu_hw_catalog.h"
#include "dpu_hw_vbif.h"

#define VBIF_VERSION			0x0000
#define VBIF_CLKON			0x0004
#define VBIF_CLK_FORCE_CTRL0		0x0008
#define VBIF_CLK_FORCE_CTRL1		0x000C
#define VBIF_QOS_REMAP_00		0x0020
#define VBIF_QOS_REMAP_01		0x0024
#define VBIF_QOS_REMAP_10		0x0028
#define VBIF_QOS_REMAP_11		0x002C
#define VBIF_WRITE_GATHER_EN		0x00AC
#define VBIF_IN_RD_LIM_CONF0		0x00B0
#define VBIF_IN_RD_LIM_CONF1		0x00B4
#define VBIF_IN_RD_LIM_CONF2		0x00B8
#define VBIF_IN_WR_LIM_CONF0		0x00C0
#define VBIF_IN_WR_LIM_CONF1		0x00C4
#define VBIF_IN_WR_LIM_CONF2		0x00C8
#define VBIF_OUT_RD_LIM_CONF0		0x00D0
#define VBIF_OUT_WR_LIM_CONF0		0x00D4
#define VBIF_OUT_AXI_AMEMTYPE_CONF0	0x0160
#define VBIF_OUT_AXI_AMEMTYPE_CONF1	0x0164
#define VBIF_XIN_PND_ERR		0x0190
#define VBIF_XIN_SRC_ERR		0x0194
#define VBIF_XIN_CLR_ERR		0x019C
#define VBIF_XIN_HALT_CTRL0		0x0200
#define VBIF_XIN_HALT_CTRL1		0x0204
#define VBIF_AXI_HALT_CTRL0		0x0208
#define VBIF_AXI_HALT_CTRL1		0x020C
#define VBIF_XINL_QOS_RP_REMAP_000	0x0550
#define VBIF_XINL_QOS_LVL_REMAP_000(vbif)	(VBIF_XINL_QOS_RP_REMAP_000 + (vbif)->cap->qos_rp_remap_size)

static void dpu_hw_clear_errors(struct dpu_hw_vbif *vbif,
		u32 *pnd_errors, u32 *src_errors)
{
	struct dpu_hw_blk_reg_map *c;
	u32 pnd, src;

	if (!vbif)
		return;
	c = &vbif->hw;
	pnd = DPU_REG_READ(c, VBIF_XIN_PND_ERR);
	src = DPU_REG_READ(c, VBIF_XIN_SRC_ERR);

	if (pnd_errors)
		*pnd_errors = pnd;
	if (src_errors)
		*src_errors = src;

	DPU_REG_WRITE(c, VBIF_XIN_CLR_ERR, pnd | src);
}

static void dpu_hw_set_mem_type(struct dpu_hw_vbif *vbif,
		u32 xin_id, u32 value)
{
	struct dpu_hw_blk_reg_map *c;
	u32 reg_off;
	u32 bit_off;
	u32 reg_val;

	/*
	 * Assume 4 bits per bit field, 8 fields per 32-bit register so
	 * 16 bit fields maximum across two registers
	 */
	if (!vbif || xin_id >= MAX_XIN_COUNT || xin_id >= 16)
		return;

	c = &vbif->hw;

	if (xin_id >= 8) {
		xin_id -= 8;
		reg_off = VBIF_OUT_AXI_AMEMTYPE_CONF1;
	} else {
		reg_off = VBIF_OUT_AXI_AMEMTYPE_CONF0;
	}
	bit_off = (xin_id & 0x7) * 4;
	reg_val = DPU_REG_READ(c, reg_off);
	reg_val &= ~(0x7 << bit_off);
	reg_val |= (value & 0x7) << bit_off;
	DPU_REG_WRITE(c, reg_off, reg_val);
}

static void dpu_hw_set_limit_conf(struct dpu_hw_vbif *vbif,
		u32 xin_id, bool rd, u32 limit)
{
	struct dpu_hw_blk_reg_map *c = &vbif->hw;
	u32 reg_val;
	u32 reg_off;
	u32 bit_off;

	if (rd)
		reg_off = VBIF_IN_RD_LIM_CONF0;
	else
		reg_off = VBIF_IN_WR_LIM_CONF0;

	reg_off += (xin_id / 4) * 4;
	bit_off = (xin_id % 4) * 8;
	reg_val = DPU_REG_READ(c, reg_off);
	reg_val &= ~(0xFF << bit_off);
	reg_val |= (limit) << bit_off;
	DPU_REG_WRITE(c, reg_off, reg_val);
}

static u32 dpu_hw_get_limit_conf(struct dpu_hw_vbif *vbif,
		u32 xin_id, bool rd)
{
	struct dpu_hw_blk_reg_map *c = &vbif->hw;
	u32 reg_val;
	u32 reg_off;
	u32 bit_off;
	u32 limit;

	if (rd)
		reg_off = VBIF_IN_RD_LIM_CONF0;
	else
		reg_off = VBIF_IN_WR_LIM_CONF0;

	reg_off += (xin_id / 4) * 4;
	bit_off = (xin_id % 4) * 8;
	reg_val = DPU_REG_READ(c, reg_off);
	limit = (reg_val >> bit_off) & 0xFF;

	return limit;
}

static void dpu_hw_set_halt_ctrl(struct dpu_hw_vbif *vbif,
		u32 xin_id, bool enable)
{
	struct dpu_hw_blk_reg_map *c = &vbif->hw;
	u32 reg_val;

	reg_val = DPU_REG_READ(c, VBIF_XIN_HALT_CTRL0);

	if (enable)
		reg_val |= BIT(xin_id);
	else
		reg_val &= ~BIT(xin_id);

	DPU_REG_WRITE(c, VBIF_XIN_HALT_CTRL0, reg_val);
}

static bool dpu_hw_get_halt_ctrl(struct dpu_hw_vbif *vbif,
		u32 xin_id)
{
	struct dpu_hw_blk_reg_map *c = &vbif->hw;
	u32 reg_val;

	reg_val = DPU_REG_READ(c, VBIF_XIN_HALT_CTRL1);

	return (reg_val & BIT(xin_id)) ? true : false;
}

/*
 * ArmDeck（移植 vendor sde_hw_set_axi_halt）：掉电前 halt VBIF 的 AXI 端口。
 * ArmDeck (ported from vendor sde_hw_set_axi_halt): halt VBIF AXI ports before power-off.
 *
 * 若在还有 in-flight 事务时就把 CX/显示域掉电，AXI 事务永远不会返回，
 * If the CX/display domains are powered off while in-flight transactions exist, AXI transactions never return,
 * resume 后整条显示 AXI 通路（MDP CTL 复位、DSI 命令 DMA）全部卡死。
 * and after resume the whole display AXI path (MDP CTL reset, DSI command DMA) is completely stuck.
 * vendor 在 SDE_POWER_EVENT_PRE_DISABLE 里先 halt AXI 并等 ACK。
 * The vendor halts AXI and waits for ACK in SDE_POWER_EVENT_PRE_DISABLE first.
 */
static void dpu_hw_set_axi_halt(struct dpu_hw_vbif *vbif)
{
	struct dpu_hw_blk_reg_map *c;

	if (!vbif)
		return;

	c = &vbif->hw;

	DPU_REG_WRITE(c, VBIF_CLKON, BIT(0));
	DPU_REG_WRITE(c, VBIF_AXI_HALT_CTRL0, BIT(0));
	/* 确保 halt 请求已经写下去 */
	/* Ensure the halt request has been written */
	wmb();
}

static int dpu_hw_get_axi_halt_status(struct dpu_hw_vbif *vbif)
{
	struct dpu_hw_blk_reg_map *c;
	u32 val;
	int i;

	if (!vbif)
		return -EINVAL;

	c = &vbif->hw;

	for (i = 0; i < 40; i++) {
		val = DPU_REG_READ(c, VBIF_AXI_HALT_CTRL1);
		if (val & BIT(0))
			return 0;
		usleep_range(50, 100);
	}

	/*
	 * ArmDeck：与 vendor sde_hw_get_axi_halt_status() 一致 —— bit0 超时后
	 * ArmDeck: consistent with vendor sde_hw_get_axi_halt_status() -- after bit0 times out,
	 * 再看 AXI 端口 0/1 的 halt 状态位（bit4/bit5），置位同样视为已 halt。
	 * also check the halt status bits of AXI ports 0/1 (bit4/bit5); if set, also treat as halted.
	 * 只查 bit0 会对本平台误报 -110。
	 * Checking only bit0 falsely reports -110 on this platform.
	 */
	val = DPU_REG_READ(c, VBIF_AXI_HALT_CTRL1);
	if (val & (BIT(4) | BIT(5)))
		return 0;

	return -ETIMEDOUT;
}

/*
 * ArmDeck: 上电后恢复 VBIF 时钟并解除 AXI halt，否则 VBIF 会一直拒绝新事务。
 * ArmDeck: after power-on, restore the VBIF clock and release AXI halt, otherwise VBIF will keep rejecting new transactions.
 *
 * 实测（首次 frame_done_timeout 的 devcoredump，在任何 CTL reset 之前）：
 * Observed (devcoredump of first frame_done_timeout, before any CTL reset):
 *   - 健康开机：VBIF_CLKON = 1，INTF 帧计数正常增长；
 *   - Healthy boot: VBIF_CLKON = 1, INTF frame count increases normally;
 *   - s2idle 恢复后：VBIF_CLKON = 0，CTL kickoff 后 PP done 永远不来，
 *   - After s2idle resume: VBIF_CLKON = 0, PP done never arrives after CTL kickoff,
 *     INTF 帧/行计数为 0，而面板 TE 引脚仍在正常翻转。
 *     INTF frame/line count is 0, while the panel TE pin still toggles normally.
 * 原因是 suspend 时写的 VBIF_CLKON=1 随 MDSS 电源域掉电丢失，复位默认
 * The cause is that VBIF_CLKON=1 written during suspend is lost with MDSS power domain power-off, and the reset default
 * 值是 0；resume 只清了 AXI_HALT_CTRL0，没把 VBIF 时钟重新打开，MDP 的
 * value is 0; resume only cleared AXI_HALT_CTRL0 and did not re-enable the VBIF clock, so MDP's
 * AXI 取数事务无法完成。这里先恢复 VBIF_CLKON=1，再解除 halt。
 * AXI fetch transactions cannot complete. Here restore VBIF_CLKON=1 first, then release the halt.
 */
static void dpu_hw_set_axi_unhalt(struct dpu_hw_vbif *vbif)
{
	struct dpu_hw_blk_reg_map *c;

	if (!vbif)
		return;

	c = &vbif->hw;

	DPU_REG_WRITE(c, VBIF_CLKON, BIT(0));
	DPU_REG_WRITE(c, VBIF_AXI_HALT_CTRL0, 0);
	wmb();
}

static void dpu_hw_set_qos_remap(struct dpu_hw_vbif *vbif,
		u32 xin_id, u32 level, u32 remap_level)
{
	struct dpu_hw_blk_reg_map *c;
	u32 reg_lvl, reg_val, reg_val_lvl, mask, reg_high, reg_shift;

	if (!vbif)
		return;

	c = &vbif->hw;

	reg_lvl = VBIF_XINL_QOS_LVL_REMAP_000(vbif);
	reg_high = ((xin_id & 0x8) >> 3) * 4 + (level * 8);
	reg_shift = (xin_id & 0x7) * 4;

	reg_val = DPU_REG_READ(c, VBIF_XINL_QOS_RP_REMAP_000 + reg_high);
	reg_val_lvl = DPU_REG_READ(c, reg_lvl + reg_high);

	mask = 0x7 << reg_shift;

	reg_val &= ~mask;
	reg_val |= (remap_level << reg_shift) & mask;

	reg_val_lvl &= ~mask;
	reg_val_lvl |= (remap_level << reg_shift) & mask;

	DPU_REG_WRITE(c, VBIF_XINL_QOS_RP_REMAP_000 + reg_high, reg_val);
	DPU_REG_WRITE(c, reg_lvl + reg_high, reg_val_lvl);
}

static void dpu_hw_set_write_gather_en(struct dpu_hw_vbif *vbif, u32 xin_id)
{
	struct dpu_hw_blk_reg_map *c;
	u32 reg_val;

	if (!vbif || xin_id >= MAX_XIN_COUNT)
		return;

	c = &vbif->hw;

	reg_val = DPU_REG_READ(c, VBIF_WRITE_GATHER_EN);
	reg_val |= BIT(xin_id);
	DPU_REG_WRITE(c, VBIF_WRITE_GATHER_EN, reg_val);
}

static void _setup_vbif_ops(struct dpu_hw_vbif_ops *ops,
		unsigned long cap)
{
	ops->set_limit_conf = dpu_hw_set_limit_conf;
	ops->get_limit_conf = dpu_hw_get_limit_conf;
	ops->set_halt_ctrl = dpu_hw_set_halt_ctrl;
	ops->get_halt_ctrl = dpu_hw_get_halt_ctrl;
	ops->set_axi_halt = dpu_hw_set_axi_halt;
	ops->get_axi_halt_status = dpu_hw_get_axi_halt_status;
	ops->set_axi_unhalt = dpu_hw_set_axi_unhalt;
	if (test_bit(DPU_VBIF_QOS_REMAP, &cap))
		ops->set_qos_remap = dpu_hw_set_qos_remap;
	ops->set_mem_type = dpu_hw_set_mem_type;
	ops->clear_errors = dpu_hw_clear_errors;
	ops->set_write_gather_en = dpu_hw_set_write_gather_en;
}

/**
 * dpu_hw_vbif_init() - Initializes the VBIF driver for the passed
 * VBIF catalog entry.
 * @dev:  Corresponding device for devres management
 * @cfg:  VBIF catalog entry for which driver object is required
 * @addr: Mapped register io address of MDSS
 */
struct dpu_hw_vbif *dpu_hw_vbif_init(struct drm_device *dev,
				     const struct dpu_vbif_cfg *cfg,
				     void __iomem *addr)
{
	struct dpu_hw_vbif *c;

	c = drmm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return ERR_PTR(-ENOMEM);

	c->hw.blk_addr = addr;
	c->hw.log_mask = DPU_DBG_MASK_VBIF;

	/*
	 * Assign ops
	 */
	c->cap = cfg;
	_setup_vbif_ops(&c->ops, c->cap->features);

	/* no need to register sub-range in dpu dbg, dump entire vbif io base */

	return c;
}
