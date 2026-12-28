// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2026 ArmDeck
/*
 * Minimal MediaTek MT6785 deep-suspend glue.
 *
 * The mainline kernel only knows how to enter s2idle on MT6785.  Entering
 * real suspend-to-RAM requires the SPM firmware interface used by the MTK
 * trusted firmware:
 *
 *   - notify SSPM through the SPM_SUSPEND IPI before entering suspend;
 *   - pass the PCM flags/timer/resource request to ATF;
 *   - enter the MT6785 suspend power state (0x01010005) through PSCI;
 *   - notify SSPM with SPM_RESUME after returning.
 *
 * The SPM firmware itself is loaded by LK (load_spm()) and lives in the
 * spmfw partition; this driver only supplies the runtime handshake.
 */

#include <linux/arm-smccc.h>
#include <linux/cpu_pm.h>
#include <linux/cpu.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/sched/clock.h>
#include <clocksource/arm_arch_timer.h>
#include <linux/suspend.h>
#include <asm/suspend.h>

#define MTK_SIP_SMC_AARCH_BIT			0x40000000UL
#define MTK_SIP_KERNEL_SPM_SUSPEND_ARGS		(0x82000220UL | MTK_SIP_SMC_AARCH_BIT)
#define MTK_SIP_KERNEL_SPM_FIRMWARE_STATUS	(0x82000221UL | MTK_SIP_SMC_AARCH_BIT)
#define MTK_SIP_KERNEL_SPM_IRQ0_HANDLER		(0x82000222UL | MTK_SIP_SMC_AARCH_BIT)
#define MTK_SIP_KERNEL_SPM_ARGS			(0x8200022aUL | MTK_SIP_SMC_AARCH_BIT)
#define MTK_SIP_KERNEL_SPM_PWR_CTRL_ARGS	(0x82000224UL | MTK_SIP_SMC_AARCH_BIT)
#define MTK_SIP_KERNEL_SPM_GET_PWR_CTRL_ARGS	(0x8200022bUL | MTK_SIP_SMC_AARCH_BIT)
#define SPM_PWR_CTRL_SUSPEND			17
#define PW_WAKE_SRC				12
/*
 * Deep suspend is woken only by the PMIC power key / RTC alarm:
 * KP_IRQ_B (PMIC power key), EINT/SYS_CIRQ (PMIC irq line carrying RTC
 * alarm and keys) and SPM_CPU_WAKEUP_EVENT (internal SPM->CPU wake signal
 * needed for CPU0 to exit WFI).  Do not enable WiFi/BT, USB, modem, timers
 * or other peripheral wake sources here.
 */
#define WAKE_SRC_KP_IRQ_B			(1U << 2)
#define WAKE_SRC_EINT_EVENT_B			(1U << 6)
#define WAKE_SRC_SYS_CIRQ_IRQ_B			(1U << 22)
#define WAKE_SRC_SPM_CPU_WAKEUP_EVENT		(1U << 28)

/* MTK_SIP_KERNEL_SPM_ARGS commands (vendor mtk_spm_internal.h). */
#define SPM_ARGS_SPMFW_IDX_KICK		0
#define SPM_ARGS_PCM_WDT		8
#define SPM_FIRMWARE_IDX		4266

/* SSPM SPM_SUSPEND IPI command/response layout (MT6785). */
#define IPI_ID_SPM_SUSPEND		7
#define IPI_OPT_POLLING			1
#define SPM_D_LEN			8
#define SPM_SUSPEND_CMD			0
#define SPM_RESUME_CMD			1

#define SPM_FLAG_DISABLE_VCORE_DVS	(1U << 3)
#define SPM_FLAG_DISABLE_VCORE_DFS	(1U << 4)
#define SPM_FLAG1_ENABLE_BIG_BUCK_OFF	(1U << 7)
#define SPM_FLAG1_ENABLE_BIG_BUCK_ON	(1U << 8)
#define SPM_FLAG1_FORCE_CPU_BUCK_OFF	(1U << 9)
#define SPM_FLAG1_DISABLE_VS1_VOTER	(1U << 22)
#define SPM_FLAG1_DISABLE_VS2_VOTER	(1U << 23)

