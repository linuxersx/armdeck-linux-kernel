// SPDX-License-Identifier: GPL-2.0-only
/*
 * Visionox VTDR6130 COG Driver IC panels driver
 *
 * Copyright (c) 2026 Teguh Sobirin <teguh@sobir.in>
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_of.h>
#include <drm/drm_panel.h>

struct panel_info {
	struct drm_panel panel;
	struct drm_connector *connector;
	struct mipi_dsi_device *dsi;
	struct panel_desc *desc;
	enum drm_panel_orientation orientation;

	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data *supplies;

	/* A live frame-length write changes command page; keep other DCS out. */
	struct mutex lock;
	bool ready;

	u16 frame_len_120;
	u16 frame_len_60;
};

struct vtdr6130_supply_config {
	int min_uv;
	int max_uv;
	int load_ua;
	int idle_load_ua;
	unsigned int on_delay_ms;
	unsigned int off_delay_ms;
};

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

	const struct regulator_bulk_data *supplies;
	unsigned int num_supplies;
	const struct vtdr6130_supply_config *supply_config;
	unsigned int display_off_delay_ms;
	unsigned int default_brightness;
	bool vendor_dcs_long;
	bool needs_d0;
	bool off_in_lpm;
	unsigned int sleep_out_delay_ms;
	unsigned int pps_delay_ms;
	unsigned int display_on_delay_ms;
	/* Stock DDIC frame lengths; nonzero exposes them for calibration. */
	u16 frame_len_120;
	u16 frame_len_60;
};

/* SM8250 regulators */
static const struct regulator_bulk_data sm8250_panel_supplies[] = {
	{ .supply = "vdd1v2" },
	{ .supply = "vddio" },
	{ .supply = "vdd" },
	{ .supply = "avdd" },
};

/* SM8550 regulators */
static const struct regulator_bulk_data sm8550_panel_supplies[] = {
	{ .supply = "vdd" },
	{ .supply = "vddio" },
	{ .supply = "vci" },
	{ .supply = "vdd18" },
	{ .supply = "vdd28" },
};

static inline struct panel_info *to_panel_info(struct drm_panel *panel)
{
	return container_of(panel, struct panel_info, panel);
}

static int vtdr6130_get_current_mode(struct panel_info *pinfo)
{
	struct drm_connector *connector = pinfo->connector;
	struct drm_crtc_state *crtc_state;
	int i;

	/* Return the default (first) mode if no info available yet */
	if (!connector->state || !connector->state->crtc)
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

static void vtdr6130_write(struct panel_info *pinfo,
			   struct mipi_dsi_multi_context *ctx,
			   const u8 *data, size_t len)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	const struct mipi_dsi_host_ops *ops = dsi->host->ops;
	struct mipi_dsi_msg msg = {
		.channel = dsi->channel,
		.type = MIPI_DSI_DCS_LONG_WRITE,
		.flags = MIPI_DSI_MSG_USE_LPM,
		.tx_len = len,
		.tx_buf = data,
	};
	ssize_t ret;

	if (ctx->accum_err)
		return;

	if (!pinfo->desc->vendor_dcs_long) {
		mipi_dsi_generic_write_multi(ctx, data, len);
		return;
	}

	if (!ops || !ops->transfer) {
		ctx->accum_err = -EOPNOTSUPP;
		return;
	}

	ret = ops->transfer(dsi->host, &msg);
	if (ret < 0) {
		ctx->accum_err = ret;
		dev_err(&dsi->dev, "Command %#x failed: %d\n",
			data[0], ctx->accum_err);
	}
}

#define vtdr6130_write_seq(pinfo, ctx, seq...) do { \
	static const u8 data[] = { seq }; \
	vtdr6130_write(pinfo, ctx, data, ARRAY_SIZE(data)); \
} while (0)

