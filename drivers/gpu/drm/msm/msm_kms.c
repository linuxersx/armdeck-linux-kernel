// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2026 ArmDeck
/*
 * Copyright (c) 2016-2018, 2020-2021 The Linux Foundation. All rights reserved.
 * Copyright (C) 2013 Red Hat
 * Author: Rob Clark <robdclark@gmail.com>
 */

#include <linux/aperture.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/sched/mm.h>
#include <uapi/linux/sched/types.h>

#include <drm/drm_colorop.h>
#include <drm/drm_drv.h>
#include <drm/drm_mode_config.h>
#include <drm/drm_vblank.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_client_event.h>
#include <drm/clients/drm_client_setup.h>

#include "disp/msm_disp_snapshot.h"
#include "msm_drv.h"
#include "msm_gem.h"
#include "msm_kms.h"
#include "msm_mmu.h"

extern void armdeck_panel_early_screen_off(void);
extern void armdeck_panel_flush_early_poweroff(void);

static bool armdeck_is_odin3(void);
static void armdeck_force_modeset_on_resume(struct drm_device *ddev);
static void armdeck_pre_suspend_frame_commit(struct drm_device *ddev);
static int armdeck_atomic_commit(struct drm_device *dev,
				 struct drm_atomic_commit *state,
				 bool nonblock);

static const struct drm_mode_config_funcs mode_config_funcs = {
	.fb_create = msm_framebuffer_create,
	.atomic_check = msm_atomic_check,
	.atomic_commit = armdeck_atomic_commit,
};

static const struct drm_mode_config_helper_funcs mode_config_helper_funcs = {
	.atomic_commit_tail = msm_atomic_commit_tail,
};

static irqreturn_t msm_irq(int irq, void *arg)
{
	struct drm_device *dev = arg;
	struct msm_drm_private *priv = dev->dev_private;
	struct msm_kms *kms = priv->kms;

	BUG_ON(!kms);

	return kms->funcs->irq(kms);
}

static void msm_irq_preinstall(struct drm_device *dev)
{
	struct msm_drm_private *priv = dev->dev_private;
	struct msm_kms *kms = priv->kms;

	BUG_ON(!kms);

	kms->funcs->irq_preinstall(kms);
}

static int msm_irq_postinstall(struct drm_device *dev)
{
	struct msm_drm_private *priv = dev->dev_private;
	struct msm_kms *kms = priv->kms;

	BUG_ON(!kms);

	if (kms->funcs->irq_postinstall)
		return kms->funcs->irq_postinstall(kms);

	return 0;
}

static int msm_irq_install(struct drm_device *dev, unsigned int irq)
{
	struct msm_drm_private *priv = dev->dev_private;
	struct msm_kms *kms = priv->kms;
	int ret;

	if (irq == IRQ_NOTCONNECTED)
		return -ENOTCONN;

	msm_irq_preinstall(dev);

	ret = request_irq(irq, msm_irq, 0, dev->driver->name, dev);
	if (ret)
		return ret;

	kms->irq_requested = true;

	ret = msm_irq_postinstall(dev);
	if (ret) {
		free_irq(irq, dev);
		return ret;
	}

	return 0;
}

static void msm_irq_uninstall(struct drm_device *dev)
{
	struct msm_drm_private *priv = dev->dev_private;
	struct msm_kms *kms = priv->kms;

	kms->funcs->irq_uninstall(kms);
	if (kms->irq_requested)
		free_irq(kms->irq, dev);
}

struct msm_vblank_work {
	struct work_struct work;
	struct drm_crtc *crtc;
	bool enable;
	struct msm_drm_private *priv;
};

static void vblank_ctrl_worker(struct work_struct *work)
{
	struct msm_vblank_work *vbl_work = container_of(work,
						struct msm_vblank_work, work);
	struct msm_drm_private *priv = vbl_work->priv;
	struct msm_kms *kms = priv->kms;

	if (vbl_work->enable)
		kms->funcs->enable_vblank(kms, vbl_work->crtc);
	else
		kms->funcs->disable_vblank(kms,	vbl_work->crtc);

	kfree(vbl_work);
}

static int vblank_ctrl_queue_work(struct msm_drm_private *priv,
				  struct drm_crtc *crtc, bool enable)
{
	struct msm_vblank_work *vbl_work;

	vbl_work = kzalloc_obj(*vbl_work, GFP_ATOMIC);
	if (!vbl_work)
		return -ENOMEM;

