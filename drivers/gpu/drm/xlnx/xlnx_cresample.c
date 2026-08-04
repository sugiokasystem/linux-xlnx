// SPDX-License-Identifier: GPL-2.0
/*
 * Xilinx VPSS chroma resampler DRM bridge driver
 *
 * Drives a v_proc_ss instance built as VCRESAMPLE_ONLY (topology 4): a
 * single in-line v_vcresampler, whose AXI4-Lite window therefore is the
 * v_vcresampler register map.  The intended wiring is between a CRTC's
 * frame buffer reader and the display subsystem it feeds, e.g.
 *
 *     v_frmbuf_rd --4:2:0--> v_proc_ss (this) --4:2:2--> v_mix master layer
 *
 * so that the reader fetches NV12 while the mixer's stream input stays
 * 4:2:2.  The CRTC driver owns this bridge through an "xlnx,disp-bridge"
 * phandle and calls set_input()/set_timing()/enable() on every modeset,
 * BEFORE it starts the frame buffer reader.  That ordering is load-bearing:
 * the core is in-line with no bypass and passes nothing until ap_start,
 * and a mode set against a dead stream does not merely blank the output --
 * the SDI TX raises AXI4-Stream underflow per line, forever.
 *
 * The core is an HLS AP_CTRL design with no frame-boundary latch, so the
 * geometry registers must only be written while it is stopped; enable()
 * therefore always stops, reprograms and restarts.
 *
 * In an interlaced mode the reader emits one FIELD per ap_done, so the
 * resampler must be programmed with the field height.  The CRTC hands
 * set_input() the frame height and marks the mode interlaced only in the
 * videomode passed to set_timing(); enable() combines the two.
 *
 * reset-gpios (optional, active low): the core's reset.  This core runs
 * forever once started -- clearing AP_CTRL does not return it to idle even
 * with the input stream flowing (measured: 500 ms, AP_CTRL stuck at 0x01) --
 * so a mid-stream disruption can latch a line-phase error that no register
 * write clears.  Measured on ds-007: switching the SDI input 1080i -> 1080p
 * left the TX picture circularly wrapped by exactly 540 lines until the PL
 * was reloaded.  With a reset line wired, enable() PULSES it just before
 * programming, so every stream start begins from a clean FSM.
 *
 * A pulse, never a hold: an HLS core's ap_rst_n covers its AXI4-Lite slave
 * too, so while the line is asserted any register access -- this driver's,
 * a debug devmem, anything -- gets no response and wedges the interconnect,
 * taking the whole SoC down.  Parking the core in reset between streams
 * would buy nothing (nothing flows while disabled) and arm that trap; the
 * FSM only needs to be clean at the instant the new stream starts, which is
 * exactly where the pulse sits.  Without a reset line this driver can only
 * program the core once per PL load and warn.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <uapi/linux/media-bus-format.h>
#include <video/videomode.h>

#include "xlnx_bridge.h"

/* v_vcresampler register map */
#define XCRES_AP_CTRL			0x00
#define XCRES_WIDTH			0x10
#define XCRES_HEIGHT			0x18
#define XCRES_FMT_IN			0x20
#define XCRES_FMT_OUT			0x28

#define XCRES_AP_START			BIT(0)
#define XCRES_AP_IDLE			BIT(2)
#define XCRES_AP_AUTO_RESTART		BIT(7)
#define XCRES_STREAM_ON			(XCRES_AP_START | XCRES_AP_AUTO_RESTART)

/* XVidC color format codes, as the HLS core takes them */
#define XCRES_CSF_YCRCB_422		2
#define XCRES_CSF_YCRCB_420		3

#define XCRES_MIN_WIDTH			64
#define XCRES_MIN_HEIGHT		64

/**
 * struct xlnx_cresample - chroma resampler bridge
 * @dev: device
 * @base: registers
 * @aclk: AXI4-Lite and processing clock
 * @bridge: xlnx bridge
 * @width: input width, from set_input()
 * @height: input FRAME height, from set_input()
 * @fmt_in: XVidC input color format, from set_input()'s bus format
 * @bypass_gpio: routes the stream around this core, 0 = through it, 1 = around
 * @bypass: last set_input() asked for the path that skips this core
 * @interlaced: last set_timing() carried DISPLAY_FLAGS_INTERLACED
 * @max_width: xlnx,max-cols, 0 if absent
 * @max_height: xlnx,max-rows, 0 if absent
 */
