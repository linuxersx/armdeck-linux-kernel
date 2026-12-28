// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2026 ArmDeck
/*
 * Chipone ICNA35XX Driver IC panels driver
 *
 * Copyright (c) 2025 Teguh Sobirin <teguh@sobir.in>
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include <video/mipi_display.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_of.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>

struct panel_info {
	struct drm_panel panel;
	struct drm_connector *connector;
	struct mipi_dsi_device *dsi;
	struct panel_desc *desc;
	enum drm_panel_orientation orientation;

	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data *supplies;
	/* Serialises enabled with the backlight and frame length writes */
	struct mutex lock;
	bool enabled;
	int vrefresh;
	u16 frame_len_120;
	u16 frame_len_60;

	struct drm_crtc *crtc;
	struct delayed_work trim_work;
	struct delayed_work poweroff_work;
	bool early_slept;
};

static struct panel_info *armdeck_odin3_pinfo;

void armdeck_panel_early_screen_off(void);
bool armdeck_panel_early_slept(void);
void armdeck_panel_flush_early_poweroff(void);

struct panel_desc {
	unsigned int width_mm;
	unsigned int height_mm;

	unsigned int bpc;
	unsigned int lanes;
	unsigned long mode_flags;
	enum mipi_dsi_pixel_format format;

	const struct drm_display_mode *modes;
	unsigned int num_modes;
	int (*init_sequence)(struct panel_info *pinfo);

	struct drm_dsc_config dsc;

	u16 frame_len_120;
	u16 frame_len_60;
};

static const struct regulator_bulk_data panel_supplies[] = {
	/* vendor DTBO 顺序：vddio -> vdd -> vci -> tvdd(disp) -> blvdd */
	/* vendor DTBO order: vddio -> vdd -> vci -> tvdd(disp) -> blvdd */
	{ .supply = "vddio" },
	{ .supply = "vdd" },
	{ .supply = "vci" },
	{ .supply = "disp" },
	{ .supply = "blvdd" },
};

/*
 * ArmDeck：Odin3 上必须关闭 trim（运行中 DCS 与帧通路共用 FIFO），
 * ArmDeck: On Odin3, trim must be disabled (runtime DCS shares FIFO with the frame path),
 * 其他机型保持默认行为。结果缓存一次。
 * other models keep default behavior. Result is cached once.
 */
static bool armdeck_is_odin3(void)
{
	static int odin3 = -1;

	if (odin3 < 0)
		odin3 = of_machine_is_compatible("ayn,odin3");
	return odin3 > 0;
}

static inline struct panel_info *to_panel_info(struct drm_panel *panel)
{
	return container_of(panel, struct panel_info, panel);
}

static int icna3512_init_sequence(struct panel_info *pinfo)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = pinfo->dsi };
	struct drm_dsc_picture_parameter_set pps;

	pinfo->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x9C, 0xA5, 0xA5);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xFD, 0x5A, 0x5A);

	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x53, 0xE0);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x35, 0x00);

	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);

	mipi_dsi_msleep(&dsi_ctx, 120);

	/* ICNA35XX 需要显式打开 DCS TE，否则 DPU tearcheck 等不到 TE 沿。 */
	/* ICNA35XX needs DCS TE explicitly enabled, otherwise DPU tearcheck never sees a TE edge. */
	mipi_dsi_dcs_set_tear_on_multi(&dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);

	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x9F, 0x0F);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xCE, 0x22);

	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x9F, 0x01);

	/* 165 hz */
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x48, 0x20);

	drm_dsc_pps_payload_pack(&pps, &pinfo->desc->dsc);
	mipi_dsi_picture_parameter_set_multi(&dsi_ctx, &pps);

	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	/* vendor on-command 末尾有 0x78=120ms 延时。 */
	/* vendor on-command has a 0x78=120ms delay at the end. */
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

/*
 * vendor dtbo（icna3520 节点）里 0x9F=0x00 页的 0xB3 是一条 15 字节的表，
 * In vendor dtbo (icna3520 node), 0xB3 in page 0x9F=0x00 is a 15-byte table
 * 同时带 120Hz 和 60Hz 两个帧长，实际生效哪个由 0x48 选择。
 * containing both 120Hz and 60Hz frame lengths; 0x48 selects which one takes effect.
 * 下面按 vendor 的字节逐位对齐，只把两处帧长留成占位。
 * Below is aligned byte-for-byte with vendor, leaving only the two frame lengths as placeholders.
 */
static const u8 icna3520_b3_template[] = {
	0xB3, 0x00, 0xD8, 0x00, 0x1C,
	0x00, 0x00,			/* 120Hz 帧长（大端） */
	/* 120Hz frame length (big endian) */
	0x00, 0x00, 0xDB, 0x00, 0x1C,
	0x00, 0x00,			/* 60Hz 帧长（大端） */
	/* 60Hz frame length (big endian) */
	0x00,
};