static int vtdr6130_rp6_init_sequence(struct panel_info *pinfo)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = pinfo->dsi };
	struct drm_dsc_picture_parameter_set pps;

	int cur_mode = vtdr6130_get_current_mode(pinfo);
	int cur_vrefresh = drm_mode_vrefresh(&pinfo->desc->modes[cur_mode]);

	pinfo->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
    
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0x03, 0x01);
    vtdr6130_write_seq(pinfo, &dsi_ctx, 0x35, 0x00);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0x53, 0x20);
    vtdr6130_write_seq(pinfo, &dsi_ctx, 0x51, 0x07, 0xFF);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0x6F, 0x02);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0x36, 0x02);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0x59, 0x09);

	if (cur_vrefresh == 120) {
		vtdr6130_write_seq(pinfo, &dsi_ctx, 0x6C, 0x00);
	}
	else {
		vtdr6130_write_seq(pinfo, &dsi_ctx, 0x6C, 0x01);
	}

	vtdr6130_write_seq(pinfo, &dsi_ctx, 0x6D, 0x00);

	if (cur_vrefresh == 120) {
		vtdr6130_write_seq(pinfo, &dsi_ctx, 0x70,
					0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x07, 0x80,
					0x04, 0x38, 0x00, 0x14, 0x02, 0x1C, 0x02, 0x1C,
					0x02, 0x00, 0x02, 0x25, 0x00, 0x20, 0x01, 0xD5,
					0x00, 0x07, 0x00, 0x0D, 0x05, 0x7A, 0x05, 0x16,
					0x18, 0x00, 0x10, 0xF0, 0x03, 0x0C, 0x20, 0x00,
					0x06, 0x0B, 0x0B, 0x33, 0x0E, 0x1C, 0x2A, 0x38,
					0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7B,
					0x7D, 0x7E, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40,
					0x09, 0xBE, 0x19, 0xFC, 0x19, 0xFA, 0x19, 0xF8,
					0x1A, 0x38, 0x1A, 0x78, 0x1A, 0xB6, 0x2A, 0xB6,
					0x2A, 0xF4, 0x2A, 0xF4, 0x4B, 0x34, 0x63, 0x74,
					0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	}
	else {
		vtdr6130_write_seq(pinfo, &dsi_ctx, 0x70,
					0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x07, 0x80,
					0x04, 0x38, 0x00, 0x14, 0x02, 0x1C, 0x02, 0x1C,
					0x02, 0x00, 0x02, 0x25, 0x00, 0x20, 0x01, 0xD5,
					0x00, 0x07, 0x00, 0x0D, 0x05, 0x7A, 0x05, 0x16,
					0x18, 0x00, 0x10, 0xF0, 0x03, 0x0C, 0x20, 0x00,
					0x06, 0x0B, 0x0B, 0x33, 0x0E, 0x1C, 0x2A, 0x38,
					0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7B,
					0x7D, 0x7E, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40,
					0x09, 0xBE, 0x19, 0xFC, 0x19, 0xFA, 0x19, 0xF8,
					0x1A, 0x38, 0x1A, 0x78, 0x1A, 0xB6, 0x2A, 0xB6,
					0x2A, 0xF4, 0x2A, 0xF4, 0x4B, 0x34, 0x63, 0x74,
					0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	}

	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xF0, 0xAA, 0x10);

	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xB1,
				0x02, 0x16, 0x00, 0x14, 0x00, 0x1C, 0x00, 0x02,
				0x16, 0x00, 0x14, 0x07, 0xD0, 0x00, 0x02, 0x16,
				0x00, 0x14, 0x00, 0x10, 0x00);
	if (pinfo->desc->needs_d0) {
		vtdr6130_write_seq(pinfo, &dsi_ctx, 0xF0, 0xAA, 0x10);
		vtdr6130_write_seq(pinfo, &dsi_ctx, 0xD0,
				0x80, 0x05, 0xA0, 0x14, 0x14, 0x00, 0x35,
				0x2D, 0x17, 0x22, 0x00, 0x00, 0x2D, 0x17, 0x32,
				0x00, 0x00, 0x00, 0x05, 0x05);
	}
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xF0, 0xAA, 0x13);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xC9,
				0x07, 0xA4, 0x06, 0xE0, 0x06, 0xE0, 0x06, 0xE0,
				0x05, 0xE4, 0x04, 0xCC, 0x03, 0xE8, 0x00, 0xF0,
				0x00, 0x0C, 0x00, 0x0C, 0x17, 0x00, 0xC5);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xCE,
				0x0F, 0x48, 0x0D, 0xC0, 0x0D, 0xC0, 0x0D, 0xC0,
				0x0B, 0xBC, 0x09, 0x98, 0x07, 0xD0, 0x01, 0xE0,
				0x00, 0x14, 0x00, 0x14, 0x17, 0x00, 0x20);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xF0, 0xAA, 0x14);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xB2, 0x03, 0x33);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xB4,
 				0x0A, 0x72, 0x00, 0x00, 0x0A, 0x72, 0x00, 0x00,
				0x0A, 0x72, 0x00, 0x00);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xB5,
 				0x00, 0x1E, 0x1E, 0x1E, 0x1E, 0x1E, 0x1E, 0x06,
				0x01);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xB9,
 				0x00, 0x00, 0x08, 0x1E, 0x1E, 0x1E);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xBC,
 				0x10, 0x00, 0x00, 0x08, 0x11, 0x1E, 0x7C, 0x1E,
				0x7C, 0x1E, 0x7C);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xBE,
 				0x10, 0x10, 0x00, 0x0C, 0x22, 0x1E, 0x62, 0x1E,
				0x62, 0x1E, 0x62);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xFF, 0x5A, 0x80);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0x65, 0x13);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xFD, 0x01);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xFF, 0x5A, 0x81);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0x65, 0x05);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xF3, 0x0F);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xFF, 0x5A, 0x82);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xF9, 0x00);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xFF, 0x5A, 0x83);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0x65, 0x04);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xF8, 0x00);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xF0, 0xAA, 0x00);
	vtdr6130_write_seq(pinfo, &dsi_ctx, 0xFF, 0x5A, 0x00);

	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);

	mipi_dsi_msleep(&dsi_ctx, pinfo->desc->sleep_out_delay_ms);

	drm_dsc_pps_payload_pack(&pps, &pinfo->desc->dsc);
	mipi_dsi_picture_parameter_set_multi(&dsi_ctx, &pps);
	
	if (pinfo->desc->pps_delay_ms)
		mipi_dsi_msleep(&dsi_ctx, pinfo->desc->pps_delay_ms);

	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	if (pinfo->desc->display_on_delay_ms)
		mipi_dsi_msleep(&dsi_ctx, pinfo->desc->display_on_delay_ms);

	return dsi_ctx.accum_err;
}