	INIT_WORK(&vbl_work->work, vblank_ctrl_worker);

	vbl_work->crtc = crtc;
	vbl_work->enable = enable;
	vbl_work->priv = priv;

	queue_work(priv->kms->wq, &vbl_work->work);

	return 0;
}

int msm_crtc_enable_vblank(struct drm_crtc *crtc)
{
	struct drm_device *dev = crtc->dev;
	struct msm_drm_private *priv = dev->dev_private;
	struct msm_kms *kms = priv->kms;
	if (!kms)
		return -ENXIO;
	drm_dbg_vbl(dev, "crtc=%u\n", crtc->base.id);
	return vblank_ctrl_queue_work(priv, crtc, true);
}

void msm_crtc_disable_vblank(struct drm_crtc *crtc)
{
	struct drm_device *dev = crtc->dev;
	struct msm_drm_private *priv = dev->dev_private;
	struct msm_kms *kms = priv->kms;
	if (!kms)
		return;
	drm_dbg_vbl(dev, "crtc=%u\n", crtc->base.id);
	vblank_ctrl_queue_work(priv, crtc, false);
}

static int msm_kms_fault_handler(void *arg, unsigned long iova, int flags, void *data)
{
	struct msm_kms *kms = arg;

	if (atomic_read(&kms->fault_snapshot_capture) == 0) {
		msm_disp_snapshot_state(kms->dev);
		atomic_inc(&kms->fault_snapshot_capture);
	}

	return -ENOSYS;
}

struct drm_gpuvm *msm_kms_init_vm(struct drm_device *dev, struct device *mdss_dev)
{
	struct drm_gpuvm *vm;
	struct msm_mmu *mmu;
	struct device *mdp_dev = dev->dev;
	struct msm_drm_private *priv = dev->dev_private;
	struct msm_kms *kms = priv->kms;
	struct device *iommu_dev;

	/*
	 * IOMMUs can be a part of MDSS device tree binding, or the
	 * MDP/DPU device.
	 */
	if (device_iommu_mapped(mdp_dev))
		iommu_dev = mdp_dev;
	else if (mdss_dev && device_iommu_mapped(mdss_dev))
		iommu_dev = mdss_dev;
	else {
		drm_info(dev, "no IOMMU, bailing out\n");
		return ERR_PTR(-ENODEV);
	}

	mmu = msm_iommu_disp_new(iommu_dev, 0);
	if (IS_ERR(mmu))
		return ERR_CAST(mmu);

	vm = msm_gem_vm_create(dev, mmu, "mdp_kms",
			       0x1000, 0x100000000 - 0x1000, true);
	if (IS_ERR(vm)) {
		dev_err(mdp_dev, "vm create, error %pe\n", vm);
		mmu->funcs->destroy(mmu);
		return vm;
	}

	msm_mmu_set_fault_handler(to_msm_vm(vm)->mmu, kms, msm_kms_fault_handler);

	return vm;
}

void msm_drm_kms_unregister(struct device *dev)
{
	struct platform_device *pdev = to_platform_device(dev);
	struct msm_drm_private *priv = platform_get_drvdata(pdev);
	struct drm_device *ddev = priv->dev;

	drm_atomic_helper_shutdown(ddev);
}

void msm_drm_kms_uninit(struct device *dev)
{
	struct platform_device *pdev = to_platform_device(dev);
	struct msm_drm_private *priv = platform_get_drvdata(pdev);
	struct drm_device *ddev = priv->dev;
	struct msm_kms *kms = priv->kms;
	int i;

	BUG_ON(!kms);

	/* We must cancel and cleanup any pending vblank enable/disable
	 * work before msm_irq_uninstall() to avoid work re-enabling an
	 * irq after uninstall has disabled it.
	 */

	flush_workqueue(kms->wq);

	/* clean up event worker threads */
	for (i = 0; i < MAX_CRTCS; i++) {
		if (kms->event_thread[i].worker)
			kthread_destroy_worker(kms->event_thread[i].worker);
	}

	drm_kms_helper_poll_fini(ddev);

	msm_disp_snapshot_destroy(ddev);

	pm_runtime_get_sync(dev);
	msm_irq_uninstall(ddev);
	pm_runtime_put_sync(dev);

	if (kms && kms->funcs)
		kms->funcs->destroy(kms);
}

