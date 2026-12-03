// SPDX-License-Identifier: GPL-2.0

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <video/mipi_display.h>

struct tspi31 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset;
	struct regulator *supply;
	bool powered;
	bool prepared;
	bool enabled;
};

struct tspi31_command {
	u8 delay_ms;
	u8 len;
	u8 data[17];
};

#define TSPI31_DCS(_delay, ...) { \
	.delay_ms = (_delay), \
	.len = sizeof((u8[]){ __VA_ARGS__ }), \
	.data = { __VA_ARGS__ }, \
}

/* LCKFB's C42388916 initialization sequence for the RK3566 BSP. */
static const struct tspi31_command tspi31_init[] = {
	TSPI31_DCS(120, MIPI_DCS_SOFT_RESET),
	TSPI31_DCS(120, MIPI_DCS_EXIT_SLEEP_MODE),
	TSPI31_DCS(10, 0xff, 0x77, 0x01, 0x00, 0x00, 0x11),
	TSPI31_DCS(10, 0xd1, 0x11),
	TSPI31_DCS(10, 0x55, 0xb0),
	TSPI31_DCS(10, 0xff, 0x77, 0x01, 0x00, 0x00, 0x10),
	TSPI31_DCS(10, 0xc0, 0x63, 0x00),
	TSPI31_DCS(10, 0xc1, 0x09, 0x02),
	TSPI31_DCS(10, 0xc2, 0x37, 0x08),
	TSPI31_DCS(10, 0xc7, 0x00),
	TSPI31_DCS(10, 0xcc, 0x38),
	TSPI31_DCS(10, 0xb0, 0x00, 0x11, 0x19, 0x0c, 0x10, 0x06, 0x07,
		   0x0a, 0x09, 0x22, 0x04, 0x10, 0x0e, 0x28, 0x30, 0x1c),
	TSPI31_DCS(110, 0xb1, 0x00, 0x12, 0x19, 0x0d, 0x10, 0x04, 0x06,
		   0x07, 0x08, 0x23, 0x04, 0x12, 0x11, 0x28, 0x30, 0x1c),
	TSPI31_DCS(10, 0xff, 0x77, 0x01, 0x00, 0x00, 0x11),
	TSPI31_DCS(10, 0xb0, 0x4d),
	TSPI31_DCS(10, 0xb1, 0x60),
	TSPI31_DCS(10, 0xb2, 0x07),
	TSPI31_DCS(110, 0xb3, 0x80),
	TSPI31_DCS(10, 0xb5, 0x47),
	TSPI31_DCS(10, 0xb7, 0x8a),
	TSPI31_DCS(10, 0xb8, 0x21),
	TSPI31_DCS(10, 0xc1, 0x78),
	TSPI31_DCS(10, 0xc2, 0x78),
	TSPI31_DCS(10, 0xd0, 0x88),
	TSPI31_DCS(10, 0xe0, 0x00, 0x00, 0x02),
	TSPI31_DCS(10, 0xe1, 0x01, 0xa0, 0x03, 0xa0, 0x02, 0xa0, 0x04,
		   0xa0, 0x00, 0x44, 0x44),
	TSPI31_DCS(10, 0xe2, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x00, 0x00),
	TSPI31_DCS(10, 0xe3, 0x00, 0x00, 0x33, 0x33),
	TSPI31_DCS(10, 0xe4, 0x44, 0x44),
	TSPI31_DCS(10, 0xe5, 0x01, 0x26, 0xa0, 0xa0, 0x03, 0x28, 0xa0,
		   0xa0, 0x05, 0x2a, 0xa0, 0xa0, 0x07, 0x2c, 0xa0, 0xa0),
	TSPI31_DCS(10, 0xe6, 0x00, 0x00, 0x33, 0x33),
	TSPI31_DCS(10, 0xe7, 0x44, 0x44),
	TSPI31_DCS(10, 0xe8, 0x02, 0x26, 0xa0, 0xa0, 0x04, 0x28, 0xa0,
		   0xa0, 0x06, 0x2a, 0xa0, 0xa0, 0x08, 0x2c, 0xa0, 0xa0),
	TSPI31_DCS(10, 0xeb, 0x00, 0x01, 0xe4, 0xe4, 0x44, 0x00, 0x40),
	TSPI31_DCS(10, 0xed, 0xff, 0xf7, 0x65, 0x4f, 0x0b, 0xa1, 0xcf,
		   0xff, 0xff, 0xfc, 0x1a, 0xb0, 0xf4, 0x56, 0x7f, 0xff),
	TSPI31_DCS(10, 0xee, 0x42),
	TSPI31_DCS(10, 0xff, 0x77, 0x01, 0x00, 0x00, 0x00),
	TSPI31_DCS(10, 0x36, 0x00),
	TSPI31_DCS(10, 0x3a, 0x55),
	TSPI31_DCS(120, MIPI_DCS_EXIT_SLEEP_MODE),
	TSPI31_DCS(20, MIPI_DCS_SET_DISPLAY_ON),
};