static const struct drm_display_mode vtdr6130_rp6_modes[] = {
	{
		/* 120Hz */
		.clock = (1080 + 16 + 2 + 22) * (1920 + 20 + 4 + 16) * 120 / 1000,
		.hdisplay = 1080,
		.hsync_start = 1080 + 16,
		.hsync_end = 1080 + 16 + 2,
		.htotal = 1080 + 16 + 2 + 22,
		.vdisplay = 1920,
		.vsync_start = 1920 + 20,
		.vsync_end = 1920 + 20 + 4,
		.vtotal = 1920 + 20 + 4 + 16,
	},
	{
		/* 60Hz */
		.clock = (1080 + 16 + 2 + 22) * (1920 + 16 + 4 + 1972) * 60 / 1000,
		.hdisplay = 1080,
		.hsync_start = 1080 + 16,
		.hsync_end = 1080 + 16 + 2,
		.htotal = 1080 + 16 + 2 + 22,
		.vdisplay = 1920,
		.vsync_start = 1920 + 16,
		.vsync_end = 1920 + 16 + 4,
		.vtotal = 1920 + 16 + 4 + 1972,
	}
};

static struct panel_desc vtdr6130_rp6_desc = {
	.modes = vtdr6130_rp6_modes,
	.num_modes = ARRAY_SIZE(vtdr6130_rp6_modes),
	.width_mm = 120,
	.height_mm = 68,
	.bpc = 8,
	.lanes = 4,
	.format = MIPI_DSI_FMT_RGB888,
	.mode_flags =  MIPI_DSI_MODE_NO_EOT_PACKET | MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM,
	.init_sequence = vtdr6130_rp6_init_sequence,
	.sleep_out_delay_ms = 120,
	.pps_delay_ms = 20,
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
	.supplies = sm8550_panel_supplies,
	.num_supplies = ARRAY_SIZE(sm8550_panel_supplies),
};

static struct panel_desc vtdr6130_sm8250_desc = {
	.modes = vtdr6130_rp6_modes,
	.num_modes = ARRAY_SIZE(vtdr6130_rp6_modes),
	.width_mm = 120,
	.height_mm = 68,
	.bpc = 8,
	.lanes = 4,
	.format = MIPI_DSI_FMT_RGB888,
	.mode_flags =  MIPI_DSI_MODE_NO_EOT_PACKET | MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM,
	.init_sequence = vtdr6130_rp6_init_sequence,
	.sleep_out_delay_ms = 120,
	.pps_delay_ms = 20,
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
	.supplies = sm8250_panel_supplies,
	.num_supplies = ARRAY_SIZE(sm8250_panel_supplies),
};

