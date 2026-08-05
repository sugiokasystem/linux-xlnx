// SPDX-License-Identifier: GPL-2.0
/*
 * Xilinx SDI embed and extract audio support
 *
 * Copyright (c) 2018 Xilinx Pvt., Ltd
 *
 */

#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of_graph.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/wait.h>
#include <drm/drm_modes.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#define DRIVER_NAME "xlnx-sdi-audio"

#define XSDIAUD_CNTRL_REG_OFFSET		0x00
#define XSDIAUD_SOFT_RST_REG_OFFSET		0x04
#define XSDIAUD_VER_REG_OFFSET			0x08
#define XSDIAUD_INT_EN_REG_OFFSET		0x0C
#define XSDIAUD_INT_STS_REG_OFFSET		0x10
#define XSDIAUD_EMB_VID_CNTRL_REG_OFFSET	0X14
#define XSDIAUD_AUD_CNTRL_REG_OFFSET		0x18
#define XSDIAUD_CH_VALID_REG_OFFSET		0x20
#define XSDIAUD_CH_MUTE_REG_OFFSET		0x30
#define XSDIAUD_ACTIVE_GRP_REG_OFFSET		0X40
#define XSDIAUD_EXT_CH_STAT0_REG_OFFSET		0X48
#define XSDIAUD_EXT_SRATE_STS_REG_OFFSET	0X70
#define XSDIAUD_GUI_PARAM_REG_OFFSET		0XFC

#define XSDIAUD_CNTRL_EN_MASK		BIT(0)
#define XSDIAUD_SOFT_RST_CONFIG_MASK	BIT(0)
#define XSDIAUD_SOFT_RST_CORE_MASK	BIT(1)
#define XSDIAUD_VER_MAJOR_MASK		GENMASK(31, 24)
#define XSDIAUD_VER_MINOR_MASK		GENMASK(23, 16)

#define XSDIAUD_EXT_GROUP_1_STS_MASK	BIT(0)
#define XSDIAUD_EXT_AUDSTS_UPDATE_MASK	BIT(8)
#define XSDIAUD_EMB_VID_CNT_ELE_SHIFT	(16)
#define XSDIAUD_EMB_VID_CNT_ELE_MASK	BIT(16)
#define XSDIAUD_EMB_VID_CNT_TSCAN_MASK	BIT(8)
#define XSDIAUD_EMB_VID_CNT_TSCAN_SHIFT	(8)
#define XSDIAUD_EMB_VID_CNT_TRATE_SHIFT	(4)
#define XSDIAUD_EMB_AUD_CNT_SS_MASK	BIT(3)
#define XSDIAUD_EMB_AUD_CNT_ASYNC_AUDIO	BIT(4)

#define CH_STATUS_UPDATE_TIMEOUT	40

enum IP_MODE {
	EMBED,
	EXTRACT,
};

enum channel_id {
	CHAN_ID_0 = 1,
	CHAN_ID_1,
};

enum sdi_transport_family {
	SDI_TRANSPORT_FAMILY_1920,
	SDI_TRANSPORT_FAMILY_1280,
	SDI_TRANSPORT_FAMILY_2048,
	SDI_TRANSPORT_FAMILY_NTSC = 8,
	SDI_TRANSPORT_FAMILY_PAL = 9,
};

/**
 * enum sdi_audio_samplerate - audio sampling rate
 * @XSDIAUD_SAMPRATE0:	48 KHz
 * @XSDIAUD_SAMPRATE1:	44.1 KHz
 * @XSDIAUD_SAMPRATE2:	32 KHz
 */
enum sdi_audio_samplerate {
	XSDIAUD_SAMPRATE0,
	XSDIAUD_SAMPRATE1,
	XSDIAUD_SAMPRATE2
};

/**
 * enum sdi_audio_samplesize - bits per sample
 * @XSDIAUD_SAMPSIZE0:	20 Bit Audio Sample
 * @XSDIAUD_SAMPSIZE1:	24 Bit Audio Sample
 */
enum sdi_audio_samplesize {
	XSDIAUD_SAMPSIZE0,
	XSDIAUD_SAMPSIZE1
};

