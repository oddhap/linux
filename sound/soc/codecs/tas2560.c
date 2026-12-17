// SPDX-License-Identifier: GPL-2.0-only
/*
 * TI TAS2560 mono class-D smart amplifier, minimal ASoC codec driver.
 *
 * Register sequence taken from the Huawei BAH-W09 ("bach") downstream 4.9
 * driver, where it is the known-good setup for the four speaker amps:
 * PLL from BCLK, I2S, one channel per amp, no DSP/boost tables.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>

#define TAS2560_PAGE_LEN	128
#define TAS2560_REG(page, reg)	((page) * TAS2560_PAGE_LEN + (reg))

#define TAS2560_SW_RESET	TAS2560_REG(0, 1)
#define TAS2560_DEV_MODE	TAS2560_REG(0, 2)
#define TAS2560_SPK_CTRL	TAS2560_REG(0, 4)
#define TAS2560_PWR		TAS2560_REG(0, 7)
#define TAS2560_SR_CTRL1	TAS2560_REG(0, 8)
#define TAS2560_LOAD		TAS2560_REG(0, 9)
#define TAS2560_SR_CTRL2	TAS2560_REG(0, 13)
#define TAS2560_SR_CTRL3	TAS2560_REG(0, 14)
#define TAS2560_CLK_SEL		TAS2560_REG(0, 15)
#define TAS2560_PLL_J		TAS2560_REG(0, 16)
#define TAS2560_PLL_D_LSB	TAS2560_REG(0, 17)
#define TAS2560_PLL_D_MSB	TAS2560_REG(0, 18)
#define TAS2560_DAI_FMT		TAS2560_REG(0, 20)
#define TAS2560_ASI_CHANNEL	TAS2560_REG(0, 21)
#define TAS2560_ASI_OFFSET1	TAS2560_REG(0, 22)
#define TAS2560_ASI_CFG1	TAS2560_REG(0, 24)
#define TAS2560_CLK_ERR1	TAS2560_REG(0, 33)
#define TAS2560_FLAGS1		TAS2560_REG(0, 38)
#define TAS2560_FLAGS2		TAS2560_REG(0, 39)
#define TAS2560_PWRUP_FLAGS	TAS2560_REG(0, 42)
#define TAS2560_DR_BOOST2	TAS2560_REG(0, 60)
#define TAS2560_DR_BOOST1	TAS2560_REG(0, 73)
#define TAS2560_CLK_ERR2	TAS2560_REG(0, 80)
#define TAS2560_ID		TAS2560_REG(0, 125)
#define TAS2560_MAX_REG		TAS2560_REG(52, 127)

/* TAS2560_PWR values used by the downstream driver */
#define TAS2560_PWR_ACTIVE	0x40
#define TAS2560_PWR_MUTED	0x41
#define TAS2560_PWR_DOWN	0x01

#define TAS2560_PLL_FREQ	49152000

struct tas2560 {
	struct device *dev;
	struct regmap *regmap;
	struct gpio_desc *reset;
	struct regulator *vdd;
	bool right;		/* plays the right I2S channel */
	unsigned int slot_width;
	bool powered;
};

static const struct regmap_range_cfg tas2560_ranges[] = {
	{
		.range_min = 0,
		.range_max = TAS2560_MAX_REG,
		.selector_reg = 0,
		.selector_mask = 0xff,
		.selector_shift = 0,
		.window_start = 0,
		.window_len = TAS2560_PAGE_LEN,
	},
};

static const struct regmap_config tas2560_regmap = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = TAS2560_MAX_REG,
	.ranges = tas2560_ranges,
	.num_ranges = ARRAY_SIZE(tas2560_ranges),
	.cache_type = REGCACHE_NONE,
};

static int tas2560_program(struct tas2560 *tas)
{
	unsigned int width = tas->slot_width ?: 16;
	unsigned int bclk = 48000 * 2 * width;
	struct regmap *r = tas->regmap;

	/* PLL: P = 1, clock in = BCLK, J = 49.152 MHz / BCLK, D = 0 */
	regmap_write(r, TAS2560_CLK_SEL, 0x01);
	regmap_write(r, TAS2560_PLL_J, TAS2560_PLL_FREQ / bclk);
	regmap_write(r, TAS2560_PLL_D_LSB, 0);
	regmap_write(r, TAS2560_PLL_D_MSB, 0);
	regmap_write(r, TAS2560_PWR, TAS2560_PWR_MUTED);
	msleep(16);

	/* 48 kHz */
	regmap_write(r, TAS2560_SR_CTRL1, 0x01);
	regmap_write(r, TAS2560_SR_CTRL2, 0x08);
	regmap_write(r, TAS2560_SR_CTRL3, 0x10);

	regmap_write(r, TAS2560_DR_BOOST1, 0x0c);
	regmap_write(r, TAS2560_DR_BOOST2, 0x33);
	regmap_write(r, TAS2560_DEV_MODE, 0x02);
	regmap_write(r, TAS2560_LOAD, 0x83);
	regmap_write(r, TAS2560_ASI_CFG1, BIT(1));	/* tristate unused slots */

	/* I2S, word length: 0 = 16, 1 = 20, 2 = 24, 3 = 32 bit */
	regmap_write(r, TAS2560_DAI_FMT, width == 32 ? 3 : 0);
	regmap_write(r, TAS2560_ASI_CHANNEL, tas->right ? 1 : 0);
	/* offset counts from the selected channel's WS edge (1 = I2S delay) */
	regmap_write(r, TAS2560_ASI_OFFSET1, 1);

	regmap_write(r, TAS2560_CLK_ERR1, 0x0b);
	regmap_write(r, TAS2560_CLK_ERR2, 0x21);

	return 0;
}