#define MTK_SPM_SUSPEND_PSCI_STATE	0x01010005U
#define MTK_SPM_SUSPEND_FLAGS		(SPM_FLAG_DISABLE_VCORE_DVS | \
					 SPM_FLAG_DISABLE_VCORE_DFS)
#define MTK_SPM_SUSPEND_FLAGS1		(SPM_FLAG1_ENABLE_BIG_BUCK_OFF | \
					 SPM_FLAG1_ENABLE_BIG_BUCK_ON | \
					 SPM_FLAG1_FORCE_CPU_BUCK_OFF | \
					 SPM_FLAG1_DISABLE_VS1_VOTER | \
					 SPM_FLAG1_DISABLE_VS2_VOTER)
/* Vendor SPM_WAKE_PERIOD: periodic wake to let the AP check battery state. */
#define MTK_SPM_SUSPEND_WAKE_SEC	600U
#define MTK_SPM_SUSPEND_TIMER_TICKS	(MTK_SPM_SUSPEND_WAKE_SEC * 32768U)
#define MTK_SPM_PCM_WDT_SEC		30
#define MTK_SPM_IRQ_STA			0x130

/* APXGPT (legacy GPT) block; mainline uses systimer@10017000 instead. */
#define APXGPT_PHYS			0x10008000UL
#define APXGPT_IRQ_EN			0x00
#define APXGPT_IRQ_STA			0x04
#define APXGPT_IRQ_ACK			0x08
#define APXGPT5_CON			0x50

/* GICv3 distributor / MTK SYS_CIRQ / sysirq polarity registers. */
#define GICD_PHYS				0x0c000000UL
#define GICD_SIZE				0x10000UL
#define INT_POL_PHYS				0x0c53a650UL
#define INT_POL_SIZE				0x100UL
#define CIRQ_PHYS				0x10204000UL
#define CIRQ_SIZE				0x1000UL
#define CIRQ_IRQ_NUM				277
#define CIRQ_SPI_START				64

#define GICD_ISENABLER				0x100
#define GICD_ICENABLER				0x180
#define GICD_ISPENDR				0x200
#define GICD_ICFGR				0xc00

#define CIRQ_STA_BASE				0x000
#define CIRQ_ACK_BASE				0x040
#define CIRQ_MASK_BASE				0x080
#define CIRQ_MASK_SET_BASE			0x0c0
#define CIRQ_MASK_CLR_BASE			0x100
#define CIRQ_SENS_BASE				0x140
#define CIRQ_SENS_SET_BASE			0x180
#define CIRQ_SENS_CLR_BASE			0x1c0
#define CIRQ_POL_BASE				0x200
#define CIRQ_POL_SET_BASE			0x240
#define CIRQ_POL_CLR_BASE			0x280
#define CIRQ_CON				0x300

struct mtk_spm {
	void __iomem *base;
	void __iomem *gicd;
	void __iomem *cirq;
	void __iomem *int_pol;
	unsigned int spm_hwirq;
	unsigned int pmic_hwirq;
	u32 gic_en[16];
	int irq;
};

static struct mtk_spm *spm;

static int mtk_cirq_set_pol(unsigned int n, bool pos)
{
	u32 bit = BIT(n % 32);
	u32 reg = (n / 32) * 4;

	writel(bit, spm->cirq + reg + (pos ? CIRQ_POL_SET_BASE : CIRQ_POL_CLR_BASE));
	return 0;
}

static int mtk_cirq_set_sens(unsigned int n, bool edge)
{
	u32 bit = BIT(n % 32);
	u32 reg = (n / 32) * 4;

	writel(bit, spm->cirq + reg + (edge ? CIRQ_SENS_CLR_BASE : CIRQ_SENS_SET_BASE));
	return 0;
}

static void mtk_cirq_mask(unsigned int n)
{
	writel(BIT(n % 32), spm->cirq + (n / 32) * 4 + CIRQ_MASK_SET_BASE);
}

static void mtk_cirq_unmask(unsigned int n)
{
	writel(BIT(n % 32), spm->cirq + (n / 32) * 4 + CIRQ_MASK_CLR_BASE);
}

