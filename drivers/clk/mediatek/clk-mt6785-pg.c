// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal MT6785 CONN power-gate clock provider.
 *
 * The vendor connectivity driver consumes a clock named "conn".  On MT6785
 * that clock is the scpsys "pg_conn" gate, whose enable sequence powers the
 * CONN MTCMOS domain.  Mainline has the CONN power domain data but no clock
 * provider, so the WMT driver was previously forced to duplicate the SPM
 * sequence.  Expose the gate as a clock so clk_prepare_enable() performs the
 * vendor power-on sequence.
 *
 * The CONN subsystem is left powered on by the bootloader on this device, so
 * the first clk_enable() would otherwise find the MTCMOS already up.  The
 * vendor always powers CONN from the off state (its kernel powers the domain
 * down during boot); the CONNSYS MCU needs that power-on reset to start its
 * boot ROM.  Therefore cycle the domain off first when it is already on.
 */

#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

#define CONN_PWR_CON		0x320
#define PWR_STATUS		0x160
#define PWR_STATUS_2ND		0x164
#define CONN_PWR_STA_MASK	BIT(1)
#define PWR_RST_B		BIT(0)
#define PWR_ISO			BIT(1)
#define PWR_ON			BIT(2)
#define PWR_ON_2ND		BIT(3)
#define PWR_CLK_DIS		BIT(4)
#define CONN_PROT_STEP1		(BIT(13) | BIT(18))
#define CONN_PROT_STEP2		BIT(14)
#define CONN_PROT_STEP2_1	BIT(10)
#define PROTECTEN_SET		0x2a0
#define PROTECTEN_CLR		0x2a4
#define PROTECTEN_1_SET		0x2a8
#define PROTECTEN_1_CLR		0x2ac

struct mt6785_pg_conn {
	struct clk_hw hw;
	void __iomem *spm;
	void __iomem *infracfg;
};

static inline struct mt6785_pg_conn *to_pg_conn(struct clk_hw *hw)
{
	return container_of(hw, struct mt6785_pg_conn, hw);
}

static int pg_conn_wait_on(void __iomem *spm)
{
	int i;

	for (i = 0; i < 1000; i++) {
		u32 s0 = readl(spm + PWR_STATUS);
		u32 s1 = readl(spm + PWR_STATUS_2ND);

		if ((s0 & CONN_PWR_STA_MASK) &&
		    (s1 & CONN_PWR_STA_MASK))
			return 0;
		udelay(100);
	}
	return -ETIMEDOUT;
}

static int pg_conn_wait_off(void __iomem *spm)
{
	int i;

	for (i = 0; i < 1000; i++) {
		u32 s0 = readl(spm + PWR_STATUS);
		u32 s1 = readl(spm + PWR_STATUS_2ND);

		if (!(s0 & CONN_PWR_STA_MASK) &&
		    !(s1 & CONN_PWR_STA_MASK))
			return 0;
		udelay(100);
	}
	return -ETIMEDOUT;
}

/* Vendor spm_mtcmos_ctrl_conn(STA_POWER_DOWN). */
static void pg_conn_power_off(struct mt6785_pg_conn *pg)
{
	void __iomem *spm = pg->spm;
	u32 v;

	writel(CONN_PROT_STEP2, pg->infracfg + PROTECTEN_SET);
	writel(CONN_PROT_STEP2_1, pg->infracfg + PROTECTEN_1_SET);
	writel(CONN_PROT_STEP1, pg->infracfg + PROTECTEN_SET);

	v = readl(spm + CONN_PWR_CON);
	writel(v | PWR_ISO, spm + CONN_PWR_CON);
	v = readl(spm + CONN_PWR_CON);
	writel(v | PWR_CLK_DIS, spm + CONN_PWR_CON);
	v = readl(spm + CONN_PWR_CON);
	writel(v & ~PWR_RST_B, spm + CONN_PWR_CON);
	v = readl(spm + CONN_PWR_CON);
	writel(v & ~PWR_ON, spm + CONN_PWR_CON);
	v = readl(spm + CONN_PWR_CON);
	writel(v & ~PWR_ON_2ND, spm + CONN_PWR_CON);

	if (pg_conn_wait_off(spm))
		pr_warn("[pg_conn] CONN power off timeout\n");
}