int msm_drm_kms_init(struct device *dev, const struct drm_driver *drv)
{
	struct msm_drm_private *priv = dev_get_drvdata(dev);
	struct drm_device *ddev = priv->dev;
	struct msm_kms *kms = priv->kms;
	struct drm_crtc *crtc;
	int ret;

	/* the fw fb could be anywhere in memory */
	ret = aperture_remove_all_conflicting_devices(drv->name);
	if (ret)
		return ret;

	ret = msm_disp_snapshot_init(ddev);
	if (ret) {
		DRM_DEV_ERROR(dev, "msm_disp_snapshot_init failed ret = %d\n", ret);
		return ret;
	}

	ret = priv->kms_init(ddev);
	if (ret) {
		DRM_DEV_ERROR(dev, "failed to load kms\n");
		goto err_msm_uninit;
	}

	/* Enable normalization of plane zpos */
	ddev->mode_config.normalize_zpos = true;

	ddev->mode_config.funcs = &mode_config_funcs;
	ddev->mode_config.helper_private = &mode_config_helper_funcs;

	kms->dev = ddev;
	ret = kms->funcs->hw_init(kms);
	if (ret) {
		DRM_DEV_ERROR(dev, "kms hw init failed: %d\n", ret);
		goto err_msm_uninit;
	}

	drm_helper_move_panel_connectors_to_head(ddev);

	drm_for_each_crtc(crtc, ddev) {
		struct msm_drm_thread *ev_thread;

		/* initialize event thread */
		ev_thread = &kms->event_thread[drm_crtc_index(crtc)];
		ev_thread->dev = ddev;
		ev_thread->worker = kthread_run_worker(0, "crtc_event:%d", crtc->base.id);
		if (IS_ERR(ev_thread->worker)) {
			ret = PTR_ERR(ev_thread->worker);
			DRM_DEV_ERROR(dev, "failed to create crtc_event kthread\n");
			ev_thread->worker = NULL;
			goto err_msm_uninit;
		}

		sched_set_fifo(ev_thread->worker->task);
	}

	ret = drm_vblank_init(ddev, ddev->mode_config.num_crtc);
	if (ret < 0) {
		DRM_DEV_ERROR(dev, "failed to initialize vblank\n");
		goto err_msm_uninit;
	}

	pm_runtime_get_sync(dev);
	ret = msm_irq_install(ddev, kms->irq);
	pm_runtime_put_sync(dev);
	if (ret < 0) {
		DRM_DEV_ERROR(dev, "failed to install IRQ handler\n");
		goto err_msm_uninit;
	}

	drm_mode_config_reset(ddev);

	return 0;

err_msm_uninit:
	return ret;
}

/*
 * ArmDeck/Odin3：系统 suspend 前先提交一次“唤醒帧”（重复提交当前状态）。
 * ArmDeck/Odin3: Before system suspend, commit a "wake frame" once (re-commit the current state).
 *
 * 实测：如果显示已经空闲一段时间（无新帧），mdp_hf_qtb（SID 0x800 的 QTB）
 * Observed: if the display has been idle for a while (no new frames), mdp_hf_qtb (QTB for SID 0x800)
 * 在 suspend 前就已掉电（TBU_PWR_STATUS bit2=0），resume 后显示首帧读会
 * already powered down before suspend (TBU_PWR_STATUS bit2=0), and the first display read after resume
 * 永久卡住（VBIF XIN1 持续 busy，无 SMMU fault）；如果 suspend 前刚有显示
 * hangs permanently (VBIF XIN1 stays busy, no SMMU fault); if display
 * 取数（TBU bit2=1），resume 正常。在真正 disable 显示之前让 DPU 再取一帧，
 * fetch happened just before suspend (TBU bit2=1), resume is normal. Fetch one more frame via DPU before fully disabling
 * 确保 QTB 处于上电状态。
 * the display to ensure QTB stays powered.
 */
static void armdeck_pre_suspend_frame_commit(struct drm_device *ddev)
{
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_commit *st;
	int ret;

	if (!ddev || !armdeck_is_odin3())
		return;

	DRM_MODESET_LOCK_ALL_BEGIN(ddev, ctx, 0, ret);

	st = drm_atomic_helper_duplicate_state(ddev, &ctx);
	if (IS_ERR(st)) {
		ret = PTR_ERR(st);
	} else {
		ret = drm_atomic_helper_commit_duplicated_state(st, &ctx);
		drm_atomic_commit_put(st);
	}

	DRM_MODESET_LOCK_ALL_END(ddev, ctx, ret);
	if (ret)
		pr_err("pre-suspend wake frame commit failed: %d\n", ret);
}