static u32 mtk_gic_pending_vec(u32 start_hwirq)
{
	u32 reg = start_hwirq / 32;
	u32 shift = start_hwirq % 32;
	u32 vec;

	if (!shift) {
		vec = readl(spm->gicd + GICD_ISPENDR + reg * 4);
	} else {
		vec = readl(spm->gicd + GICD_ISPENDR + reg * 4) >> shift;
		vec |= readl(spm->gicd + GICD_ISPENDR + (reg + 1) * 4) << (32 - shift);
	}
	return vec;
}

static void mtk_cirq_ack_all(void)
{
	int i;
	const int nreg = (CIRQ_IRQ_NUM + 31) / 32;

	for (i = 0; i < nreg; i++) {
		u32 pend = mtk_gic_pending_vec(CIRQ_SPI_START + (i + 1) * 32);
		u32 mask = readl(spm->cirq + CIRQ_MASK_BASE + i * 4);
		u32 ack = (~pend) | mask;

		writel(ack, spm->cirq + CIRQ_ACK_BASE + i * 4);
	}
	mb();
}

static void mtk_cirq_mask_all(void)
{
	int i;
	const int nreg = (CIRQ_IRQ_NUM + 31) / 32;

	for (i = 0; i < nreg; i++)
		writel(0xffffffff, spm->cirq + CIRQ_MASK_SET_BASE + i * 4);
	mb();
}

static void mtk_cirq_unmask_all(void)
{
	int i;
	const int nreg = (CIRQ_IRQ_NUM + 31) / 32;

	for (i = 0; i < nreg; i++)
		writel(0xffffffff, spm->cirq + CIRQ_MASK_CLR_BASE + i * 4);
	mb();
}

static void mtk_cirq_enable(void)
{
	u32 v;

	mtk_cirq_ack_all();
	v = readl(spm->cirq + CIRQ_CON);
	v = (v & 0x7) | 1 | 2;
	writel(v, spm->cirq + CIRQ_CON);
}

static void mtk_cirq_disable(void)
{
	u32 v = readl(spm->cirq + CIRQ_CON);

	writel((v & 0x7) & ~1, spm->cirq + CIRQ_CON);
}

static void mtk_cirq_clone_gic(void)
{
	unsigned int c;

	mtk_cirq_mask_all();
	for (c = 0; c < CIRQ_IRQ_NUM; c++) {
		unsigned int hw = c + 32 + CIRQ_SPI_START;
		u32 pol = readl(spm->int_pol + ((hw - 32) / 32) * 4);
		u32 cfg = readl(spm->gicd + GICD_ICFGR + (hw / 16) * 4);
		u32 word = hw / 32;
		bool neg = pol & BIT((hw - 32) % 32);
		bool edge = cfg & (2U << ((hw % 16) * 2));
		/* Use the pre-mask snapshot: GICD was already disabled so that
		 * the CPU cannot take interrupts while the PCM runs.  Only the
		 * PMIC irq line is allowed to wake through SYS_CIRQ (RTC alarm and
		 * PMIC keys); other wake IRQs (e.g. wlan0) are masked out. */
		bool enabled = word < 16 && (spm->gic_en[word] & BIT(hw % 32));

		if (spm->pmic_hwirq)
			enabled = enabled && hw == spm->pmic_hwirq;

		mtk_cirq_set_pol(c, !neg);
		mtk_cirq_set_sens(c, edge);
		if (enabled)
			mtk_cirq_unmask(c);
		else
			mtk_cirq_mask(c);
	}
}

static void mtk_cirq_flush(void)
{
	unsigned int c;

	mtk_cirq_unmask_all();
	for (c = 0; c < CIRQ_IRQ_NUM; c++) {
		u32 sta = readl(spm->cirq + CIRQ_STA_BASE + (c / 32) * 4);

		if (sta & BIT(c % 32)) {
			unsigned int hw = c + 32 + CIRQ_SPI_START;

			writel(BIT(hw % 32), spm->gicd + GICD_ISPENDR + (hw / 32) * 4);
		}
	}
	mtk_cirq_mask_all();
	mtk_cirq_ack_all();
}