struct dev_ctx {
	enum IP_MODE mode;
	void __iomem *base;
	struct device *dev;
	struct drm_display_mode *video_mode;
	struct snd_pcm_substream *stream;
	struct clk *axi_clk;
	struct clk *axis_clk;
	struct clk *aud_clk;
	bool rx_srate_updated;
	wait_queue_head_t srate_q;
};

static irqreturn_t xtract_irq_handler(int irq, void *dev_id)
{
	u32 irq_sts, irq_en, active_grps;
	struct dev_ctx *ctx = dev_id;

	irq_sts = ioread32(ctx->base + XSDIAUD_INT_STS_REG_OFFSET);
	if (!(irq_sts & XSDIAUD_EXT_AUDSTS_UPDATE_MASK))
		return IRQ_NONE;

	active_grps = ioread32(ctx->base + XSDIAUD_ACTIVE_GRP_REG_OFFSET);

	/*
	 * Quiet the source before deciding what the update means.  The line is
	 * level triggered, so returning IRQ_NONE with it still asserted -- which
	 * is what this did whenever the update arrived with no active group,
	 * i.e. on every open of an input without embedded audio -- storms until
	 * the spurious-irq detector disables the irq for the rest of the boot.
	 * After that no open can ever see the update again, so one open at the
	 * wrong moment used to cost audio permanently.  Mask first, then ack:
	 * the source is quiet either way before the line is sampled again.
	 */
	irq_en = ioread32(ctx->base + XSDIAUD_INT_EN_REG_OFFSET);
	writel(irq_en & ~XSDIAUD_EXT_AUDSTS_UPDATE_MASK,
	       ctx->base + XSDIAUD_INT_EN_REG_OFFSET);
	writel(XSDIAUD_EXT_AUDSTS_UPDATE_MASK,
	       ctx->base + XSDIAUD_INT_STS_REG_OFFSET);

	if (active_grps & XSDIAUD_EXT_GROUP_1_STS_MASK) {
		ctx->rx_srate_updated = true;
		wake_up_interruptible(&ctx->srate_q);
	}

	return IRQ_HANDLED;
}

static void audio_enable(void __iomem *aud_base)
{
	u32 val;

	val = ioread32(aud_base + XSDIAUD_CNTRL_REG_OFFSET);
	val |= XSDIAUD_CNTRL_EN_MASK;
	writel(val, aud_base + XSDIAUD_CNTRL_REG_OFFSET);
}

static void audio_disable(void __iomem *aud_base)
{
	u32 val;

	val = ioread32(aud_base + XSDIAUD_CNTRL_REG_OFFSET);
	val &= ~XSDIAUD_CNTRL_EN_MASK;
	writel(val, aud_base + XSDIAUD_CNTRL_REG_OFFSET);
}

/*
 * Does the SDI input carry embedded audio right now?  The extract core keeps the
 * answer in ACTIVE_GRP as long as it is enabled, so this is a plain register read
 * -- no interrupt, no wait, and nothing that disturbs a capture that is running.
 */
static bool xtract_audio_present(struct dev_ctx *ctx)
{
	u32 active_grps = ioread32(ctx->base + XSDIAUD_ACTIVE_GRP_REG_OFFSET);

	return !!(active_grps & XSDIAUD_EXT_GROUP_1_STS_MASK);
}

/*
 * The question userspace actually wants answered before it opens the capture PCM.
 * Without it the only way to ask is to open and see the open fail, and an app that
 * wants to notice audio appearing on an input has to keep asking -- which is a
 * failed open every few seconds, each one several lines of kernel log, forever.
 *
 * Only the extract instance grows this attribute (see probe), so a userspace glob
 * over the v_uhdsdi_audio devices picks the right one without knowing addresses.
 */
static ssize_t audio_present_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct dev_ctx *ctx = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", xtract_audio_present(ctx));
}
static DEVICE_ATTR_RO(audio_present);

static struct attribute *xtract_attrs[] = {
	&dev_attr_audio_present.attr,
	NULL,
};

static const struct attribute_group xtract_group = {
	.attrs = xtract_attrs,
};