static int pg_conn_enable(struct clk_hw *hw)
{
	struct mt6785_pg_conn *pg = to_pg_conn(hw);
	void __iomem *spm = pg->spm;
	u32 v;

	/* Bootloader may have left CONN powered on; force a power-on reset. */
	if (readl(spm + PWR_STATUS) & CONN_PWR_STA_MASK) {
		pr_info("[pg_conn] CONN already on, power cycling for MCU POR\n");
		pg_conn_power_off(pg);
	}

	v = readl(spm + CONN_PWR_CON);
	writel(v | PWR_ON, spm + CONN_PWR_CON);
	writel(readl(spm + CONN_PWR_CON) | PWR_ON_2ND, spm + CONN_PWR_CON);

	if (pg_conn_wait_on(spm))
		return -ETIMEDOUT;

	v = readl(spm + CONN_PWR_CON);
	v &= ~PWR_CLK_DIS;
	writel(v, spm + CONN_PWR_CON);
	v = readl(spm + CONN_PWR_CON);
	v &= ~PWR_ISO;
	writel(v, spm + CONN_PWR_CON);
	v = readl(spm + CONN_PWR_CON);
	v |= PWR_RST_B;
	writel(v, spm + CONN_PWR_CON);

	/* Release bus protect: step2:0, step2:1, step1:0 (vendor order). */
	writel(CONN_PROT_STEP2, pg->infracfg + PROTECTEN_CLR);
	writel(CONN_PROT_STEP2_1, pg->infracfg + PROTECTEN_1_CLR);
	writel(CONN_PROT_STEP1, pg->infracfg + PROTECTEN_CLR);

	return 0;
}

static void pg_conn_disable(struct clk_hw *hw)
{
	struct mt6785_pg_conn *pg = to_pg_conn(hw);

	if (readl(pg->spm + PWR_STATUS) & CONN_PWR_STA_MASK)
		pg_conn_power_off(pg);
}

static int pg_conn_is_enabled(struct clk_hw *hw)
{
	struct mt6785_pg_conn *pg = to_pg_conn(hw);

	return !!(readl(pg->spm + PWR_STATUS) & CONN_PWR_STA_MASK);
}

static const struct clk_ops pg_conn_ops = {
	.enable = pg_conn_enable,
	.disable = pg_conn_disable,
	.is_enabled = pg_conn_is_enabled,
};

static const struct of_device_id mt6785_pg_conn_of_match[] = {
	{ .compatible = "mediatek,mt6785-pg-clk" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6785_pg_conn_of_match);

static int mt6785_pg_conn_probe(struct platform_device *pdev)
{
	struct mt6785_pg_conn *pg;
	struct clk_init_data init = {
		.name = "pg_conn",
		.ops = &pg_conn_ops,
		.flags = CLK_IGNORE_UNUSED,
	};
	struct clk *clk;
	int ret;

	pg = devm_kzalloc(&pdev->dev, sizeof(*pg), GFP_KERNEL);
	if (!pg)
		return -ENOMEM;

	pg->spm = devm_of_iomap(&pdev->dev, pdev->dev.of_node, 0, NULL);
	if (IS_ERR(pg->spm))
		return PTR_ERR(pg->spm);
	pg->infracfg = devm_of_iomap(&pdev->dev, pdev->dev.of_node, 1, NULL);
	if (IS_ERR(pg->infracfg))
		return PTR_ERR(pg->infracfg);

	pg->hw.init = &init;
	clk = devm_clk_register(&pdev->dev, &pg->hw);
	if (IS_ERR(clk))
		return PTR_ERR(clk);

	return devm_of_clk_add_hw_provider(&pdev->dev, of_clk_hw_simple_get,
					   &pg->hw);
}

static struct platform_driver mt6785_pg_conn_driver = {
	.probe = mt6785_pg_conn_probe,
	.driver = {
		.name = "mt6785-pg-conn",
		.of_match_table = mt6785_pg_conn_of_match,
	},
};
module_platform_driver(mt6785_pg_conn_driver);

MODULE_DESCRIPTION("Minimal MT6785 CONN pg_conn clock provider");
MODULE_LICENSE("GPL");