/* Pocket Duo: vddio, vci, then vdd, as ordered by the Android supply table. */
static const struct regulator_bulk_data duo_panel_supplies[] = {
	{ .supply = "vddio" },
	{ .supply = "vci" },
	{ .supply = "vdd" },
};

static const struct vtdr6130_supply_config duo_supply_config[] = {
	{ 1800000, 1800000, 220000, 8000, 20, 0 },
	{ 3000000, 3544000, 10000, 300, 1, 2 },
	{ 1200000, 1250000, 200000, 0, 0, 2 },
};

static struct panel_desc vtdr6130_duo_desc = {
	/* Physical dimensions have not been verified for this panel module. */
	.modes = vtdr6130_rp6_modes,
	.num_modes = ARRAY_SIZE(vtdr6130_rp6_modes),
	.bpc = 8,
	.lanes = 4,
	.format = MIPI_DSI_FMT_RGB888,
	.mode_flags = MIPI_DSI_MODE_NO_EOT_PACKET |
		      MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM,
	.init_sequence = vtdr6130_rp6_init_sequence,
	.vendor_dcs_long = true,
	.needs_d0 = true,
	.sleep_out_delay_ms = 150,
	.display_on_delay_ms = 50,
	.dsc = {
		.dsc_version_major = 1,
		.dsc_version_minor = 1,
		.slice_height = 12,
		.slice_width = 540,
		.slice_count = 2,
		.bits_per_component = 8,
		.bits_per_pixel = 8 << 4,
		.block_pred_enable = true,
	},
	.supplies = duo_panel_supplies,
	.num_supplies = ARRAY_SIZE(duo_panel_supplies),
	.supply_config = duo_supply_config,
	.display_off_delay_ms = 20,
	.default_brightness = 2047,
};

static void vtdr6130_set_frame_len(struct panel_info *pinfo,
				   struct mipi_dsi_multi_context *ctx)
{
	const u8 len_120[] = { 0xb1, pinfo->frame_len_120 >> 8, pinfo->frame_len_120 & 0xff };
	const u8 len_60[] = { 0xb1, pinfo->frame_len_60 >> 8, pinfo->frame_len_60 & 0xff };

	vtdr6130_write_seq(pinfo, ctx, 0xf0, 0xaa, 0x10);
	vtdr6130_write_seq(pinfo, ctx, 0x65, 0x04);
	vtdr6130_write(pinfo, ctx, len_120, sizeof(len_120));
	vtdr6130_write_seq(pinfo, ctx, 0x65, 0x0b);
	vtdr6130_write(pinfo, ctx, len_60, sizeof(len_60));
}