static void audio_reset_core(void __iomem *aud_base, bool reset)
{
	u32 val;

	if (reset) {
		/* reset the core */
		val = ioread32(aud_base + XSDIAUD_SOFT_RST_REG_OFFSET);
		val |= XSDIAUD_SOFT_RST_CORE_MASK;
		writel(val, aud_base + XSDIAUD_SOFT_RST_REG_OFFSET);
	} else {
		/* bring the core out of reset */
		val = ioread32(aud_base + XSDIAUD_SOFT_RST_REG_OFFSET);
		val &= ~XSDIAUD_SOFT_RST_CORE_MASK;
		writel(val, aud_base + XSDIAUD_SOFT_RST_REG_OFFSET);
	}
}

static int xlnx_sdi_rx_pcm_startup(struct snd_pcm_substream *substream,
				   struct snd_soc_dai *dai)
{
	int err;
	u32 val, sample_rate;

	struct dev_ctx *ctx = dev_get_drvdata(dai->dev);
	void __iomem *base = ctx->base;
	unsigned long jiffies = msecs_to_jiffies(CH_STATUS_UPDATE_TIMEOUT);

	audio_enable(base);

	/*
	 * The core has been enabled since probe, so an input that already carries
	 * audio says so in ACTIVE_GRP and there is nothing to wait for.  Taking
	 * that shortcut also keeps this open off the status-update interrupt
	 * entirely -- that line is level triggered and has a history of storming
	 * (see xtract_irq_handler).  The wait below is only for the case where
	 * the core has not had time to see a group yet.
	 */
	if (xtract_audio_present(ctx))
		goto locked;

	/*
	 * A handler that ran after the previous open had already given up would
	 * leave this set, and this open would then take the wakeup as its own.
	 */
	ctx->rx_srate_updated = false;
	writel(XSDIAUD_EXT_AUDSTS_UPDATE_MASK,
	       ctx->base + XSDIAUD_INT_EN_REG_OFFSET);
	err = wait_event_interruptible_timeout(ctx->srate_q,
					       ctx->rx_srate_updated,
					       jiffies);

	if (!err) {
		/*
		 * The handler runs on every open now, and only wakes us when
		 * group 1 is active, so a timeout means the extractor is not
		 * receiving embedded audio -- say that rather than blaming a
		 * property update the caller cannot do anything about.
		 */
		dev_err(ctx->dev, "no embedded audio in the SDI input\n");
		return -EINVAL;
	}
	ctx->rx_srate_updated = false;

locked:
	val = ioread32(base + XSDIAUD_EXT_SRATE_STS_REG_OFFSET);
	/* As both channels contain same sample rate, read either of them */
	switch (val & CHAN_ID_1) {
	case 0:
		sample_rate = 48000;
		break;
	case 1:
		sample_rate = 44100;
		break;
	case 2:
		sample_rate = 32000;
		break;
	}

	dev_dbg(ctx->dev,
		"sdi rx audio enabled : sample rate = %d\n", sample_rate);
	return 0;
}

static void xlnx_sdi_rx_pcm_shutdown(struct snd_pcm_substream *substream,
				     struct snd_soc_dai *dai)
{
	/*
	 * The extract core is deliberately LEFT ENABLED (it is brought up in probe
	 * and only stopped on remove).  Disabling it here would blind ACTIVE_GRP --
	 * i.e. audio_present would read 0 for an input that does carry audio -- from
	 * the first capture that stops until the next one starts, which is exactly
	 * the window userspace polls to notice audio coming back.  Nothing consumes
	 * the extracted stream while no capture is open; it simply idles.
	 */
	dev_dbg(dai->dev, " sdi rx capture closed\n");
}

static int xlnx_sdi_tx_pcm_startup(struct snd_pcm_substream *substream,
				   struct snd_soc_dai *dai)
{
	struct dev_ctx *ctx = dev_get_drvdata(dai->dev);

	audio_enable(ctx->base);
	ctx->stream = substream;

	dev_info(ctx->dev, " sdi tx audio enabled\n");
	return 0;
}