/*
 * vendor dtbo 的 on-command 把 DSC PPS 拆成 0x9F=0x01 页的 C0..C3，
 * vendor dtbo's on-command splits DSC PPS into page 0x9F=0x01 C0..C3,
 * 而不是用 0x9F 直接发 128 字节 PPS（0x9F 在这块屏上是页选择）。
 * instead of sending 128-byte PPS directly via 0x9F (0x9F is page select on this panel).
 */
static const u8 icna3520_dsc_c0[] = {
	0xC0, 0x1A, 0x71,
};

static const u8 icna3520_dsc_c1[] = {
	0xC1, 0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x07, 0x80, 0x04, 0x38,
	0x00, 0x0C, 0x02, 0x1C, 0x02, 0x1C, 0x02, 0x00, 0x02, 0x0E, 0x00,
	0x20, 0x01, 0x1F, 0x00, 0x07, 0x00, 0x0C, 0x08, 0xBB, 0x08, 0x7A,
};

static const u8 icna3520_dsc_c2[] = {
	0xC2, 0x18, 0x00, 0x10, 0xF0, 0x03, 0x0C, 0x20, 0x00, 0x06, 0x0B,
	0x0B, 0x33, 0x0E, 0x1C, 0x2A, 0x38, 0x46, 0x54, 0x62, 0x69, 0x70,
	0x77, 0x79, 0x7B, 0x7D, 0x7E, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40,
};

static const u8 icna3520_dsc_c3[] = {
	0xC3, 0x09, 0xBE, 0x19, 0xFC, 0x19, 0xFA, 0x19, 0xF8, 0x1A, 0x38,
	0x1A, 0x78, 0x1A, 0xB6, 0x2A, 0xF6, 0x2B, 0x34, 0x2B, 0x74, 0x3B,
	0x74, 0x6B, 0xF4,
};

static void icna3520_b3_payload(u8 *buf, const struct panel_info *pinfo)
{
	memcpy(buf, icna3520_b3_template, sizeof(icna3520_b3_template));
	buf[5] = pinfo->frame_len_120 >> 8;
	buf[6] = pinfo->frame_len_120 & 0xff;
	buf[12] = pinfo->frame_len_60 >> 8;
	buf[13] = pinfo->frame_len_60 & 0xff;
}

static void icna3520_set_frame_len(struct mipi_dsi_multi_context *dsi_ctx,
				   struct panel_info *pinfo)
{
	u8 b3[sizeof(icna3520_b3_template)];

	mipi_dsi_dcs_write_var_seq_multi(dsi_ctx, 0x48,
					 pinfo->vrefresh == 120 ? 0x00 : 0x10);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x9F, 0x00);
	icna3520_b3_payload(b3, pinfo);
	mipi_dsi_dcs_write_buffer_multi(dsi_ctx, b3, sizeof(b3));
}

static int icna35xx_get_current_mode(struct panel_info *pinfo)
{
	struct drm_connector *connector = pinfo->connector;
	struct drm_crtc_state *crtc_state;
	int i;

	if (!connector || !connector->state || !connector->state->crtc)
		return 0;

	crtc_state = connector->state->crtc->state;
	for (i = 0; i < pinfo->desc->num_modes; i++) {
		if (drm_mode_match(&crtc_state->mode,
				   &pinfo->desc->modes[i],
				   DRM_MODE_MATCH_TIMINGS | DRM_MODE_MATCH_CLOCK))
			return i;
	}
	return 0;
}

/* Frame length limits at 60 and 120 Hz */
static const struct {
	u16 min;
	u16 max;
} icna3520_trim_range[] = {
	{ 0x770, 0x838 },
	{ 0x10, 0x80 },
};

/* These frame lengths wash the picture out: blacks turn grey */
static bool icna3520_bad_frame_len(bool fast, int frame_len)
{
	return (frame_len & (fast ? 0x3 : 0xf)) == 0x2;
}

/* Sends the frame length of the current rate; the caller holds the lock */
static int icna3520_send_frame_len(struct panel_info *pinfo)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = pinfo->dsi };

	pinfo->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	icna3520_set_frame_len(&dsi_ctx, pinfo);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x9F, 0x0D);
	pinfo->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return dsi_ctx.accum_err;
}

/*
 * A unit's refresh rate can differ from its mode, and drifts. After every
 * enable, measure the rate and if it is off, walk the frame length towards
 * the mode's rate and keep the closest value. The walk stops within a frame
 * of disable(), and the next enable at that rate carries on from there.
 */
#define ICNA3520_TRIM_OK_PPM	500	/* the old tool accepted up to 833 */
#define ICNA3520_TRIM_LINE_PPM	250	/* rate change per line, at least */
#define ICNA3520_TRIM_STEP	8	/* largest first step, halved at each crossing */
#define ICNA3520_TRIM_TRIES	16
#define ICNA3520_TRIM_WINDOW_MS	2000
#define ICNA3520_TRIM_SETTLE_MS	500

/* The vblank queue wakes every frame, so this also notices disable() */
static bool icna3520_trim_sleep(struct panel_info *pinfo, unsigned int ms)
{
	wait_event_timeout(*drm_crtc_vblank_waitqueue(pinfo->crtc),
			   !READ_ONCE(pinfo->enabled), msecs_to_jiffies(ms));

	return READ_ONCE(pinfo->enabled);
}