struct xlnx_cresample {
	struct device *dev;
	void __iomem *base;
	struct clk *aclk;
	struct gpio_desc *rst_gpio;
	struct gpio_desc *bypass_gpio;
	struct xlnx_bridge bridge;
	u32 width;
	u32 height;
	u32 fmt_in;
	bool bypass;
	bool interlaced;
	u32 max_width;
	u32 max_height;
};

#define bridge_to_cresample(b) container_of(b, struct xlnx_cresample, bridge)

static int xlnx_cresample_bridge_set_input(struct xlnx_bridge *bridge,
					   u32 width, u32 height, u32 bus_fmt)
{
	struct xlnx_cresample *cres = bridge_to_cresample(bridge);
	u32 fmt_in;

	if (width < XCRES_MIN_WIDTH || height < XCRES_MIN_HEIGHT)
		return -EINVAL;
	if (cres->max_width && width > cres->max_width)
		return -EINVAL;
	if (cres->max_height && height > cres->max_height)
		return -EINVAL;

	/*
	 * A 4:2:0 reader needs the resampling this core exists for; a 4:2:2 one
	 * is already in the format the mixer wants and only needs to get past
	 * it.  The core has no internal bypass -- feeding it 4:2:2 stalls the
	 * stream and the SDI TX underflows -- so "past it" means the external
	 * mux, and without that mux a 4:2:2 reader simply cannot be used.
	 */
	switch (bus_fmt) {
	case MEDIA_BUS_FMT_VYYUYY8_1X24:
		fmt_in = XCRES_CSF_YCRCB_420;
		cres->bypass = false;
		break;
	case MEDIA_BUS_FMT_UYVY8_1X16:
		fmt_in = XCRES_CSF_YCRCB_422;
		if (!cres->bypass_gpio) {
			dev_dbg(cres->dev,
				"4:2:2 input needs the bypass mux, which this board does not wire\n");
			return -EINVAL;
		}
		cres->bypass = true;
		break;
	default:
		dev_dbg(cres->dev, "unsupported input bus format 0x%x\n",
			bus_fmt);
		return -EINVAL;
	}

	cres->width = width;
	cres->height = height;
	cres->fmt_in = fmt_in;
	/* Not programmed here: the height depends on set_timing()'s
	 * interlaced flag, which has not been seen yet.  enable() writes
	 * everything in one stopped-core window.
	 */
	return 0;
}

static int xlnx_cresample_bridge_set_timing(struct xlnx_bridge *bridge,
					    const struct videomode *vm)
{
	struct xlnx_cresample *cres = bridge_to_cresample(bridge);

	cres->interlaced = !!(vm->flags & DISPLAY_FLAGS_INTERLACED);
	return 0;
}

static int xlnx_cresample_bridge_enable(struct xlnx_bridge *bridge)
{
	struct xlnx_cresample *cres = bridge_to_cresample(bridge);
	u32 height = cres->height;
	u32 ctrl;

	if (!cres->width || !cres->height)
		return -EINVAL;

	if (cres->interlaced)
		height /= 2;

	/*
	 * Both this and disable() only ever run with the stream stopped, which
	 * is the only safe moment to move the mux: swinging it under traffic
	 * leaves the mixer without an input for a moment and the SDI TX answers
	 * that with an underflow interrupt per line.
	 */
	if (cres->bypass) {
		writel(0, cres->base + XCRES_AP_CTRL);
		gpiod_set_value_cansleep(cres->bypass_gpio, 1);
		dev_dbg(cres->dev, "bypassed: %ux%u 4:2:2 straight to the mixer\n",
			cres->width, height);
		return 0;
	}
	if (cres->bypass_gpio)
		gpiod_set_value_cansleep(cres->bypass_gpio, 0);

	if (cres->rst_gpio) {
		gpiod_set_value_cansleep(cres->rst_gpio, 1);
		udelay(10);
		gpiod_set_value_cansleep(cres->rst_gpio, 0);
		/* let the AXI4-Lite slave come back before touching it */
		udelay(10);
	}
	writel(0, cres->base + XCRES_AP_CTRL);
	writel(cres->width, cres->base + XCRES_WIDTH);
	writel(height, cres->base + XCRES_HEIGHT);
	writel(cres->fmt_in, cres->base + XCRES_FMT_IN);
	/* Output side feeds the mixer's stream input, fixed at build time */
	writel(XCRES_CSF_YCRCB_422, cres->base + XCRES_FMT_OUT);
	writel(XCRES_STREAM_ON, cres->base + XCRES_AP_CTRL);

	ctrl = readl(cres->base + XCRES_AP_CTRL);
	if (ctrl & XCRES_AP_IDLE)
		dev_warn(cres->dev,
			 "still idle after ap_start (AP_CTRL=0x%x)\n", ctrl);

	dev_dbg(cres->dev, "%ux%u fmt %u -> %u%s\n", cres->width, height,
		cres->fmt_in, XCRES_CSF_YCRCB_422,
		cres->interlaced ? " (field)" : "");
	return 0;
}