static int xlnx_sdi_tx_hw_params(struct snd_pcm_substream *substream,
				 struct snd_pcm_hw_params *params,
				 struct snd_soc_dai *dai)
{
	u32 val = 0;
	u32 num_channels, sample_rate, sig_bits;

	struct dev_ctx *ctx = dev_get_drvdata(dai->dev);
	void __iomem *base = ctx->base;

	/* video mode properties needed by audio driver are shared to audio
	 * driver through a pointer in platform data. This is used here in
	 * audio driver. The solution may be needed to modify/extend to avoid
	 * probable error scenarios
	 */
	if (!ctx->video_mode || !ctx->video_mode->vdisplay ||
	    !drm_mode_vrefresh(ctx->video_mode)) {
		dev_err(ctx->dev, "couldn't find video display properties\n");
		return -EINVAL;
	}

	/*
	 * map video properties.
	 * Note: 1920x1080 and 2048x1080 are the resolutions of sub images for
	 * 3840x2160 and 4096x2160 resolutions respectively.
	 */
	switch (ctx->video_mode->hdisplay) {
	case 1920:
	case 3840:
		val = SDI_TRANSPORT_FAMILY_1920;
		break;
	case 1280:
		val |= SDI_TRANSPORT_FAMILY_1280;
		break;
	case 2048:
	case 4096:
		val |= SDI_TRANSPORT_FAMILY_2048;
		break;
	case 720:
		if ((ctx->video_mode->flags & DRM_MODE_FLAG_INTERLACE) &&
		    ctx->video_mode->vdisplay == 243)
			val |= SDI_TRANSPORT_FAMILY_NTSC;
		else if ((ctx->video_mode->flags & DRM_MODE_FLAG_INTERLACE) &&
			 ctx->video_mode->vdisplay == 288)
			val |= SDI_TRANSPORT_FAMILY_PAL;
		else
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	switch (drm_mode_vrefresh(ctx->video_mode)) {
	case 24:
		val |= (3 << XSDIAUD_EMB_VID_CNT_TRATE_SHIFT);
		break;
	case 25:
		val |= (5 << XSDIAUD_EMB_VID_CNT_TRATE_SHIFT);
		break;
	case 30:
		val |= (7 << XSDIAUD_EMB_VID_CNT_TRATE_SHIFT);
		break;
	case 48:
		val |= (8 << XSDIAUD_EMB_VID_CNT_TRATE_SHIFT);
		break;
	case 50:
		val |= (9 << XSDIAUD_EMB_VID_CNT_TRATE_SHIFT);
		break;
	case 60:
		val |= (11 << XSDIAUD_EMB_VID_CNT_TRATE_SHIFT);
		break;
	default:
		return -EINVAL;
	}

	if (!(ctx->video_mode->flags & DRM_MODE_FLAG_INTERLACE))
		val |= XSDIAUD_EMB_VID_CNT_TSCAN_MASK;

	val |= XSDIAUD_EMB_VID_CNT_ELE_MASK;

	writel(val, base + XSDIAUD_EMB_VID_CNTRL_REG_OFFSET);

	/* map audio properties */
	num_channels = params_channels(params);
	sample_rate = params_rate(params);
	sig_bits = snd_pcm_format_width(params_format(params));

	dev_info(ctx->dev,
		 "stream params: channels = %d sample_rate = %d bits = %d\n",
		 num_channels, sample_rate, sig_bits);

	val = 0;
	val |= XSDIAUD_EMB_AUD_CNT_ASYNC_AUDIO;

	switch (sample_rate) {
	case 48000:
		val |= XSDIAUD_SAMPRATE0;
		break;
	case 44100:
		val |= XSDIAUD_SAMPRATE1;
		break;
	case 32000:
		val |= XSDIAUD_SAMPRATE2;
		break;
	default:
		return -EINVAL;
	}

	if (sig_bits == 24)
		val |= XSDIAUD_EMB_AUD_CNT_SS_MASK;

	writel(val, base + XSDIAUD_AUD_CNTRL_REG_OFFSET);

	writel(BIT(num_channels) - 1, base + XSDIAUD_CH_VALID_REG_OFFSET);

	return 0;
}

static void xlnx_sdi_tx_pcm_shutdown(struct snd_pcm_substream *substream,
				     struct snd_soc_dai *dai)
{
	struct dev_ctx *ctx = dev_get_drvdata(dai->dev);
	void __iomem *base = ctx->base;