static void mtk_spm_gic_backup(struct mtk_spm *s)
{
	int i;

	if (!s->gicd || !s->cirq || !s->int_pol)
		return;
	for (i = 1; i < 16; i++) {
		s->gic_en[i] = readl(s->gicd + GICD_ISENABLER + i * 4);
		writel(0xffffffff, s->gicd + GICD_ICENABLER + i * 4);
	}
	mb();
	/* Keep the SPM IRQ line enabled across suspend. */
	if (s->spm_hwirq >= 32) {
		writel(BIT(s->spm_hwirq % 32),
		       s->gicd + GICD_ISENABLER + (s->spm_hwirq / 32) * 4);
		mb();
	}
	mtk_cirq_clone_gic();
	mtk_cirq_enable();
}

static void mtk_spm_gic_restore(struct mtk_spm *s)
{
	int i;

	if (!s->gicd || !s->cirq || !s->int_pol)
		return;
	mtk_cirq_flush();
	mtk_cirq_disable();
	for (i = 1; i < 16; i++)
		writel(s->gic_en[i], s->gicd + GICD_ISENABLER + i * 4);
	mb();
}

extern int sspm_ipi_send_sync(int mid, int opts, void *buffer, int slot,
			      void *retbuf, int retslot);

struct spm_ipi_msg {
	u32 cmd;
	u32 ts_l;
	u32 ts_h;
	u32 clk_l;
	u32 clk_h;
	u32 opt;
	u32 pad[2];
};

static long mtk_spm_smc(unsigned long fn, unsigned long a0, unsigned long a1,
			unsigned long a2, unsigned long a3)
{
	struct arm_smccc_res res;

	arm_smccc_smc(fn, a0, a1, a2, a3, 0, 0, 0, &res);
	return (long)res.a0;
}

static int mtk_psci_cpu_suspend_finisher(unsigned long state)
{
	struct arm_smccc_res res;
	phys_addr_t pa_cpu_resume = __pa_symbol((unsigned long)cpu_resume);

	arm_smccc_smc(0xc4000001UL, state, pa_cpu_resume, 0, 0, 0, 0, 0, &res);
	return res.a0 ? -EINVAL : 0;
}

static int mtk_spm_sspm_command(u32 cmd)
{
	u64 ts = sched_clock();
	u64 clk = arch_timer_read_counter();
	struct spm_ipi_msg msg = {
		.cmd = cmd,
		.ts_l = lower_32_bits(ts),
		.ts_h = upper_32_bits(ts),
		.clk_l = lower_32_bits(clk),
		.clk_h = upper_32_bits(clk),
	};
	int (*send)(int, int, void *, int, void *, int);
	int ack = 0;
	int ret;

	send = symbol_get(sspm_ipi_send_sync);
	if (!send) {
		pr_warn_ratelimited("mtk-spm: SSPM IPI symbol unavailable\n");
		return -ENODEV;
	}

	ret = send(IPI_ID_SPM_SUSPEND, IPI_OPT_POLLING, &msg, SPM_D_LEN,
		   &ack, 1);
	symbol_put(sspm_ipi_send_sync);
	if (ret)
		pr_warn("mtk-spm: SSPM cmd %u failed ret=%d\n", cmd, ret);
	else if (ack < 0)
		pr_warn("mtk-spm: SSPM cmd %u nack=%d\n", cmd, ack);
	return ret ?: (ack < 0 ? ack : 0);
}

static irqreturn_t mtk_spm_irq_handler(int irq, void *data)
{
	struct mtk_spm *s = data;
	u32 isr;

	if (!s || !s->base)
		return IRQ_HANDLED;

	isr = readl(s->base + MTK_SPM_IRQ_STA);
	mtk_spm_smc(MTK_SIP_KERNEL_SPM_IRQ0_HANDLER, isr, 0, 0, 0);
	return IRQ_HANDLED;
}

static int mtk_spm_suspend_valid(suspend_state_t state)
{
	return state == PM_SUSPEND_MEM ? 1 : 0;
}

static void mtk_spm_set_online_wfi_en(void)
{
	u32 mask = (u32)cpumask_bits(cpu_online_mask)[0];
	int i;

	/* ATF's suspend_ctrl defaults all MP0_CPUx_WFI_EN to 0.  PCM needs
	 * WFI_EN=1 for the online (last) CPU, while CPUs offlined by the
	 * suspend core must not be waited on. */
	for (i = 0; i < 8; i++) {
		long r = mtk_spm_smc(MTK_SIP_KERNEL_SPM_PWR_CTRL_ARGS,
				     SPM_PWR_CTRL_SUSPEND, 179 + i,
				     (mask >> i) & 1, 0);

		if (r)
			pr_warn("mtk-spm: set wfi_en[%d] ret=%ld\n", i, r);
	}
}