/*
 * DPU corrects vblank timestamps with a line counter whose command mode
 * behaviour is unverified, so time the wakeup on the next vblank instead.
 */
static int icna3520_trim_edge(struct panel_info *pinfo, u64 *count, u64 *ns)
{
	u64 c = drm_crtc_vblank_count(pinfo->crtc);

	if (!wait_event_timeout(*drm_crtc_vblank_waitqueue(pinfo->crtc),
				!READ_ONCE(pinfo->enabled) ||
				drm_crtc_vblank_count(pinfo->crtc) != c, HZ / 4))
		return -ETIMEDOUT;
	if (!READ_ONCE(pinfo->enabled))
		return -EINTR;

	*ns = ktime_get_raw_ns();
	*count = drm_crtc_vblank_count(pinfo->crtc);

	return 0;
}

/* Rate error against the mode in ppm, positive when the panel runs fast */
static int icna3520_trim_measure(struct panel_info *pinfo, int *err)
{
	u64 c0, c1, t0, t1, ppm;
	int ret;

	ret = icna3520_trim_edge(pinfo, &c0, &t0);
	if (ret)
		return ret;
	if (!icna3520_trim_sleep(pinfo, ICNA3520_TRIM_WINDOW_MS))
		return -EINTR;
	ret = icna3520_trim_edge(pinfo, &c1, &t1);
	if (ret)
		return ret;

	ppm = div64_u64((c1 - c0) * NSEC_PER_SEC * 1000000,
			(t1 - t0) * pinfo->vrefresh);
	/* More than 5% off means lost interrupts or a mode we don't know */
	if (ppm < 950000 || ppm > 1050000)
		return -ERANGE;

	*err = (int)ppm - 1000000;

	return 0;
}

/* Moves the frame length from @from to @to, unless someone else moved it */
static int icna3520_trim_set(struct panel_info *pinfo, u16 *frame_len,
			     int from, int to)
{
	guard(mutex)(&pinfo->lock);

	if (*frame_len != from)
		return -EBUSY;
	*frame_len = to;

	return pinfo->enabled ? icna3520_send_frame_len(pinfo) : 0;
}

static void icna3520_trim_work(struct work_struct *work)
{
	struct panel_info *pinfo = container_of(to_delayed_work(work),
						struct panel_info, trim_work);
	bool fast = pinfo->vrefresh == 120;
	u16 *frame_len = fast ? &pinfo->frame_len_120 : &pinfo->frame_len_60;
	int start = READ_ONCE(*frame_len), cur = start, best = start;
	int err0 = 0, best_err = 0, err, prev, step, i, ret;

	if (drm_crtc_vblank_get(pinfo->crtc))
		return;

	ret = icna3520_trim_measure(pinfo, &err0);
	if (ret || abs(err0) < ICNA3520_TRIM_OK_PPM) {
		dev_dbg(&pinfo->dsi->dev, "%d Hz: %#x: %d ppm, %d\n",
			pinfo->vrefresh, start, err0, ret);
		goto put;
	}

	err = best_err = err0;
	step = clamp(abs(err) / ICNA3520_TRIM_LINE_PPM, 1, ICNA3520_TRIM_STEP);
	if (err < 0)
		step = -step;

	for (i = 0; step && i < ICNA3520_TRIM_TRIES; i++) {
		int next = cur + step;

		if (icna3520_bad_frame_len(fast, next))
			next += step > 0 ? 1 : -1;
		if (next < icna3520_trim_range[fast].min ||
		    next > icna3520_trim_range[fast].max)
			break;

		ret = icna3520_trim_set(pinfo, frame_len, cur, next);
		if (ret)
			break;
		cur = next;

		prev = err;
		ret = icna3520_trim_sleep(pinfo, ICNA3520_TRIM_SETTLE_MS) ?
		      icna3520_trim_measure(pinfo, &err) : -EINTR;
		if (ret)
			break;
		dev_dbg(&pinfo->dsi->dev, "%d Hz: %#x: %d ppm\n",
			pinfo->vrefresh, cur, err);

		if (abs(err) < abs(best_err)) {
			best = cur;
			best_err = err;
		}

		if ((err > 0) != (prev > 0))
			step = -step / 2;	/* crossed the mode's rate: back, finer */
		else if (abs(err) >= abs(prev))
			break;			/* no effect: below the grain, or ignored */
	}

	/* Fails harmlessly if someone else wrote the frame length meanwhile */
	if (cur != best)
		icna3520_trim_set(pinfo, frame_len, cur, best);

	/* -EINTR: disabled, by a mode change or blanking */
	dev_info(&pinfo->dsi->dev, "%d Hz: frame length %#x -> %#x, %d -> %d ppm, %d\n",
		 pinfo->vrefresh, start, best, err0, best_err, ret);
put:
	drm_crtc_vblank_put(pinfo->crtc);
}