static int tas2560_out_event(struct snd_soc_dapm_widget *w,
			     struct snd_kcontrol *k, int event)
{
	struct snd_soc_component *c = snd_soc_dapm_to_component(w->dapm);
	struct tas2560 *tas = snd_soc_component_get_drvdata(c);
	unsigned int pwr = 0, f1 = 0, f2 = 0, gain = 0;

	switch (event) {
	case SND_SOC_DAPM_POST_PMU:
		tas2560_program(tas);
		regmap_write(tas->regmap, TAS2560_PWR, TAS2560_PWR_MUTED);
		tas->powered = true;
		break;
	case SND_SOC_DAPM_PRE_PMD:
		regmap_read(tas->regmap, TAS2560_SPK_CTRL, &gain);
		regmap_write(tas->regmap, TAS2560_CLK_ERR1, 0x00);
		regmap_write(tas->regmap, TAS2560_PWR, TAS2560_PWR_MUTED);
		regmap_write(tas->regmap, TAS2560_PWR, TAS2560_PWR_DOWN);
		msleep(30);
		/*
		 * On bach the QUIN pair sometimes stays partly powered after
		 * the shutdown write (POWER_UP_FLAG 0xf0) and hisses. A
		 * software reset clears it; the gain is put back afterwards
		 * since the reset default is full gain.
		 */
		regmap_write(tas->regmap, TAS2560_SW_RESET, 0x01);
		msleep(5);
		regmap_write(tas->regmap, TAS2560_SPK_CTRL, gain);
		regmap_write(tas->regmap, TAS2560_PWR, TAS2560_PWR_DOWN);
		tas->powered = false;
		break;
	}

	regmap_read(tas->regmap, TAS2560_PWR, &pwr);
	regmap_read(tas->regmap, TAS2560_FLAGS1, &f1);
	regmap_read(tas->regmap, TAS2560_FLAGS2, &f2);
	regmap_read(tas->regmap, TAS2560_PWRUP_FLAGS, &gain);
	dev_dbg(tas->dev, "%s: pwr %02x flags %02x/%02x pwrup %02x\n",
		event == SND_SOC_DAPM_POST_PMU ? "on" : "off", pwr, f1, f2, gain);
	return 0;
}

static int tas2560_mute(struct snd_soc_dai *dai, int mute, int stream)
{
	struct tas2560 *tas = snd_soc_component_get_drvdata(dai->component);

	if (!tas->powered)
		return 0;

	if (!mute) {
		msleep(80);	/* downstream waits for the PLL before unmute */
		return regmap_write(tas->regmap, TAS2560_PWR, TAS2560_PWR_ACTIVE);
	}

	/*
	 * Stream stop: the I2S clock is still running here but is gone by
	 * the time DAPM powers the widget down, and an amp left powered
	 * without its clock crackles. Shut the class-D stage down now.
	 */
	regmap_write(tas->regmap, TAS2560_PWR, TAS2560_PWR_MUTED);
	msleep(10);
	return regmap_write(tas->regmap, TAS2560_PWR, TAS2560_PWR_DOWN);
}

static int tas2560_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	struct tas2560 *tas = snd_soc_component_get_drvdata(dai->component);
	unsigned int width = params_physical_width(params);

	if (params_rate(params) != 48000 || params_channels(params) != 2) {
		dev_err(tas->dev, "only 48 kHz stereo I2S is supported\n");
		return -EINVAL;
	}
	if (width != 16 && width != 32) {
		dev_err(tas->dev, "unsupported slot width %u\n", width);
		return -EINVAL;
	}
	tas->slot_width = width;
	return 0;
}

static int tas2560_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	if ((fmt & SND_SOC_DAIFMT_FORMAT_MASK) != SND_SOC_DAIFMT_I2S)
		return -EINVAL;
	if ((fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_CBC_CFC)
		return -EINVAL;
	return 0;
}

static const struct snd_soc_dai_ops tas2560_dai_ops = {
	.hw_params = tas2560_hw_params,
	.set_fmt = tas2560_set_fmt,
	.mute_stream = tas2560_mute,
	.no_capture_mute = 1,
};