static int mtk_spm_suspend_enter(suspend_state_t state)
{
	struct mtk_spm *s = spm;
	long fw_status;
	int ret, pmret;

	if (!s)
		return -ENODEV;

	fw_status = mtk_spm_smc(MTK_SIP_KERNEL_SPM_FIRMWARE_STATUS, 0, 0, 0, 0);
	if (fw_status < 1) {
		pr_warn("mtk-spm: SPM firmware not ready (%ld)\n", fw_status);
		return -ENODEV;
	}

	mtk_spm_set_online_wfi_en();

	/* Arm the PCM watchdog right before handing over to firmware. */
	mtk_spm_smc(MTK_SIP_KERNEL_SPM_ARGS, SPM_ARGS_PCM_WDT, 1,
		    MTK_SPM_PCM_WDT_SEC, 0);

	mtk_spm_gic_backup(s);

	/* Tell SSPM that AP is going to suspend (vendor spm_suspend_pre_process). */
	mtk_spm_sspm_command(SPM_SUSPEND_CMD);

	ret = mtk_spm_smc(MTK_SIP_KERNEL_SPM_SUSPEND_ARGS,
			  MTK_SPM_SUSPEND_FLAGS, MTK_SPM_SUSPEND_FLAGS1,
			  MTK_SPM_SUSPEND_TIMER_TICKS, 0);
	if (ret) {
		pr_warn("mtk-spm: SPM suspend args failed ret=%d\n", ret);
		goto out_resume;
	}

	pmret = cpu_pm_enter();
	if (pmret) {
		pr_warn("mtk-spm: cpu_pm_enter failed %d\n", pmret);
		ret = pmret;
		goto out_resume;
	}
	ret = cpu_suspend(MTK_SPM_SUSPEND_PSCI_STATE,
			  mtk_psci_cpu_suspend_finisher);
	cpu_pm_exit();

out_resume:
	/* Mirror vendor spm_suspend_post_process + GIC/CIRQ restore + WDT off. */
	mtk_spm_sspm_command(SPM_RESUME_CMD);
	mtk_spm_gic_restore(s);
	mtk_spm_smc(MTK_SIP_KERNEL_SPM_ARGS, SPM_ARGS_PCM_WDT, 0, 0, 0);

	return ret;
}

static const struct platform_suspend_ops mtk_spm_suspend_ops = {
	.valid = mtk_spm_suspend_valid,
	.enter = mtk_spm_suspend_enter,
};

static void mtk_spm_set_wake_sources(void)
{
	const u32 want = WAKE_SRC_KP_IRQ_B | WAKE_SRC_EINT_EVENT_B |
			 WAKE_SRC_SYS_CIRQ_IRQ_B |
			 WAKE_SRC_SPM_CPU_WAKEUP_EVENT;
	long ret;

	ret = mtk_spm_smc(MTK_SIP_KERNEL_SPM_PWR_CTRL_ARGS,
			  SPM_PWR_CTRL_SUSPEND, PW_WAKE_SRC, want, 0);
	if (ret)
		pr_warn("mtk-spm: failed to configure wake sources ret=%ld\n",
			ret);
}