static const struct drm_display_mode tspi31_mode = {
	.clock = 30816,
	.hdisplay = 480,
	.hsync_start = 530,
	.hsync_end = 540,
	.htotal = 600,
	.vdisplay = 800,
	.vsync_start = 820,
	.vsync_end = 822,
	.vtotal = 856,
	.width_mm = 40,
	.height_mm = 67,
	.flags = DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int tspi31_power_off(struct tspi31 *ctx)
{
	int ret;

	gpiod_set_value_cansleep(ctx->reset, 1);
	ret = regulator_disable(ctx->supply);
	msleep(20);
	if (ret)
		dev_err(ctx->panel.dev, "failed to disable power: %d\n", ret);
	else
		ctx->powered = false;

	return ret;
}

static int tspi31_prepare(struct drm_panel *panel)
{
	struct tspi31 *ctx = container_of(panel, struct tspi31, panel);
	const struct tspi31_command *cmd;
	unsigned int i;
	int ret;

	if (ctx->prepared)
		return 0;

	if (!ctx->powered) {
		ret = regulator_enable(ctx->supply);
		if (ret) {
			dev_err(panel->dev, "failed to enable power: %d\n", ret);
			return ret;
		}
		ctx->powered = true;
	}

	msleep(20);
	gpiod_set_value_cansleep(ctx->reset, 1);
	msleep(200);
	gpiod_set_value_cansleep(ctx->reset, 0);
	msleep(120);

	/* Send DCS commands while the host is still in command mode. */
	for (i = 0; i < ARRAY_SIZE(tspi31_init); i++) {
		cmd = &tspi31_init[i];
		ret = mipi_dsi_dcs_write_buffer(ctx->dsi, cmd->data, cmd->len);
		if (ret < 0) {
			dev_err(panel->dev, "init command %u (0x%02x) failed: %d\n",
				i, cmd->data[0], ret);
			tspi31_power_off(ctx);
			return ret;
		}
		msleep(cmd->delay_ms);
	}

	ctx->prepared = true;
	return 0;
}

static int tspi31_enable(struct drm_panel *panel)
{
	struct tspi31 *ctx = container_of(panel, struct tspi31, panel);

	if (!ctx->prepared)
		return -EIO;
	if (ctx->enabled)
		return 0;

	/* DRM enables the PWM backlight after the video stream has settled. */
	msleep(100);
	ctx->enabled = true;
	return 0;
}

static int tspi31_disable(struct drm_panel *panel)
{
	struct tspi31 *ctx = container_of(panel, struct tspi31, panel);

	if (ctx->enabled) {
		/* DRM has already blanked the backlight. */
		msleep(20);
		ctx->enabled = false;
	}

	return 0;
}

static int tspi31_unprepare(struct drm_panel *panel)
{
	struct tspi31 *ctx = container_of(panel, struct tspi31, panel);
	int ret, sleep_ret, power_ret;

	if (!ctx->prepared)
		return ctx->powered ? tspi31_power_off(ctx) : 0;

	ret = mipi_dsi_dcs_set_display_off(ctx->dsi);
	if (ret)
		dev_err(panel->dev, "display off failed: %d\n", ret);
	msleep(20);
	sleep_ret = mipi_dsi_dcs_enter_sleep_mode(ctx->dsi);
	if (sleep_ret)
		dev_err(panel->dev, "sleep in failed: %d\n", sleep_ret);
	msleep(120);

	ctx->prepared = false;
	ctx->enabled = false;
	power_ret = tspi31_power_off(ctx);

	return ret ?: sleep_ret ?: power_ret;
}

static int tspi31_get_modes(struct drm_panel *panel,
			   struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &tspi31_mode);
	if (!mode)
		return -ENOMEM;

	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);
	connector->display_info.width_mm = mode->width_mm;
	connector->display_info.height_mm = mode->height_mm;
	connector->display_info.bpc = 8;
	connector->display_info.bus_flags = DRM_BUS_FLAG_DE_LOW |
					    DRM_BUS_FLAG_PIXDATA_DRIVE_NEGEDGE |
					    DRM_BUS_FLAG_SYNC_DRIVE_NEGEDGE;

	return 1;
}