static int icna3520_init_sequence(struct panel_info *pinfo)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = pinfo->dsi };
	u8 b3[sizeof(icna3520_b3_template)];
	bool fast;

	pinfo->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	/*
	 * 下面逐字节对齐 vendor dtbo 的 qcom,mdss-dsi-on-command。
	 * Below matches vendor dtbo's qcom,mdss-dsi-on-command byte by byte.
	 * vendor 的每条命令都是 0x39(DCS long write)，所以这里改用 DCS 写；
	 * Every vendor command is 0x39 (DCS long write), so DCS writes are used here;
	 * 2 字节载荷会退化成 0x15(short write + param)，语义等价。
	 * a 2-byte payload degrades to 0x15 (short write + param), semantically equivalent.
	 */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9C, 0xA5, 0xA5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xFD, 0x5A, 0x5A);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0xE0);
	/* vendor 在 0x11 之前发一次无参数的 0x35（TE on）。 */
	/* vendor sends a parameterless 0x35 (TE on) once before 0x11. */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x35);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11);

	mipi_dsi_msleep(&dsi_ctx, 120);

	/* 按当前 DRM mode 选择 60/120Hz 帧长（0x9F=0x00 页的 0xB3）。 */
	/* Select 60/120Hz frame length based on current DRM mode (0xB3 in page 0x9F=0x00). */
	pinfo->vrefresh = drm_mode_vrefresh(
		&pinfo->desc->modes[icna35xx_get_current_mode(pinfo)]);
	fast = pinfo->vrefresh == 120;

	icna3520_b3_payload(b3, pinfo);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9F, 0x00);
	mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, b3, sizeof(b3));

	/* 0x9F=0x01 页：DSC 配置（PPS 在 C0..C3）。 */
	/* 0x9F=0x01 page: DSC configuration (PPS in C0..C3). */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9F, 0x01);
	mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, icna3520_dsc_c0,
					sizeof(icna3520_dsc_c0));
	mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, icna3520_dsc_c1,
					sizeof(icna3520_dsc_c1));
	mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, icna3520_dsc_c2,
					sizeof(icna3520_dsc_c2));
	mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, icna3520_dsc_c3,
					sizeof(icna3520_dsc_c3));

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB2, 0x00);

	/* 0x9F=0x0D 页。 */
	/* 0x9F=0x0D page. */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9F, 0x0D);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xB2, 0x24);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xFD, 0xA5, 0xA5);
	mipi_dsi_dcs_write_var_seq_multi(&dsi_ctx, 0x48, fast ? 0x00 : 0x10);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x29);
	/* vendor on-command 末尾有 0x78=120ms 延时。 */
	/* vendor on-command has a 0x78=120ms delay at the end. */
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

static const struct drm_display_mode odin2portal_modes[] = {
	{
		/* 165Hz */
		.clock = (1080 + 98 + 1 + 23) * (1920 + 20 + 1 + 15) * 165 / 1000,
		.hdisplay = 1080,
		.hsync_start = 1080 + 98,
		.hsync_end = 1080 + 98 + 1,
		.htotal = 1080 + 98 + 1 + 23,
		.vdisplay = 1920,
		.vsync_start = 1920 + 20,
		.vsync_end = 1920 + 20 + 1,
		.vtotal = 1920 + 20 + 1 + 15,
	}
};

static const struct drm_display_mode thor_top_modes[] = {
	{
		/* 120Hz */
		.clock = (1080 + 24 + 1 + 24) * (1920 + 28 + 1 + 28) * 120 / 1000,
		.hdisplay = 1080,
		.hsync_start = 1080 + 24,
		.hsync_end = 1080 + 24 + 1,
		.htotal = 1080 + 24 + 1 + 24,
		.vdisplay = 1920,
		.vsync_start = 1920 + 28,
		.vsync_end = 1920 + 28 + 1,
		.vtotal = 1920 + 28 + 1 + 28,
	},
	{
		/*
		 * 60Hz：像素时钟不变，靠 vtotal 展宽到 3955 行。
		 * 60Hz: pixel clock unchanged, stretched to 3955 lines via vtotal.
		 * 与面板内部 frame_len_60=2006 对应。
		 * Corresponds to panel-internal frame_len_60=2006.
		 */
		.clock = (1080 + 24 + 1 + 24) * (1920 + 2006 + 1 + 28) * 60 / 1000,
		.hdisplay = 1080,
		.hsync_start = 1080 + 24,
		.hsync_end = 1080 + 24 + 1,
		.htotal = 1080 + 24 + 1 + 24,
		.vdisplay = 1920,
		.vsync_start = 1920 + 2006,
		.vsync_end = 1920 + 2006 + 1,
		.vtotal = 1920 + 2006 + 1 + 28,
	}
};

static struct panel_desc odin2portal_desc = {
	.modes = odin2portal_modes,
	.num_modes = ARRAY_SIZE(odin2portal_modes),
	.width_mm = 160,
	.height_mm = 89,
	.bpc = 8,
	.lanes = 4,
	.format = MIPI_DSI_FMT_RGB888,
	.mode_flags = MIPI_DSI_MODE_NO_EOT_PACKET | MIPI_DSI_CLOCK_NON_CONTINUOUS |
			MIPI_DSI_MODE_LPM,
	.init_sequence = icna3512_init_sequence,
	.dsc = {
		.dsc_version_major = 0x1,
		.dsc_version_minor = 0x1,
		.slice_height = 20,
		.slice_width = 540,
		.slice_count = 2,
		.bits_per_component = 8,
		.bits_per_pixel = 8 << 4,
		.block_pred_enable = true,
	},
};