static int vtdr6130_odin3portal_init_sequence(struct panel_info *pinfo)
{
	struct mipi_dsi_multi_context ctx = { .dsi = pinfo->dsi };
	struct drm_dsc_picture_parameter_set pps;
	int mode = vtdr6130_get_current_mode(pinfo);
	int refresh = drm_mode_vrefresh(&pinfo->desc->modes[mode]);

	pinfo->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	vtdr6130_write_seq(pinfo, &ctx, 0x03, 0x01);
	vtdr6130_write_seq(pinfo, &ctx, 0x35, 0x00);
	vtdr6130_write_seq(pinfo, &ctx, 0x53, 0x20);
	vtdr6130_write_seq(pinfo, &ctx, 0x51, 0x04, 0x00);
	vtdr6130_write_seq(pinfo, &ctx, 0x59, 0x09);
	if (refresh == 120)
		vtdr6130_write_seq(pinfo, &ctx, 0x6c, 0x00);
	else
		vtdr6130_write_seq(pinfo, &ctx, 0x6c, 0x01);
	vtdr6130_write_seq(pinfo, &ctx, 0x6f, 0x02);
	vtdr6130_write_seq(pinfo, &ctx,
			   0x70, 0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x07,
			   0x80, 0x04, 0x38, 0x00, 0x08, 0x02, 0x1c, 0x02,
			   0x1c, 0x02, 0x00, 0x02, 0x0e, 0x00, 0x20, 0x00,
			   0xbb, 0x00, 0x07, 0x00, 0x0c, 0x0d, 0xb7, 0x0c,
			   0xb7, 0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20,
			   0x00, 0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a,
			   0x38, 0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79,
			   0x7b, 0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09,
			   0x40, 0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19,
			   0xf8, 0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a,
			   0xb6, 0x2a, 0xf4, 0x2a, 0xf4, 0x4b, 0x34, 0x63,
			   0x74, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	vtdr6130_write_seq(pinfo, &ctx, 0x72, 0x00);
	vtdr6130_set_frame_len(pinfo, &ctx);
	vtdr6130_write_seq(pinfo, &ctx, 0xff, 0x5a, 0x80);
	vtdr6130_write_seq(pinfo, &ctx, 0x65, 0x0a);
	vtdr6130_write_seq(pinfo, &ctx, 0xf9, 0xa8);
	vtdr6130_write_seq(pinfo, &ctx, 0xff, 0x5a, 0x81);
	vtdr6130_write_seq(pinfo, &ctx, 0x65, 0x06);
	vtdr6130_write_seq(pinfo, &ctx, 0xf3, 0x87);
	vtdr6130_write_seq(pinfo, &ctx, 0x65, 0x09);
	vtdr6130_write_seq(pinfo, &ctx, 0xf3, 0x00);
	vtdr6130_write_seq(pinfo, &ctx, 0x65, 0x0a);
	vtdr6130_write_seq(pinfo, &ctx, 0xf3, 0x10);
	vtdr6130_write_seq(pinfo, &ctx, 0x65, 0x10);
	vtdr6130_write_seq(pinfo, &ctx, 0xf3, 0x10);
	vtdr6130_write_seq(pinfo, &ctx, 0xf0, 0xaa, 0x00);
	vtdr6130_write_seq(pinfo, &ctx, 0xff, 0x5a, 0x00);
	mipi_dsi_dcs_exit_sleep_mode_multi(&ctx);
	mipi_dsi_msleep(&ctx, 120);
	mipi_dsi_dcs_set_display_on_multi(&ctx);
	mipi_dsi_msleep(&ctx, 20);

	drm_dsc_pps_payload_pack(&pps, &pinfo->desc->dsc);
	mipi_dsi_picture_parameter_set_multi(&ctx, &pps);

	return ctx.accum_err;
}

static const struct drm_display_mode vtdr6130_odin3portal_modes[] = {
	{
		.clock = (1080 + 44 + 10 + 100) * (1920 + 18 + 4 + 14) * 120 / 1000,
		.hdisplay = 1080,
		.hsync_start = 1080 + 44,
		.hsync_end = 1080 + 44 + 10,
		.htotal = 1080 + 44 + 10 + 100,
		.vdisplay = 1920,
		.vsync_start = 1920 + 18,
		.vsync_end = 1920 + 18 + 4,
		.vtotal = 1920 + 18 + 4 + 14,
	},
	{
		.clock = (1080 + 44 + 10 + 100) * (1920 + 1974 + 4 + 14) * 60 / 1000,
		.hdisplay = 1080,
		.hsync_start = 1080 + 44,
		.hsync_end = 1080 + 44 + 10,
		.htotal = 1080 + 44 + 10 + 100,
		.vdisplay = 1920,
		.vsync_start = 1920 + 1974,
		.vsync_end = 1920 + 1974 + 4,
		.vtotal = 1920 + 1974 + 4 + 14,
	},
};

static const struct regulator_bulk_data odin3portal_panel_supplies[] = {
	{ .supply = "vddio" },
	{ .supply = "tvdd" },
};

static const struct vtdr6130_supply_config odin3portal_supply_config[] = {
	{ 1800000, 1800000, 154000, 45000, 20, 0 },
	{ 1800000, 1800000, 0, 0, 20, 0 },
};

static struct panel_desc vtdr6130_odin3portal_desc = {
	.modes = vtdr6130_odin3portal_modes,
	.num_modes = ARRAY_SIZE(vtdr6130_odin3portal_modes),
	.bpc = 8,
	.lanes = 4,
	.format = MIPI_DSI_FMT_RGB888,
	.mode_flags = MIPI_DSI_MODE_NO_EOT_PACKET |
		      MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM,
	.init_sequence = vtdr6130_odin3portal_init_sequence,
	.vendor_dcs_long = true,
	.off_in_lpm = true,
	.dsc = {
		.dsc_version_major = 1,
		.dsc_version_minor = 1,
		.slice_height = 12,
		.slice_width = 540,
		.slice_count = 2,
		.bits_per_component = 8,
		.bits_per_pixel = 8 << 4,
		.block_pred_enable = true,
	},
	.supplies = odin3portal_panel_supplies,
	.num_supplies = ARRAY_SIZE(odin3portal_panel_supplies),
	.supply_config = odin3portal_supply_config,
	.display_off_delay_ms = 20,
	.default_brightness = 1024,
	.frame_len_120 = 0x18,
	.frame_len_60 = 0x7be,
};

static int vtdr6130_power_off(struct panel_info *pinfo, unsigned int count)
{
	const struct vtdr6130_supply_config *config = pinfo->desc->supply_config;
	int ret, err = 0;

	if (!config)
		return regulator_bulk_disable(count, pinfo->supplies);

	while (count--) {
		struct regulator *reg = pinfo->supplies[count].consumer;

		ret = regulator_disable(reg);
		if (ret) {
			if (!err)
				err = ret;
			continue;
		}
		if (config[count].off_delay_ms)
			msleep(config[count].off_delay_ms);
		ret = regulator_set_load(reg, config[count].idle_load_ua);
		if (ret < 0 && !err)
			err = ret;
	}

	return err;
}

static int vtdr6130_power_on(struct panel_info *pinfo)
{
	const struct vtdr6130_supply_config *config = pinfo->desc->supply_config;
	unsigned int i;
	int ret, err;

	if (!config)
		return regulator_bulk_enable(pinfo->desc->num_supplies, pinfo->supplies);

	for (i = 0; i < pinfo->desc->num_supplies; i++) {
		struct regulator *reg = pinfo->supplies[i].consumer;

		ret = regulator_set_voltage(reg, config[i].min_uv, config[i].max_uv);
		if (ret < 0)
			goto unwind;
		ret = regulator_set_load(reg, config[i].load_ua);
		if (ret < 0)
			goto unwind;
		ret = regulator_enable(reg);
		if (ret < 0) {
			regulator_set_load(reg, config[i].idle_load_ua);
			goto unwind;
		}
		if (config[i].on_delay_ms)
			msleep(config[i].on_delay_ms);
	}

	return 0;

unwind:
	err = vtdr6130_power_off(pinfo, i);
	if (err)
		dev_err(pinfo->panel.dev, "Failed to unwind supplies: %d\n", err);
	return ret;
}

static void vtdr6130_reset(struct panel_info *pinfo)
{
	gpiod_set_value_cansleep(pinfo->reset_gpio, 0);
	usleep_range(20000, 21000);
	gpiod_set_value_cansleep(pinfo->reset_gpio, 1);
	usleep_range(20000, 21000);
	gpiod_set_value_cansleep(pinfo->reset_gpio, 0);
	usleep_range(20000, 21000);
}

static int vtdr6130_prepare(struct drm_panel *panel)
{
	struct panel_info *pinfo = to_panel_info(panel);
	int ret;

	if (pinfo->desc->supply_config)
		gpiod_set_value_cansleep(pinfo->reset_gpio, 1);

	ret = vtdr6130_power_on(pinfo);
	if (ret < 0) {
		dev_err(panel->dev, "failed to enable regulators: %d\n", ret);
		return ret;
	}

	vtdr6130_reset(pinfo);

	scoped_guard(mutex, &pinfo->lock) {
		ret = pinfo->desc->init_sequence(pinfo);
		pinfo->ready = ret >= 0;
	}
	if (ret < 0) {
		if (pinfo->desc->supply_config)
			gpiod_set_value_cansleep(pinfo->reset_gpio, 1);
		vtdr6130_power_off(pinfo, pinfo->desc->num_supplies);
		dev_err(panel->dev, "failed to initialize panel: %d\n", ret);
		return ret;
	}

	return 0;
}

static int vtdr6130_disable(struct drm_panel *panel)
{
	struct panel_info *pinfo = to_panel_info(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = pinfo->dsi };

	scoped_guard(mutex, &pinfo->lock)
		pinfo->ready = false;

	if (pinfo->desc->off_in_lpm)
		pinfo->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	else
		pinfo->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, pinfo->desc->display_off_delay_ms ?: 50);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

static int vtdr6130_unprepare(struct drm_panel *panel)
{
	struct panel_info *pinfo = to_panel_info(panel);

	gpiod_set_value_cansleep(pinfo->reset_gpio, 1);
	return vtdr6130_power_off(pinfo, pinfo->desc->num_supplies);
}

static void vtdr6130_remove(struct mipi_dsi_device *dsi)
{
	struct panel_info *pinfo = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(pinfo->dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "failed to detach from DSI host: %d\n", ret);

	drm_panel_remove(&pinfo->panel);
}

static int vtdr6130_get_modes(struct drm_panel *panel,
			       struct drm_connector *connector)
{
	struct panel_info *pinfo = to_panel_info(panel);
	int i;

	for (i = 0; i < pinfo->desc->num_modes; i++) {
		const struct drm_display_mode *m = &pinfo->desc->modes[i];
		struct drm_display_mode *mode;

		mode = drm_mode_duplicate(connector->dev, m);
		if (!mode) {
			dev_err(panel->dev, "failed to add mode %ux%u@%u\n",
				m->hdisplay, m->vdisplay, drm_mode_vrefresh(m));
			return -ENOMEM;
		}

		mode->type = DRM_MODE_TYPE_DRIVER;
		if (i == 0)
			mode->type |= DRM_MODE_TYPE_PREFERRED;

		drm_mode_set_name(mode);
		drm_mode_probed_add(connector, mode);
	}

	connector->display_info.width_mm = pinfo->desc->width_mm;
	connector->display_info.height_mm = pinfo->desc->height_mm;
	connector->display_info.bpc = pinfo->desc->bpc;
	pinfo->connector = connector;

	return pinfo->desc->num_modes;
}

static enum drm_panel_orientation vtdr6130_get_orientation(struct drm_panel *panel)
{
	struct panel_info *pinfo = to_panel_info(panel);

	return pinfo->orientation;
}

static const struct drm_panel_funcs vtdr6130_panel_funcs = {
	.disable = vtdr6130_disable,
	.prepare = vtdr6130_prepare,
	.unprepare = vtdr6130_unprepare,
	.get_modes = vtdr6130_get_modes,
	.get_orientation = vtdr6130_get_orientation,
};

static int vtdr6130_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	struct panel_info *pinfo = mipi_dsi_get_drvdata(dsi);
	u16 brightness = backlight_get_brightness(bl);
	int ret;

	guard(mutex)(&pinfo->lock);

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);
	if (ret < 0)
		return ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return 0;
}