static struct snd_soc_dai_driver tas2560_dai = {
	.name = "tas2560-amplifier",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S32_LE,
	},
	.ops = &tas2560_dai_ops,
};

/* SPK_CTRL[3:0]: class-D gain, downstream calls it the DAC volume */
static const struct snd_kcontrol_new tas2560_controls[] = {
	SOC_SINGLE("Speaker Driver Playback Volume", TAS2560_SPK_CTRL, 0, 15, 0),
};

static const struct snd_soc_dapm_widget tas2560_widgets[] = {
	SND_SOC_DAPM_AIF_IN("ASI", "Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_OUT_DRV_E("ClassD", SND_SOC_NOPM, 0, 0, NULL, 0,
			       tas2560_out_event,
			       SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("OUT"),
};

static const struct snd_soc_dapm_route tas2560_routes[] = {
	{ "ClassD", NULL, "ASI" },
	{ "OUT", NULL, "ClassD" },
};

static const struct snd_soc_component_driver tas2560_component = {
	.controls = tas2560_controls,
	.num_controls = ARRAY_SIZE(tas2560_controls),
	.dapm_widgets = tas2560_widgets,
	.num_dapm_widgets = ARRAY_SIZE(tas2560_widgets),
	.dapm_routes = tas2560_routes,
	.num_dapm_routes = ARRAY_SIZE(tas2560_routes),
	.idle_bias_on = 0,
	.endianness = 1,
};

static int tas2560_i2c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct tas2560 *tas;
	unsigned int id = 0;
	int ret;

	tas = devm_kzalloc(dev, sizeof(*tas), GFP_KERNEL);
	if (!tas)
		return -ENOMEM;
	tas->dev = dev;
	tas->right = of_property_read_bool(dev->of_node, "ti,right-channel");

	tas->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(tas->vdd))
		return dev_err_probe(dev, PTR_ERR(tas->vdd), "vdd\n");
	ret = regulator_enable(tas->vdd);
	if (ret)
		return ret;

	/* One reset line is shared by all four amplifiers on bach */
	tas->reset = devm_gpiod_get_optional(dev, "reset",
					     GPIOD_ASIS | GPIOD_FLAGS_BIT_NONEXCLUSIVE);
	if (IS_ERR(tas->reset)) {
		ret = PTR_ERR(tas->reset);
		goto err_vdd;
	}
	if (tas->reset && gpiod_get_raw_value_cansleep(tas->reset) == 0) {
		/* first amp to probe releases the shared reset */
		gpiod_direction_output(tas->reset, 1);
		msleep(5);
		gpiod_set_value_cansleep(tas->reset, 0);
		msleep(5);
	}

	tas->regmap = devm_regmap_init_i2c(client, &tas2560_regmap);
	if (IS_ERR(tas->regmap)) {
		ret = PTR_ERR(tas->regmap);
		goto err_vdd;
	}

	ret = regmap_write(tas->regmap, TAS2560_SW_RESET, 0x01);
	if (ret) {
		dev_err(dev, "no answer on I2C: %d\n", ret);
		goto err_vdd;
	}
	msleep(5);
	regmap_read(tas->regmap, TAS2560_ID, &id);
	regmap_write(tas->regmap, TAS2560_PWR, TAS2560_PWR_DOWN);
	/*
	 * The reset default (15) is painfully loud on bach; start at the
	 * lowest gain and let userspace raise it.
	 */
	regmap_update_bits(tas->regmap, TAS2560_SPK_CTRL, 0x0f, 0);
	dev_info(dev, "TAS2560 id 0x%02x, %s channel\n", id,
		 tas->right ? "right" : "left");

	i2c_set_clientdata(client, tas);
	ret = devm_snd_soc_register_component(dev, &tas2560_component,
					      &tas2560_dai, 1);
	if (ret)
		goto err_vdd;
	return 0;

err_vdd:
	regulator_disable(tas->vdd);
	return ret;
}

static void tas2560_i2c_remove(struct i2c_client *client)
{
	struct tas2560 *tas = i2c_get_clientdata(client);

	regmap_write(tas->regmap, TAS2560_PWR, TAS2560_PWR_DOWN);
	regulator_disable(tas->vdd);
}

static const struct of_device_id tas2560_of_match[] = {
	{ .compatible = "ti,tas2560" },
	{ }
};
MODULE_DEVICE_TABLE(of, tas2560_of_match);

static const struct i2c_device_id tas2560_i2c_id[] = {
	{ "tas2560" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, tas2560_i2c_id);

static struct i2c_driver tas2560_i2c_driver = {
	.driver = {
		.name = "tas2560",
		.of_match_table = tas2560_of_match,
	},
	.probe = tas2560_i2c_probe,
	.remove = tas2560_i2c_remove,
	.id_table = tas2560_i2c_id,
};
module_i2c_driver(tas2560_i2c_driver);

MODULE_DESCRIPTION("TI TAS2560 amplifier driver");
MODULE_LICENSE("GPL");