static bool armdeck_is_odin3(void)
{
	static int odin3 = -1;

	if (odin3 < 0)
		odin3 = of_machine_is_compatible("ayn,odin3");
	return odin3 > 0;
}

static bool armdeck_state_disables_active_crtc(struct drm_atomic_commit *state)
{
	struct drm_crtc_state *old_cs, *new_cs;
	struct drm_crtc *crtc;
	int i;

	for_each_oldnew_crtc_in_state(state, crtc, old_cs, new_cs, i) {
		if (old_cs && new_cs && old_cs->enable && old_cs->active &&
		    (!new_cs->enable || !new_cs->active))
			return true;
	}
	return false;
}

static void armdeck_refresh_state_old_ptrs(struct drm_atomic_commit *state)
{
	struct drm_connector_state *new_conn_state;
	struct drm_connector *connector;
	struct drm_colorop_state *new_colorop_state;
	struct drm_colorop *colorop;
	struct drm_crtc_state *new_crtc_state;
	struct drm_crtc *crtc;
	struct drm_plane_state *new_plane_state;
	struct drm_plane *plane;
	int i;

	for_each_new_colorop_in_state(state, colorop, new_colorop_state, i)
		state->colorops[i].old_state = colorop->state;
	for_each_new_plane_in_state(state, plane, new_plane_state, i)
		state->planes[i].old_state = plane->state;
	for_each_new_crtc_in_state(state, crtc, new_crtc_state, i)
		state->crtcs[i].old_state = crtc->state;
	for_each_new_connector_in_state(state, connector, new_conn_state, i)
		state->connectors[i].old_state = connector->state;
	for (i = 0; i < state->num_private_objs; i++) {
		if (state->private_objs[i].ptr)
			state->private_objs[i].old_state =
				state->private_objs[i].ptr->state;
	}
}

static void armdeck_pre_disable_frame_commit(struct drm_device *ddev,
					     struct drm_atomic_commit *state)
{
	struct drm_atomic_commit *st;
	bool deep = pm_suspend_target_state == PM_SUSPEND_MEM;
	int ret;

	if (!state->acquire_ctx)
		return;

	/*
	 * deep：pm_prepare 里刚提交过 pre_suspend_frame 唤醒帧（且在它之前
	 * deep: pm_prepare just committed the pre_suspend_frame wake frame (and before it
	 * 已提前挂起 DRM client/poll），这里不要再重复提交一次唤醒帧。
	 * DRM clients/polling were already suspended early), so do not commit another wake frame here.
	 * 第二次 commit 会让 kick -> MDSS runtime suspend 拉长到约 20ms，
	 * A second commit stretches kick -> MDSS runtime suspend to about 20ms,
	 * 在 Steam/gamescope 会话下超过 QTB 空闲窗口导致 TBU 提前掉电。
	 * exceeding the QTB idle window in Steam/gamescope sessions and causing early TBU power-down.
	 * 直接进入原 disable commit：panel disable -> encoder 等 PP done ->
	 * Go directly to the original disable commit: panel disable -> encoder waits for PP done ->
	 * deep DCS sleep-in -> DSI off -> MDSS runtime suspend。
	 * s2idle 及运行期 DPMS 保持原路径不变。
	 * s2idle and runtime DPMS keep the original path unchanged.
	 */
	if (deep)
		return;

	st = drm_atomic_helper_duplicate_state(ddev, state->acquire_ctx);
	if (IS_ERR(st)) {
		ret = PTR_ERR(st);
		pr_err("pre-disable wake frame duplicate failed: %d\n", ret);
		return;
	}

	ret = drm_atomic_helper_commit_duplicated_state(st, state->acquire_ctx);
	drm_atomic_commit_put(st);
	/*
	 * 最后一帧已提交；紧接着让面板提前下发 display-off + sleep-in，
	 * The last frame has been committed; immediately let the panel send display-off + sleep-in early,
	 * 使 disable commit 只剩 DSI/encoder 关闭，缩短到 MDSS runtime
	 * leaving only DSI/encoder shutdown in the disable commit, shortening the gap to MDSS runtime
	 * suspend 的间隔，保证 mdp_hf_qtb 在显示域掉电时仍保持上电。
	 * suspend and keeping mdp_hf_qtb powered while the display domain powers down.
	 */
	armdeck_panel_early_screen_off();
	if (ret) {
		pr_err("pre-disable wake frame commit failed: %d\n", ret);
		return;
	}

