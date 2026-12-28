// SPDX-License-Identifier: GPL-2.0
/*
 * Power off through the MediaTek MT6359 PMIC.
 *
 * The vendor firmware powers the system down by releasing the PMIC power
 * hold (RG_PWRHOLD, register 0x0a08 bit 0).  Keeping that bit set is what
 * makes the PMIC stay on after the power key is released; clearing it while
 * running cuts the rails immediately.
 */

#include <linux/delay.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reboot.h>
#include <linux/mfd/mt6397/core.h>

#define MT6359_RG_PWRHOLD	0x0a08
#define MT6359_RG_PWRHOLD_MASK	BIT(0)

struct mt6359_pwrc {
	struct regmap *regmap;
};

static int mt6359_do_poweroff(struct sys_off_data *data)
{
	struct mt6359_pwrc *pwrc = data->cb_data;
	int ret;

	ret = regmap_update_bits(pwrc->regmap, MT6359_RG_PWRHOLD,
				 MT6359_RG_PWRHOLD_MASK, 0);
	if (ret)
		pr_err("mt6359-poweroff: failed to clear PWRHOLD: %d\n", ret);

	/* The PMIC should have cut power by now.  If it did not, wait a bit
	 * so the shutdown path does not race with a still-running system. */
	mdelay(1000);
	WARN_ONCE(1, "Unable to power off system\n");

	return NOTIFY_DONE;
}

static int mt6359_pwrc_probe(struct platform_device *pdev)
{
	struct mt6397_chip *chip = dev_get_drvdata(pdev->dev.parent);
	struct mt6359_pwrc *pwrc;
	int ret;

	if (!chip || !chip->regmap)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "failed to get parent PMIC regmap\n");

	pwrc = devm_kzalloc(&pdev->dev, sizeof(*pwrc), GFP_KERNEL);
	if (!pwrc)
		return -ENOMEM;

	pwrc->regmap = chip->regmap;


	ret = devm_register_sys_off_handler(&pdev->dev,
					    SYS_OFF_MODE_POWER_OFF,
					    SYS_OFF_PRIO_DEFAULT,
					    mt6359_do_poweroff, pwrc);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to register power-off handler\n");

	return 0;
}

static const struct of_device_id mt6359_pwrc_of_match[] = {
	{ .compatible = "mediatek,mt6359-poweroff" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6359_pwrc_of_match);

static struct platform_driver mt6359_pwrc_driver = {
	.driver = {
		.name = "mt6359-poweroff",
		.of_match_table = mt6359_pwrc_of_match,
	},
	.probe = mt6359_pwrc_probe,
};
module_platform_driver(mt6359_pwrc_driver);

MODULE_DESCRIPTION("MediaTek MT6359 PMIC power-off driver");
MODULE_LICENSE("GPL");
