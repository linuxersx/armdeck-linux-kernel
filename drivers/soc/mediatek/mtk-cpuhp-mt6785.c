// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT6785 CPU hotplug power-down workaround.
 *
 * Vendor kernel (MiCode Xiaomi_Kernel_OpenSource, begonia-r-oss, 4.14)
 * installs its own CPU hotplug shim at CPUHP_BP_PREPARE_DYN: after a CPU is
 * dead it issues the MTK SIP POWER_DOWN_CORE call, and POWER_DOWN_CLUSTER
 * when the last CPU of a cluster goes down.
 *
 * Without that step the ATF leaves the core in a state where the next
 * PSCI CPU_ON never completes: offlining succeeds ("psci: CPU1 killed"),
 * but onlining hangs and eventually wedges another CPU (RCU stall).
 *
 * SIP IDs from vendor mt-plat/mtk_secure_api.h (AArch64 sets bit 30):
 *   MTK_SIP_POWER_DOWN_CLUSTER (0x82000210 | 0x40000000) = 0xc2000210
 *   MTK_SIP_POWER_UP_CLUSTER   (0x82000211 | 0x40000000) = 0xc2000211
 *   MTK_SIP_POWER_DOWN_CORE    (0x82000212 | 0x40000000) = 0xc2000212
 *   MTK_SIP_POWER_UP_CORE      (0x82000213 | 0x40000000) = 0xc2000213
 *
 * The vendor's cpuhp_platform_cpuon() is a no-op on MT6785; CPU_ON itself is
 * handled by PSCI/ATF, so only the power-down path is replicated here.
 */

#include <linux/arm-smccc.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/of.h>

#define MTK_SIP_POWER_DOWN_CLUSTER	0xc2000210UL
#define MTK_SIP_POWER_DOWN_CORE		0xc2000212UL

/* MT6785: cluster0 = cpu0-5 (A55), cluster1 = cpu6-7 (A76) */
#define MTK6785_CLUSTER0_FIRST		0
#define MTK6785_CLUSTER0_LAST		5
#define MTK6785_CLUSTER1_FIRST		6
#define MTK6785_CLUSTER1_LAST		7

static int mt6785_cpu_cluster(unsigned int cpu)
{
	return cpu >= MTK6785_CLUSTER1_FIRST ? 1 : 0;
}

static bool mt6785_cluster_has_online_cpu(int cluster, unsigned int dying)
{
	unsigned int first = cluster ? MTK6785_CLUSTER1_FIRST
				     : MTK6785_CLUSTER0_FIRST;
	unsigned int last = cluster ? MTK6785_CLUSTER1_LAST
				    : MTK6785_CLUSTER0_LAST;
	unsigned int cpu;

	for (cpu = first; cpu <= last; cpu++) {
		if (cpu == dying)
			continue;
		if (cpu_online(cpu))
			return true;
	}

	return false;
}

static int mt6785_cpuhp_up(unsigned int cpu)
{
	/* vendor cpuhp_platform_cpuon() 在 MT6785 上是空实现 */
	return 0;
}

static int mt6785_cpuhp_dead(unsigned int cpu)
{
	struct arm_smccc_res res;
	int cluster = mt6785_cpu_cluster(cpu);

	/* 通知 ATF 该 core 已经下线，需要真正断电 */
	arm_smccc_smc(MTK_SIP_POWER_DOWN_CORE, cpu, 0, 0, 0, 0, 0, 0, &res);
	pr_debug("mt6785-cpuhp: CPU%u POWER_DOWN_CORE ret=%ld\n",
		 cpu, (long)res.a0);

	/* 同簇最后一个 CPU 下线时，再关簇 */
	if (!mt6785_cluster_has_online_cpu(cluster, cpu)) {
		arm_smccc_smc(MTK_SIP_POWER_DOWN_CLUSTER, cluster,
			      0, 0, 0, 0, 0, 0, &res);
		pr_debug("mt6785-cpuhp: cluster%d POWER_DOWN_CLUSTER ret=%ld\n",
			 cluster, (long)res.a0);
	}

	return 0;
}

static int __init mt6785_cpuhp_init(void)
{
	if (!of_machine_is_compatible("mediatek,mt6785"))
		return 0;

	cpuhp_setup_state_nocalls(CPUHP_BP_PREPARE_DYN,
				  "soc/mediatek/mt6785-cpuhp:prepare",
				  mt6785_cpuhp_up, mt6785_cpuhp_dead);

	pr_info("mt6785-cpuhp: MTK SIP power-down shim registered\n");
	return 0;
}
late_initcall(mt6785_cpuhp_init);