	/*
	 * 唤醒帧提交已经把各对象的 current state 换成了新的副本；原关屏提交
	 * The wake frame commit replaced each object's current state with a new copy; the old_state
	 * 里的 old_state 指针仍指向唤醒帧之前的旧状态，必须在 swap_state
	 * pointers in the original screen-off commit still point to the old state before the wake frame and must be refreshed
	 * 前刷新，否则会触发 WARN_ON(obj->state != old_state) 并使用错误
	 * before swap_state, otherwise WARN_ON(obj->state != old_state) triggers and the wrong
	 * 的旧状态。
	 * old state is used.
	 */
	armdeck_refresh_state_old_ptrs(state);
}

/*
 * ArmDeck/Odin3：拦截会关闭活动 CRTC 的原子提交，先同步提交一次当前显示
 * ArmDeck/Odin3: Intercept atomic commits that would disable an active CRTC; first synchronously commit a wake frame
 * 状态的唤醒帧，再执行原本的关屏提交。嵌套的 duplicated commit 直接放行。
 * of the current display state, then run the original screen-off commit. Nested duplicated commits pass straight through.
 */
static int armdeck_atomic_commit(struct drm_device *dev,
				 struct drm_atomic_commit *state,
				 bool nonblock)
{
	static bool in_wake_frame;
	struct msm_drm_private *priv = dev->dev_private;
	bool disables = armdeck_state_disables_active_crtc(state);

	if (!in_wake_frame && armdeck_is_odin3() && state->acquire_ctx &&
	    !state->duplicated && priv && priv->kms && disables) {
		in_wake_frame = true;
		armdeck_pre_disable_frame_commit(dev, state);
		in_wake_frame = false;
	}

	return drm_atomic_helper_commit(dev, state, nonblock);
}

/*
 * ArmDeck/Odin3：s2idle resume 时强制把恢复的 CRTC 状态标成 mode_changed。
 * ArmDeck/Odin3: Force the restored CRTC states to mode_changed on s2idle resume.
 *
 * suspend 时显示硬件（MDSS/DSI/面板）整体掉电，面板的上电初始化序列
 * During suspend the display hardware (MDSS/DSI/panel) loses power entirely, and the panel's power-on init sequence
 * (drm_panel_prepare/enable) 只在完整 modeset 路径里被调用；恢复时
 * (drm_panel_prepare/enable) is only called on the full modeset path; on resume
 * drm_atomic_helper_commit_duplicated_state() 原样提交保存的状态，
 * drm_atomic_helper_commit_duplicated_state() commits the saved state as-is,
 * SW 侧 CRTC 仍是 active/enabled，会跳过整条 modeset 路径导致黑屏。
 * while the SW-side CRTC is still active/enabled, skipping the entire modeset path and causing a black screen.
 * 置 mode_changed 后 disable_outputs() 因 old_crtc_state 是 inactive 会直接
 * After setting mode_changed, disable_outputs() skips directly because old_crtc_state is inactive,
 * 跳过，随后执行 encoder atomic_mode_set、plane 更新、CRTC/encoder enable
 * then encoder atomic_mode_set, plane update, CRTC/encoder enable
 * 以及桥链 pre_enable/enable，面板就能正常重新点亮。
 * and bridge chain pre_enable/enable run, so the panel can light up again normally.
 */
static void armdeck_force_modeset_on_resume(struct drm_device *ddev)
{
	struct drm_atomic_commit *st = ddev->mode_config.suspend_state;
	struct drm_crtc_state *cs;
	struct drm_crtc *crtc;
	int i;

	if (!st)
		return;

	for_each_new_crtc_in_state(st, crtc, cs, i) {
		if (cs->enable && cs->active)
			cs->mode_changed = true;
	}
}