	audio_disable(base);
	ctx->stream = NULL;

	dev_info(ctx->dev, " sdi tx audio disabled\n");
}

static const struct snd_soc_component_driver xlnx_sdi_component = {
	.name = "xlnx-sdi-dai-component",
};

static const struct snd_soc_dai_ops xlnx_sdi_rx_dai_ops = {
	.startup = xlnx_sdi_rx_pcm_startup,
	.shutdown = xlnx_sdi_rx_pcm_shutdown,
};

static struct snd_soc_dai_driver xlnx_sdi_rx_dai = {
	.name = "xlnx_sdi_rx",
	.capture = {
		.stream_name = "Capture",
		.channels_min = 2,
		.channels_max = 8,
		.rates = SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_44100 |
			SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S24_LE,
	},
	.ops = &xlnx_sdi_rx_dai_ops,
};

static const struct snd_soc_dai_ops xlnx_sdi_tx_dai_ops = {
	.startup =	xlnx_sdi_tx_pcm_startup,
	.hw_params =	xlnx_sdi_tx_hw_params,
	.shutdown =	xlnx_sdi_tx_pcm_shutdown,
};

static struct snd_soc_dai_driver xlnx_sdi_tx_dai = {
	.name = "xlnx_sdi_tx",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 2,
		.channels_max = 8,
		.rates = SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_44100 |
			SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S24_LE,
	},
	.ops = &xlnx_sdi_tx_dai_ops,
};