static void xlnx_cresample_bridge_disable_op(struct xlnx_bridge *bridge)
{
	struct xlnx_cresample *cres = bridge_to_cresample(bridge);

	writel(0, cres->base + XCRES_AP_CTRL);
	/* No reset here: enable() pulses it right before the next stream, and
	 * a core parked under reset would hang any stray AXI-Lite access (see
	 * the comment at the top). */
}

static int xlnx_cresample_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct xlnx_cresample *cres;
	int ret;

	cres = devm_kzalloc(dev, sizeof(*cres), GFP_KERNEL);
	if (!cres)
		return -ENOMEM;

	cres->dev = dev;
	cres->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(cres->base))
		return PTR_ERR(cres->base);

	cres->aclk = devm_clk_get_enabled(dev, "aclk");
	if (IS_ERR(cres->aclk))
		return dev_err_probe(dev, PTR_ERR(cres->aclk),
				     "failed to get aclk\n");

	of_property_read_u32(dev->of_node, "xlnx,max-cols", &cres->max_width);
	of_property_read_u32(dev->of_node, "xlnx,max-rows", &cres->max_height);

	cres->rst_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(cres->rst_gpio))
		return dev_err_probe(dev, PTR_ERR(cres->rst_gpio),
				     "failed to get reset gpio\n");
	if (!cres->rst_gpio)
		dev_warn(dev,
			 "no reset-gpios: the core cannot be re-synchronized after a mid-stream disruption (wire the AXIS reset in the block design)\n");

	/*
	 * Optional: block designs without the mux keep working exactly as
	 * before, they just cannot offer a 4:2:2 reader.  Start on the path
	 * through the core so the default matches those boards.
	 */
	cres->bypass_gpio = devm_gpiod_get_optional(dev, "bypass", GPIOD_OUT_LOW);
	if (IS_ERR(cres->bypass_gpio))
		return dev_err_probe(dev, PTR_ERR(cres->bypass_gpio),
				     "failed to get bypass gpio\n");

	platform_set_drvdata(pdev, cres);

	cres->bridge.enable = &xlnx_cresample_bridge_enable;
	cres->bridge.disable = &xlnx_cresample_bridge_disable_op;
	cres->bridge.set_input = &xlnx_cresample_bridge_set_input;
	cres->bridge.set_timing = &xlnx_cresample_bridge_set_timing;
	cres->bridge.of_node = dev->of_node;

	ret = xlnx_bridge_register(&cres->bridge);
	if (ret)
		return dev_err_probe(dev, ret, "bridge registration failed\n");

	dev_info(dev, "Xilinx VPSS chroma resampler bridge probed\n");
	return 0;
}

static void xlnx_cresample_remove(struct platform_device *pdev)
{
	struct xlnx_cresample *cres = platform_get_drvdata(pdev);

	xlnx_bridge_unregister(&cres->bridge);
}

static const struct of_device_id xlnx_cresample_of_match[] = {
	{ .compatible = "xlnx,vpss-cresample" },
	{ }
};
MODULE_DEVICE_TABLE(of, xlnx_cresample_of_match);

static struct platform_driver xlnx_cresample_driver = {
	.probe = xlnx_cresample_probe,
	.remove = xlnx_cresample_remove,
	.driver = {
		.name = "xlnx,vpss-cresample",
		.of_match_table = xlnx_cresample_of_match,
	},
};

module_platform_driver(xlnx_cresample_driver);

MODULE_DESCRIPTION("Xilinx VPSS chroma resampler bridge driver");
MODULE_LICENSE("GPL");