static int __init mtk_spm_suspend_probe(void)
{
	struct device_node *np;
	unsigned long irq_flags = IRQF_TRIGGER_LOW | IRQF_NO_SUSPEND;
	struct mtk_spm *s;
	void __iomem *topck;
	void __iomem *apmixed;
	void __iomem *apxgpt;
	int ret;

	if (!of_machine_is_compatible("mediatek,mt6785"))
		return 0;

	np = of_find_compatible_node(NULL, NULL, "mediatek,sleep");
	if (!np)
		return 0;

	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s) {
		of_node_put(np);
		return -ENOMEM;
	}

	s->base = of_iomap(np, 0);
	s->irq = irq_of_parse_and_map(np, 0);
	if (!s->base) {
		pr_warn("mtk-spm: cannot map sleep base\n");
		kfree(s);
		of_node_put(np);
		return -ENODEV;
	}

	if (s->irq) {
		ret = request_irq(s->irq, mtk_spm_irq_handler, irq_flags,
				  "SPM", s);
		if (ret)
			pr_warn("mtk-spm: cannot request IRQ %d: %d\n",
				s->irq, ret);
	}
	of_node_put(np);

	s->gicd = ioremap(GICD_PHYS, GICD_SIZE);
	s->cirq = ioremap(CIRQ_PHYS, CIRQ_SIZE);
	s->int_pol = ioremap(INT_POL_PHYS, INT_POL_SIZE);
	if (s->irq) {
		struct irq_data *d = irq_get_irq_data(s->irq);

		while (d && d->parent_data)
			d = d->parent_data;
		if (d)
			s->spm_hwirq = d->hwirq;
	}
	{
		struct device_node *pnp;
		int pirq;

		/*
		 * PMIC interrupts (RTC alarm and PMIC keys) are chained
		 * through the pinctrl/EINT irq.  Use that parent GIC line as
		 * the only SYS_CIRQ wake source.
		 */
		pnp = of_find_compatible_node(NULL, NULL,
					      "mediatek,mt6785-pinctrl");
		if (pnp) {
			pirq = irq_of_parse_and_map(pnp, 0);
			if (pirq) {
				struct irq_data *d = irq_get_irq_data(pirq);

				while (d && d->parent_data)
					d = d->parent_data;
				if (d)
					s->pmic_hwirq = d->hwirq;
			}
			of_node_put(pnp);
		}
	}

	/*
	 * LK leaves APXGPT timer 5's interrupt enabled and pending, and SPM
	 * treats APXGPT1_EVENT_B as a wake source: deep suspend wakes up
	 * immediately until that stale event is cleared.  Mainline does not
	 * use APXGPT (its clockevent is systimer@10017000), so quiesce it here
	 * while its bus clock is still on (late_initcall runs before
	 * clk_disable_unused()).
	 */
	apxgpt = ioremap(APXGPT_PHYS, 0x1000UL);
	if (apxgpt) {
		u32 sta;

		writel(0, apxgpt + APXGPT5_CON);
		writel(0, apxgpt + APXGPT_IRQ_EN);
		writel(0x3f, apxgpt + APXGPT_IRQ_ACK);
		sta = readl(apxgpt + APXGPT_IRQ_STA) & 0x3f;
		if (sta)
			pr_warn("mtk-spm: APXGPT IRQ still pending: 0x%x\n", sta);
		iounmap(apxgpt);
	}

	/* Mirror the vendor clock init side effects that mainline does not
	 * perform: keep SCP/SPM related top-level gates and PLL config in the
	 * state expected by the LK-loaded SPM firmware. */
	topck = ioremap(0x10000000UL, 0x1000UL);
	if (topck) {
		writel(readl(topck + 0x200) | 0x3ff, topck + 0x200);
		writel(readl(topck + 0x210) | 0x11, topck + 0x210);
		iounmap(topck);
	}
	apmixed = ioremap(0x1000c000UL, 0x1000UL);
	if (apmixed) {
		writel(readl(apmixed + 0x0c) & 0x00044440, apmixed + 0x0c);
		writel(readl(apmixed + 0x10) & 0x00000004, apmixed + 0x10);
		writel(readl(apmixed + 0x18) & 0xfffdffff, apmixed + 0x18);
		iounmap(apmixed);
	}

	/* Kick the firmware selection the same way vendor spm_module_init does. */
	mtk_spm_smc(MTK_SIP_KERNEL_SPM_ARGS, SPM_ARGS_SPMFW_IDX_KICK, 0,
		    SPM_FIRMWARE_IDX, 0);
	mtk_spm_set_wake_sources();

	spm = s;
	suspend_set_ops(&mtk_spm_suspend_ops);
	pr_info("mtk-spm: MT6785 deep suspend ops registered (irq=%d pmic_hwirq=%u)\n",
		s->irq, s->pmic_hwirq);
	return 0;
}
late_initcall(mtk_spm_suspend_probe);