static int xlnx_sdi_audio_probe(struct platform_device *pdev)
{
	u32 val, irq;
	int ret;
	struct dev_ctx *ctx;
	struct device *video_dev;
	struct device_node *video_node;
	struct platform_device *video_pdev;
	struct snd_soc_dai_driver *snd_dai;
	struct device *dev = &pdev->dev;
	struct device_node *node = dev->of_node;

	/* TODO - remove before upstreaming */
	if (of_device_is_compatible(node, "xlnx,v-uhdsdi-audio-1.0")) {
		dev_err(&pdev->dev, "driver doesn't support sdi audio v1.0\n");
		return -ENODEV;
	}

	ctx = devm_kzalloc(&pdev->dev, sizeof(struct dev_ctx), GFP_KERNEL);
	if (!ctx)
		return -ENODEV;

	ctx->axi_clk = devm_clk_get_enabled(&pdev->dev, "s_axi_aclk");
	if (IS_ERR(ctx->axi_clk)) {
		ret = PTR_ERR(ctx->axi_clk);
		dev_err(&pdev->dev, "failed to get s_axi_aclk(%d)\n", ret);
		return ret;
	}

	ctx->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(ctx->base))
		return PTR_ERR(ctx->base);

	ctx->dev = &pdev->dev;
	/* before any sysfs attribute is added: a read may land as soon as it exists */
	dev_set_drvdata(&pdev->dev, ctx);

	val = ioread32(ctx->base + XSDIAUD_GUI_PARAM_REG_OFFSET);
	if (val & BIT(6)) {
		ctx->mode = EXTRACT;

		ctx->axis_clk = devm_clk_get_enabled(&pdev->dev, "m_axis_clk");
		if (IS_ERR(ctx->axis_clk)) {
			ret = PTR_ERR(ctx->axis_clk);
			dev_err(&pdev->dev, "failed to get m_axis_clk(%d)\n",
				ret);
			return ret;
		}

		ctx->aud_clk = devm_clk_get_enabled(&pdev->dev, "sdi_extract_clk");
		if (IS_ERR(ctx->aud_clk)) {
			ret = PTR_ERR(ctx->aud_clk);
			dev_err(&pdev->dev, "failed to get sdi_extract_clk(%d)\n",
				ret);
			return ret;
		}

		irq = platform_get_irq(pdev, 0);
		if (irq < 0) {
			dev_err(&pdev->dev, "No IRQ resource found\n");
			return irq;
		}
		ret = devm_request_irq(&pdev->dev, irq,
				       xtract_irq_handler,
				       0, "XLNX_SDI_AUDIO_XTRACT", ctx);
		if (ret) {
			dev_err(&pdev->dev, "extract irq request failed\n");
			return -ENODEV;
		}

		init_waitqueue_head(&ctx->srate_q);

		ret = devm_device_add_group(&pdev->dev, &xtract_group);
		if (ret) {
			dev_err(&pdev->dev, "couldn't add sysfs attributes\n");
			return ret;
		}

		snd_dai = &xlnx_sdi_rx_dai;
	} else {
		ctx->mode = EMBED;
		ctx->axis_clk = devm_clk_get_enabled(&pdev->dev, "s_axis_clk");
		if (IS_ERR(ctx->axis_clk)) {
			ret = PTR_ERR(ctx->axis_clk);
			dev_err(&pdev->dev, "failed to get s_axis_clk(%d)\n",
				ret);
			return ret;
		}

		ctx->aud_clk = devm_clk_get_enabled(&pdev->dev, "sdi_embed_clk");
		if (IS_ERR(ctx->aud_clk)) {
			ret = PTR_ERR(ctx->aud_clk);
			dev_err(&pdev->dev, "failed to get aud_clk(%d)\n",
				ret);
			return ret;
		}

		video_node = of_graph_get_remote_node(pdev->dev.of_node, 0, 0);
		if (!video_node) {
			dev_err(ctx->dev, "video_node not found\n");
			of_node_put(video_node);
			return -ENODEV;
		}

		video_pdev = of_find_device_by_node(video_node);
		if (!video_pdev) {
			of_node_put(video_node);
			return -ENODEV;
		}

		video_dev = &video_pdev->dev;
		ctx->video_mode =
			(struct drm_display_mode *)video_dev->platform_data;
		/* invalid 'platform_data' implies video driver is not loaded */
		if (!ctx->video_mode) {
			of_node_put(video_node);
			return -EPROBE_DEFER;
		}

		snd_dai = &xlnx_sdi_tx_dai;
		of_node_put(video_node);
	}

	dev_set_drvdata(&pdev->dev, ctx);

	ret = devm_snd_soc_register_component(&pdev->dev, &xlnx_sdi_component,
					      snd_dai, 1);
	if (ret) {
		dev_err(&pdev->dev, "couldn't register codec DAI\n");
		return ret;
	}

	audio_reset_core(ctx->base, true);
	audio_reset_core(ctx->base, false);

	/*
	 * Run the extract core from here on, so ACTIVE_GRP -- and with it the
	 * audio_present attribute -- answers for the live input whether or not a
	 * capture is open.  The core only parses the audio packets already in the
	 * SDI stream; with no capture there is no DMA and nothing consumes them.
	 */
	if (ctx->mode == EXTRACT)
		audio_enable(ctx->base);

	dev_info(&pdev->dev, "xlnx sdi codec dai component registered\n");
	return 0;
}

static void xlnx_sdi_audio_remove(struct platform_device *pdev)
{
	struct dev_ctx *ctx = dev_get_drvdata(&pdev->dev);

	audio_disable(ctx->base);
	audio_reset_core(ctx->base, true);
}

static const struct of_device_id xlnx_sdi_audio_of_match[] = {
	{ .compatible = "xlnx,v-uhdsdi-audio-1.0"},
	{ .compatible = "xlnx,v-uhdsdi-audio-2.0"},
	{ }
};
MODULE_DEVICE_TABLE(of, xlnx_sdi_audio_of_match);

static struct platform_driver xlnx_sdi_audio_driver = {
	.driver = {
		.name = DRIVER_NAME,
		.of_match_table = xlnx_sdi_audio_of_match,
	},
	.probe = xlnx_sdi_audio_probe,
	.remove = xlnx_sdi_audio_remove,
};

module_platform_driver(xlnx_sdi_audio_driver);

MODULE_DESCRIPTION("xilinx sdi audio codec driver");
MODULE_AUTHOR("Maruthi Srinivas Bayyavarapu");
MODULE_LICENSE("GPL");