static struct panel_desc thor_top_desc = {
	.modes = thor_top_modes,
	.num_modes = ARRAY_SIZE(thor_top_modes),
	.width_mm = 136,
	.height_mm = 68,
	.bpc = 8,
	.lanes = 4,
	.format = MIPI_DSI_FMT_RGB888,
	.mode_flags =  MIPI_DSI_MODE_NO_EOT_PACKET | MIPI_DSI_CLOCK_NON_CONTINUOUS |
			MIPI_DSI_MODE_LPM,
	.init_sequence = icna3520_init_sequence,
	.frame_len_120 = 0x4C,
	.frame_len_60 = 0x7D6,
	.dsc = {
		.dsc_version_major = 0x1,
		.dsc_version_minor = 0x1,
		.slice_height = 12,
		.slice_width = 540,
		.slice_count = 2,
		.bits_per_component = 8,
		.bits_per_pixel = 8 << 4,
		.block_pred_enable = true,
	},
};

static void icna35xx_reset(struct panel_info *pinfo)
{
	gpiod_set_value_cansleep(pinfo->reset_gpio, 0);
	usleep_range(20000, 21000);
	gpiod_set_value_cansleep(pinfo->reset_gpio, 1);
	usleep_range(20000, 21000);
	gpiod_set_value_cansleep(pinfo->reset_gpio, 0);
	usleep_range(20000, 21000);
}

static void icna35xx_poweroff_work(struct work_struct *work)
{
	struct panel_info *pinfo = container_of(to_delayed_work(work),
						struct panel_info, poweroff_work);

	gpiod_set_value_cansleep(pinfo->reset_gpio, 1);
	msleep(20);
	regulator_bulk_disable(ARRAY_SIZE(panel_supplies), pinfo->supplies);
}

/*
 * ArmDeck/Odin3：下发面板 DCS display-off / sleep-in，并把 120ms 等待和
 * ArmDeck/Odin3: Send panel DCS display-off / sleep-in, and move the 120ms wait and
 * reset/断电放到 poweroff_work，使显示域在 QTB 上电态下完成 runtime suspend。
 * reset/power-off into poweroff_work so the display domain completes runtime suspend while QTB is powered.
 */
void armdeck_panel_early_screen_off(void)
{
	struct panel_info *pinfo = armdeck_odin3_pinfo;
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = pinfo ? pinfo->dsi : NULL };
	int ret;

	if (!pinfo || !armdeck_is_odin3())
		return;

	scoped_guard(mutex, &pinfo->lock) {
		if (pinfo->early_slept)
			return;
		pinfo->enabled = false;
	}

	cancel_delayed_work_sync(&pinfo->trim_work);

	guard(mutex)(&pinfo->lock);
	if (pinfo->early_slept)
		return;
	pinfo->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	ret = dsi_ctx.accum_err;
	if (ret == -ETIMEDOUT)
		dev_warn(&pinfo->dsi->dev,
			 "early screen off timed out, force slept state\n");
	pinfo->early_slept = true;
}
EXPORT_SYMBOL_GPL(armdeck_panel_early_screen_off);

bool armdeck_panel_early_slept(void)
{
	return armdeck_odin3_pinfo && armdeck_odin3_pinfo->early_slept;
}
EXPORT_SYMBOL_GPL(armdeck_panel_early_slept);

/*
 * ArmDeck/Odin3：系统 suspend 进入前，把 early_screen_off 排入的延迟断电
 * ArmDeck/Odin3: Before entering system suspend, run the delayed power-off scheduled by early_screen_off
 * 立刻执行完，避免 poweroff_work 拖到 resume 阶段再关闭面板电源。
 * to completion immediately, avoiding poweroff_work slipping into resume to turn off panel power.
 */
void armdeck_panel_flush_early_poweroff(void)
{
	struct panel_info *pinfo = armdeck_odin3_pinfo;

	if (!pinfo || !armdeck_is_odin3())
		return;
	if (pinfo->early_slept)
		flush_delayed_work(&pinfo->poweroff_work);
}
EXPORT_SYMBOL_GPL(armdeck_panel_flush_early_poweroff);