static int vtdr6130_bl_get_brightness(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	struct panel_info *pinfo = mipi_dsi_get_drvdata(dsi);
	u16 brightness;
	int ret;

	guard(mutex)(&pinfo->lock);

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ret = mipi_dsi_dcs_get_display_brightness_large(dsi, &brightness);
	if (ret < 0)
		return ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return brightness;
}

static const struct backlight_ops vtdr6130_bl_ops = {
	.update_status = vtdr6130_bl_update_status,
	.get_brightness = vtdr6130_bl_get_brightness,
};

static struct backlight_device *vtdr6130_create_backlight(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct panel_info *pinfo = mipi_dsi_get_drvdata(dsi);
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = pinfo->desc->default_brightness ?: 4095,
		.max_brightness = 4095,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, dsi,
					      &vtdr6130_bl_ops, &props);
}

static ssize_t vtdr6130_frame_len_store(struct device *dev, u16 *frame_len,
					u16 min, u16 max,
					const char *buf, size_t count)
{
	struct panel_info *pinfo = dev_get_drvdata(dev);
	struct mipi_dsi_multi_context ctx = { .dsi = pinfo->dsi };
	u16 val;
	int ret;

	ret = kstrtou16(buf, 0, &val);
	if (ret)
		return ret;

	if (val < min || val > max)
		return -EINVAL;

	guard(mutex)(&pinfo->lock);

	*frame_len = val;
	if (!pinfo->ready)
		return count;

	vtdr6130_set_frame_len(pinfo, &ctx);
	ret = ctx.accum_err;
	/* Later DCS commands assume page 0, so restore it even after a failure. */
	ctx.accum_err = 0;
	vtdr6130_write_seq(pinfo, &ctx, 0xf0, 0xaa, 0x00);

	return ret ?: ctx.accum_err ?: count;
}