static const struct drm_panel_funcs tspi31_panel_funcs = {
	.prepare = tspi31_prepare,
	.enable = tspi31_enable,
	.disable = tspi31_disable,
	.unprepare = tspi31_unprepare,
	.get_modes = tspi31_get_modes,
};

static int tspi31_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct tspi31 *ctx;
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->dsi = dsi;
	ctx->supply = devm_regulator_get(dev, "power");
	if (IS_ERR(ctx->supply))
		return dev_err_probe(dev, PTR_ERR(ctx->supply), "failed to get power supply\n");

	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset), "failed to get reset GPIO\n");

	drm_panel_init(&ctx->panel, dev, &tspi31_panel_funcs, DRM_MODE_CONNECTOR_DSI);
	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get backlight\n");

	dsi->lanes = 2;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_MODE_LPM | MIPI_DSI_MODE_NO_EOT_PACKET;
	mipi_dsi_set_drvdata(dsi, ctx);

	drm_panel_add(&ctx->panel);
	ret = mipi_dsi_attach(dsi);
	if (ret) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "failed to attach to DSI host\n");
	}

	dev_info(dev, "attached C42388916 panel over %u DSI lanes\n", dsi->lanes);
	return 0;
}

static void tspi31_shutdown(struct mipi_dsi_device *dsi)
{
	struct tspi31 *ctx = mipi_dsi_get_drvdata(dsi);

	drm_panel_disable(&ctx->panel);
	drm_panel_unprepare(&ctx->panel);
}

static void tspi31_remove(struct mipi_dsi_device *dsi)
{
	struct tspi31 *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	tspi31_shutdown(dsi);
	ret = mipi_dsi_detach(dsi);
	if (ret)
		dev_err(&dsi->dev, "failed to detach from DSI host: %d\n", ret);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id tspi31_of_match[] = {
	{ .compatible = "lckfb,c42388916" },
	{ }
};
MODULE_DEVICE_TABLE(of, tspi31_of_match);

static struct mipi_dsi_driver tspi31_driver = {
	.probe = tspi31_probe,
	.remove = tspi31_remove,
	.shutdown = tspi31_shutdown,
	.driver = {
		.name = "panel-tspi31",
		.of_match_table = tspi31_of_match,
	},
};
static int __init tspi31_driver_init(void)
{
	return mipi_dsi_driver_register(&tspi31_driver);
}
/* Have the panel driver ready when Rockchip DRM registers its DSI host. */
subsys_initcall(tspi31_driver_init);

MODULE_DESCRIPTION("LCKFB C42388916 3.1-inch MIPI DSI panel");
MODULE_LICENSE("GPL");