static int icna35xx_prepare(struct drm_panel *panel)
{
	struct panel_info *pinfo = to_panel_info(panel);
	int ret;

	if (armdeck_is_odin3()) {
		cancel_delayed_work_sync(&pinfo->poweroff_work);
		pinfo->early_slept = false;
	}

	ret = regulator_enable(pinfo->supplies[0].consumer);
	if (ret < 0) {
		dev_err(panel->dev, "failed to enable vddio: %d\n", ret);
		return ret;
	}

	/* vendor DTBO: vddio post-on-sleep = 20ms，然后才开 vdd/vci。 */
	/* vendor DTBO: vddio post-on-sleep = 20ms, then enable vdd/vci. */
	msleep(20);

	ret = regulator_bulk_enable(ARRAY_SIZE(panel_supplies) - 1,
				    &pinfo->supplies[1]);
	if (ret < 0) {
		dev_err(panel->dev, "failed to enable panel supplies: %d\n", ret);
		regulator_disable(pinfo->supplies[0].consumer);
		return ret;
	}

	/* tvdd/display 轨也有 post-on 20ms，再释放 reset。 */
	/* tvdd/display rail also has post-on 20ms, then release reset. */
	msleep(20);

	icna35xx_reset(pinfo);

	ret = pinfo->desc->init_sequence(pinfo);
	if (ret < 0) {
		regulator_bulk_disable(ARRAY_SIZE(panel_supplies) - 1,
				       &pinfo->supplies[1]);
		regulator_disable(pinfo->supplies[0].consumer);
		dev_err(panel->dev, "failed to initialize panel: %d\n", ret);
		return ret;
	}

	return 0;
}

static int icna35xx_disable(struct drm_panel *panel)
{
	struct panel_info *pinfo = to_panel_info(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = pinfo->dsi };

	scoped_guard(mutex, &pinfo->lock)
		pinfo->enabled = false;
	cancel_delayed_work_sync(&pinfo->trim_work);

	guard(mutex)(&pinfo->lock);

	/*
	 * ArmDeck/Odin3：这里的 DCS SET_OFF + sleep-in 一共要等 170ms，
	 * ArmDeck/Odin3: DCS SET_OFF + sleep-in here waits 170ms total,
	 * 会把刚在关屏前唤醒帧里上电的 mdp_hf_qtb 又等到掉电，随后 DPU
	 * which lets mdp_hf_qtb, just powered up by the pre-screen-off wake frame, power down again; then when the DPU
	 * encoder disable 时 TBU 处于掉电态，下次亮屏首帧取数就会永久卡住。
	 * encoder disables, TBU is powered down and the first frame fetch on next screen-on hangs permanently.
	 * 把 DCS 关屏序列挪到 unprepare：此时 encoder/DPU 已经先关掉，
	 * Move the DCS screen-off sequence to unprepare: encoder/DPU are already off first, and the
	 * DSI 控制器在 post_disable 前仍然上电，能正常把命令发给面板。
	 * DSI controller is still powered before post_disable, so it can send commands to the panel normally.
	 */
	if (armdeck_is_odin3())
		return 0;

	pinfo->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 50);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);

	/*
	 * ArmDeck：s2idle resume 失败后 DSI 命令 DMA 会卡死，此时关屏的 DCS
	 * ArmDeck: After s2idle resume failure, DSI command DMA hangs, so the screen-off DCS
	 * 命令必然超时。不能把 -110 传给 DRM，否则 drm_panel 的 enabled 状态
	 * commands will inevitably time out. Do not propagate -110 to DRM, otherwise drm_panel's enabled state
	 * 留在 true，随后的“复位+重试”里 drm_panel_enable() 会被跳过，背光
	 * stays true and the subsequent "reset+retry" skips drm_panel_enable(), so the backlight
	 * 永远不会重新打开。面板马上要重新初始化，这里的超时可以忽略。
	 * never turns back on. The panel is about to be re-initialized anyway, so the timeout here can be ignored.
	 */
	if (armdeck_is_odin3() && dsi_ctx.accum_err == -ETIMEDOUT) {
		dev_warn(&pinfo->dsi->dev,
			 "disable timed out, force disabled state\n");
		return 0;
	}

	return dsi_ctx.accum_err;
}

static int icna35xx_unprepare(struct drm_panel *panel)
{
	struct panel_info *pinfo = to_panel_info(panel);

	if (armdeck_is_odin3() && pinfo->early_slept) {
		queue_delayed_work(system_long_wq, &pinfo->poweroff_work,
				   msecs_to_jiffies(120));
		return 0;
	}

	if (armdeck_is_odin3()) {
		struct mipi_dsi_multi_context dsi_ctx = { .dsi = pinfo->dsi };

		guard(mutex)(&pinfo->lock);
		pinfo->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
		mipi_dsi_msleep(&dsi_ctx, 50);
		mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
		mipi_dsi_msleep(&dsi_ctx, 120);
		if (dsi_ctx.accum_err == -ETIMEDOUT)
			dev_warn(&pinfo->dsi->dev,
				 "unprepare disable timed out, force power off\n");
	}

	gpiod_set_value_cansleep(pinfo->reset_gpio, 1);
	/* 先保持 reset 一小段时间，再断电源，避免 panel 停在半初始化状态。 */
	/* Hold reset for a short while before cutting power, to avoid leaving the panel half-initialized. */
	msleep(20);
	regulator_bulk_disable(ARRAY_SIZE(panel_supplies), pinfo->supplies);

	return 0;
}

static int icna35xx_get_modes(struct drm_panel *panel,
			       struct drm_connector *connector)
{
	struct panel_info *pinfo = to_panel_info(panel);
	int i, count = 0;

	pinfo->connector = connector;