int msm_kms_pm_prepare(struct device *dev)
{
	struct msm_drm_private *priv = dev_get_drvdata(dev);
	struct drm_device *ddev = priv ? priv->dev : NULL;
	bool deep = armdeck_is_odin3() && pm_suspend_target_state == PM_SUSPEND_MEM;
	int ret;

	if (!priv || !priv->kms)
		return 0;

	/*
	 * deep：先完成 DRM client（fbdev）挂起和 polling 停止，再提交
	 * deep: First complete DRM client (fbdev) suspend and stop polling, then commit
	 * pre_suspend_frame。这样 helper_suspend 里的 client 挂起变为
	 * pre_suspend_frame. This makes client suspend in helper_suspend a
	 * no-op，唤醒帧提交与真正的 disable commit 紧邻，避免中间出现
	 * no-op, and the wake frame commit is adjacent to the real disable commit, avoiding
	 * 不确定延迟，让 QTB 保持上电直到 MDSS runtime suspend 完成。
	 * variable delay in between and keeping QTB powered until MDSS runtime suspend completes.
	 */
	if (deep) {
		if (ddev->mode_config.poll_enabled)
			drm_kms_helper_poll_disable(ddev);
		drm_client_dev_suspend(ddev);
	}
	armdeck_pre_suspend_frame_commit(ddev);

	priv->kms->system_suspend = true;
	ret = drm_mode_config_helper_suspend(ddev);
	if (ret)
		return ret;

	/*
	 * ArmDeck：让 MDSS 在系统 suspend 前真正 runtime-suspend（显示域掉电）。
	 * ArmDeck: Make MDSS truly runtime-suspend before system suspend (display domain powers down).
	 * 父设备引用是异步释放的，等一拍再强制挂起。
	 * The parent device reference is released asynchronously; wait a moment, then force suspend.
	 *
	 * 实测：去掉这段后 s2idle 会直接睡死（唤不醒），所以必须保留。
	 * Observed: removing this makes s2idle hang completely (unable to wake), so it must be kept.
	 */
	if (armdeck_is_odin3()) {
		pm_runtime_put_sync(dev);
		pm_runtime_get_noresume(dev);
		/*
		 * ArmDeck：不要在唤醒帧和 MDSS 掉电之间插入固定 msleep，
		 * ArmDeck: Do not insert a fixed msleep between the wake frame and MDSS power-down,
		 * 否则空闲 QTB 可能在 MDSS/GDSC collapse 前再次掉电。
		 * otherwise an idle QTB may power down again before MDSS/GDSC collapse.
		 * 这里直接同步挂起父设备 MDSS。
		 * Suspend the parent MDSS device synchronously here.
		 */
		if (!pm_runtime_status_suspended(dev->parent)) {
			int u = atomic_read(&dev->parent->power.usage_count);

			while (u-- > 0)
				pm_runtime_put_sync(dev->parent);
			if (!pm_runtime_status_suspended(dev->parent))
				pm_runtime_suspend(dev->parent);
		}
		/*
		 * 让面板提前关屏后的延迟断电在进入 suspend 前完成，
		 * Let the delayed power-off after early panel screen-off complete before entering suspend,
		 * 避免延迟工作拖到 resume 阶段干扰面板重新上电。
		 * to avoid delayed work slipping into resume and interfering with panel power-up.
		 */
		armdeck_panel_flush_early_poweroff();
	}

	return 0;
}

void msm_kms_pm_complete(struct device *dev)
{
	struct msm_drm_private *priv = dev_get_drvdata(dev);
	struct drm_device *ddev = priv ? priv->dev : NULL;

	if (!priv || !priv->kms)
		return;

	/*
	 * ArmDeck：与 vendor sde_kms_pm_resume() 一致 —— 恢复前先
	 * ArmDeck: Match vendor sde_kms_pm_resume() -- before resuming,
	 * drm_mode_config_reset()，随后的 restore commit 会把硬件完整重编程。
	 * call drm_mode_config_reset(); the following restore commit reprograms the hardware completely.
	 */
	if (ddev->mode_config.suspend_state && armdeck_is_odin3())
		drm_mode_config_reset(ddev);

	if (armdeck_is_odin3())
		armdeck_force_modeset_on_resume(ddev);

	drm_mode_config_helper_resume(ddev);
	priv->kms->system_suspend = false;
}

void msm_kms_shutdown(struct platform_device *pdev)
{
	struct msm_drm_private *priv = platform_get_drvdata(pdev);
	struct drm_device *drm = priv ? priv->dev : NULL;

	/*
	 * Shutdown the hw if we're far enough along where things might be on.
	 * If we run this too early, we'll end up panicking in any variety of
	 * places. Since we don't register the drm device until late in
	 * msm_drm_init, drm_dev->registered is used as an indicator that the
	 * shutdown will be successful.
	 */
	if (drm && drm->registered && priv->kms)
		drm_atomic_helper_shutdown(drm);
}

void msm_drm_kms_post_init(struct device *dev)
{
	struct platform_device *pdev = to_platform_device(dev);
	struct msm_drm_private *priv = platform_get_drvdata(pdev);
	struct drm_device *ddev = priv->dev;

	drm_kms_helper_poll_init(ddev);
	drm_client_setup(ddev, NULL);
}