static ssize_t frame_len_120_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct panel_info *pinfo = dev_get_drvdata(dev);

	guard(mutex)(&pinfo->lock);

	return sysfs_emit(buf, "%u\n", pinfo->frame_len_120);
}

static ssize_t frame_len_120_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct panel_info *pinfo = dev_get_drvdata(dev);

	return vtdr6130_frame_len_store(dev, &pinfo->frame_len_120,
					0x10, 0x80, buf, count);
}
static DEVICE_ATTR_RW(frame_len_120);

static ssize_t frame_len_60_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct panel_info *pinfo = dev_get_drvdata(dev);

	guard(mutex)(&pinfo->lock);

	return sysfs_emit(buf, "%u\n", pinfo->frame_len_60);
}

static ssize_t frame_len_60_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct panel_info *pinfo = dev_get_drvdata(dev);

	return vtdr6130_frame_len_store(dev, &pinfo->frame_len_60,
					0x76c, 0x834, buf, count);
}
static DEVICE_ATTR_RW(frame_len_60);

static struct attribute *vtdr6130_attrs[] = {
	&dev_attr_frame_len_120.attr,
	&dev_attr_frame_len_60.attr,
	NULL
};

static umode_t vtdr6130_attr_is_visible(struct kobject *kobj,
					struct attribute *attr, int n)
{
	struct panel_info *pinfo = dev_get_drvdata(kobj_to_dev(kobj));