	/* 枚举全部模式（120Hz + 60Hz），第一个作为 preferred。 */
	/* Enumerate all modes (120Hz + 60Hz), first one is preferred. */
	for (i = 0; i < pinfo->desc->num_modes; i++) {
		struct drm_display_mode *mode;

		mode = drm_mode_duplicate(connector->dev,
					  &pinfo->desc->modes[i]);
		if (!mode)
			continue;
		drm_mode_set_name(mode);
		mode->type = DRM_MODE_TYPE_DRIVER;
		if (i == 0)
			mode->type |= DRM_MODE_TYPE_PREFERRED;
		drm_mode_probed_add(connector, mode);
		count++;
	}
	return count;
}

static enum drm_panel_orientation icna35xx_get_orientation(struct drm_panel *panel)
{
	struct panel_info *pinfo = to_panel_info(panel);

	return pinfo->orientation;
}

static int icna35xx_enable(struct drm_panel *panel)
{
	struct panel_info *pinfo = to_panel_info(panel);
	struct drm_connector *connector = pinfo->connector;

	scoped_guard(mutex, &pinfo->lock) {
		pinfo->enabled = true;

		/* Under VRR the rate follows the content, nothing to trim */
		if (!armdeck_is_odin3() &&
		    pinfo->desc->frame_len_120 && connector &&
		    connector->state->crtc &&
		    !connector->state->crtc->state->vrr_enabled) {
			pinfo->crtc = connector->state->crtc;
			/* Let the first frames out before touching the timing */
			queue_delayed_work(system_long_wq, &pinfo->trim_work, 2 * HZ);
		}
	}

	return 0;
}

static const struct drm_panel_funcs icna35xx_panel_funcs = {
	.disable = icna35xx_disable,
	.prepare = icna35xx_prepare,
	.enable = icna35xx_enable,
	.unprepare = icna35xx_unprepare,
	.get_modes = icna35xx_get_modes,
	.get_orientation = icna35xx_get_orientation,
};

static int icna35xx_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	struct panel_info *pinfo = mipi_dsi_get_drvdata(dsi);
	u16 brightness = backlight_get_brightness(bl);
	int ret;

	/*
	 * Only drive the DSI link while the panel is enabled and streaming.
	 * A brightness write that races panel bring-up or the first frame
	 * kickoff after a modeset wedges the DSI command engine. The level
	 * is cached by the backlight core and re-applied on enable().
	 */
	guard(mutex)(&pinfo->lock);
	if (!pinfo->enabled)
		return 0;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);

	/*
	 * ArmDeck：s2idle resume 后 DSI 的触发位可能卡住，第一条命令被吃掉。
	 * ArmDeck: After s2idle resume, the DSI trigger bit may be stuck and the first command gets eaten.
	 * dsi_cmd_dma_tx 在超时时已清掉 TRIG_DMA，这里隔一小段时间重发一次。
	 * dsi_cmd_dma_tx already cleared TRIG_DMA on timeout; resend once here after a short delay.
	 */
	if (armdeck_is_odin3() && ret == -ETIMEDOUT) {
		msleep(20);
		ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);
	}

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	/*
	 * ArmDeck：resume 失败后 DSI 命令 DMA 卡死时，背光的 DCS 写也会超时。
	 * ArmDeck: When DSI command DMA hangs after resume failure, backlight DCS writes also time out.
	 * 不能把这个错误传给 DRM——drm_panel_disable() 会因此提前返回、不调用
	 * Do not pass this error to DRM -- drm_panel_disable() would return early and skip the
	 * 面板的 disable()，状态机就卡在 enabled=true。亮度值由 backlight
	 * panel's disable(), leaving the state machine stuck at enabled=true. brightness is
	 * 核心缓存，复位成功后重新 enable 时会自动重写。
	 * cached by the backlight core and rewritten automatically on re-enable after successful reset.
	 */
	if (armdeck_is_odin3() && ret == -ETIMEDOUT) {
		dev_warn(&dsi->dev, "backlight write timed out, ignore\n");
		return 0;
	}

	return ret;
}

static int icna35xx_bl_get_brightness(struct backlight_device *bl)
{
	return backlight_get_brightness(bl);
}

static const struct backlight_ops icna35xx_bl_ops = {
	.update_status = icna35xx_bl_update_status,
	.get_brightness = icna35xx_bl_get_brightness,
};

static struct backlight_device *icna35xx_create_backlight(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 3413,
		.max_brightness = 3413,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, dsi,
					      &icna35xx_bl_ops, &props);
}

static ssize_t icna3520_frame_len_store(struct device *dev, u16 *frame_len,
					int vrefresh, u16 min, u16 max,
					const char *buf, size_t count)
{
	struct panel_info *pinfo = dev_get_drvdata(dev);
	u16 val;
	int ret;

	ret = kstrtou16(buf, 0, &val);
	if (ret)
		return ret;

	if (val < min || val > max || icna3520_bad_frame_len(vrefresh == 120, val))
		return -EINVAL;

	guard(mutex)(&pinfo->lock);
	*frame_len = val;

	if (!pinfo->enabled || pinfo->vrefresh != vrefresh)
		return count;

	ret = icna3520_send_frame_len(pinfo);

	return ret ?: count;
}

static ssize_t frame_len_120_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct panel_info *pinfo = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", pinfo->frame_len_120);
}

static ssize_t frame_len_120_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct panel_info *pinfo = dev_get_drvdata(dev);

	return icna3520_frame_len_store(dev, &pinfo->frame_len_120, 120,
					icna3520_trim_range[1].min,
					icna3520_trim_range[1].max, buf, count);
}
static DEVICE_ATTR_RW(frame_len_120);

static ssize_t frame_len_60_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct panel_info *pinfo = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", pinfo->frame_len_60);
}

static ssize_t frame_len_60_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct panel_info *pinfo = dev_get_drvdata(dev);

	return icna3520_frame_len_store(dev, &pinfo->frame_len_60, 60,
					icna3520_trim_range[0].min,
					icna3520_trim_range[0].max, buf, count);
}
static DEVICE_ATTR_RW(frame_len_60);

static struct attribute *icna3520_attrs[] = {
	&dev_attr_frame_len_120.attr,
	&dev_attr_frame_len_60.attr,
	NULL
};

static const struct attribute_group icna3520_group = {
	.attrs = icna3520_attrs,
};

static int icna35xx_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct panel_info *pinfo;
	int ret;

	pinfo = devm_drm_panel_alloc(dev, __typeof(*pinfo), panel,
				     &icna35xx_panel_funcs,
				     DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(pinfo))
		return PTR_ERR(pinfo);

	ret = devm_mutex_init(dev, &pinfo->lock);
	if (ret)
		return ret;

	ret = devm_delayed_work_autocancel(dev, &pinfo->trim_work, icna3520_trim_work);
	if (ret)
		return ret;

	ret = devm_delayed_work_autocancel(dev, &pinfo->poweroff_work,
					   icna35xx_poweroff_work);
	if (ret)
		return ret;
	if (armdeck_is_odin3())
		armdeck_odin3_pinfo = pinfo;

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(panel_supplies),
					    panel_supplies, &pinfo->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	pinfo->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(pinfo->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(pinfo->reset_gpio), "failed to get reset gpio\n");

	pinfo->desc = (struct panel_desc *)of_device_get_match_data(dev);
	if (!pinfo->desc)
		return -ENODEV;

	pinfo->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, pinfo);

	if (pinfo->desc->frame_len_120) {
		pinfo->frame_len_120 = pinfo->desc->frame_len_120;
		pinfo->frame_len_60 = pinfo->desc->frame_len_60;

		ret = devm_device_add_group(dev, &icna3520_group);
		if (ret)
			return ret;
	}

	ret = drm_of_get_panel_orientation(dev->of_node, &pinfo->orientation);
	if (ret < 0) {
		dev_err(dev, "%pOF: failed to get orientation %d\n", dev->of_node, ret);
		return ret;
	}

	pinfo->panel.prepare_prev_first = true;

	pinfo->panel.backlight = icna35xx_create_backlight(dsi);
	if (IS_ERR(pinfo->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(pinfo->panel.backlight),
				     "Failed to create backlight\n");

	ret = devm_drm_panel_add(dev, &pinfo->panel);
	if (ret)
		return ret;

	pinfo->dsi->lanes = pinfo->desc->lanes;
	pinfo->dsi->format = pinfo->desc->format;
	pinfo->dsi->mode_flags = pinfo->desc->mode_flags;
	pinfo->dsi->dsc = &pinfo->desc->dsc;

	return devm_mipi_dsi_attach(dev, dsi);
}

static const struct of_device_id icna35xx_of_match[] = {
	/*
	 * ROCKNIX 7.2 DTS 用的 compatible，7.3 上游改名成 ayntec,odin3-panel。
	 * Compatible used by ROCKNIX 7.2 DTS; renamed upstream to ayntec,odin3-panel in 7.3.
	 * 两者指向同一份 icna3520 面板描述，补回来让 Odin3 DTB 能绑定。
	 * Both point to the same icna3520 panel description; add it back so Odin3 DTB can bind.
	 */
	{ .compatible = "chipone,icna3520", .data = &thor_top_desc },
	{ .compatible = "ayaneo,pocketds-panel-top", .data = &odin2portal_desc },
	{ .compatible = "ayntec,odin2portal-panel", .data = &odin2portal_desc },
	{ .compatible = "chipone,icna3512", .data = &odin2portal_desc },
	{ .compatible = "ayntec,odin3-panel", .data = &thor_top_desc },
	{ .compatible = "ayntec,thor-panel-top", .data = &thor_top_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, icna35xx_of_match);

static struct mipi_dsi_driver icna35xx_driver = {
	.probe = icna35xx_probe,
	.driver = {
		.name = "panel-chipone-icna35xx",
		.of_match_table = icna35xx_of_match,
	},
};
module_mipi_dsi_driver(icna35xx_driver);

MODULE_AUTHOR("Teguh Sobirin <teguh@sobir.in>");
MODULE_DESCRIPTION("DRM driver for Chipone ICNA35XX based MIPI DSI panels");
MODULE_LICENSE("GPL");