	return pinfo->desc->frame_len_120 ? attr->mode : 0;
}

static const struct attribute_group vtdr6130_group = {
	.attrs = vtdr6130_attrs,
	.is_visible = vtdr6130_attr_is_visible,
};
__ATTRIBUTE_GROUPS(vtdr6130);

static int vtdr6130_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct panel_info *pinfo;
	int ret;

	pinfo = devm_drm_panel_alloc(dev, struct panel_info, panel,
				     &vtdr6130_panel_funcs,
				     DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(pinfo))
		return PTR_ERR(pinfo);

	ret = devm_mutex_init(dev, &pinfo->lock);
	if (ret)
		return ret;

	pinfo->desc = (struct panel_desc *)of_device_get_match_data(dev);
	if (!pinfo->desc)
		return -ENODEV;

	ret = devm_regulator_bulk_get_const(dev, pinfo->desc->num_supplies,
					    pinfo->desc->supplies, &pinfo->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	pinfo->reset_gpio = devm_gpiod_get(dev, "reset",
					pinfo->desc->supply_config ?
					GPIOD_OUT_HIGH : GPIOD_OUT_LOW);
	if (IS_ERR(pinfo->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(pinfo->reset_gpio), "failed to get reset gpio\n");

	pinfo->dsi = dsi;
	pinfo->frame_len_120 = pinfo->desc->frame_len_120;
	pinfo->frame_len_60 = pinfo->desc->frame_len_60;
	mipi_dsi_set_drvdata(dsi, pinfo);

	ret = drm_of_get_panel_orientation(dev->of_node, &pinfo->orientation);
	if (ret < 0) {
		dev_err(dev, "%pOF: failed to get orientation %d\n", dev->of_node, ret);
		return ret;
	}

	pinfo->panel.prepare_prev_first = true;

    pinfo->panel.backlight = vtdr6130_create_backlight(dsi);
	if (IS_ERR(pinfo->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(pinfo->panel.backlight),
				     "Failed to create backlight\n");

	drm_panel_add(&pinfo->panel);

    pinfo->dsi->lanes = pinfo->desc->lanes;
    pinfo->dsi->format = pinfo->desc->format;
    pinfo->dsi->mode_flags = pinfo->desc->mode_flags;
    pinfo->dsi->dsc = &pinfo->desc->dsc;

    ret = mipi_dsi_attach(pinfo->dsi);
    if (ret < 0){
		dev_err_probe(dev, ret, "Failed to attach to DSI host\n");
		drm_panel_remove(&pinfo->panel);
        return ret;
    }

	return 0;
}

static const struct of_device_id vtdr6130_of_match[] = {
	{ .compatible = "vtdr6130,o3p", .data = &vtdr6130_odin3portal_desc },
	{ .compatible = "vtdr6130,rpduo", .data = &vtdr6130_duo_desc },
	{ .compatible = "vtdr6130,rp6", .data = &vtdr6130_rp6_desc },
	{ .compatible = "vtdr6130,rp5", .data = &vtdr6130_sm8250_desc },
	{ .compatible = "vtdr6130,rpflip2", .data = &vtdr6130_sm8250_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, vtdr6130_of_match);

static struct mipi_dsi_driver vtdr6130_driver = {
	.probe = vtdr6130_probe,
	.remove = vtdr6130_remove,
	.driver = {
		.name = "panel-visionox-vtdr6130-cog",
		.of_match_table = vtdr6130_of_match,
		.dev_groups = vtdr6130_groups,
	},
};
module_mipi_dsi_driver(vtdr6130_driver);

MODULE_AUTHOR("Teguh Sobirin <teguh@sobir.in>");
MODULE_DESCRIPTION("DRM driver for Visionox VTDR6130 COG based MIPI DSI panels");
MODULE_LICENSE("GPL");
