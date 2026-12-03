// SPDX-License-Identifier: GPL-2.0

#include <linux/i2c.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pwm.h>
#include <linux/slab.h>

#define GP7101_WRITE_DUTY_8BIT	0x03
#define GP7101_PERIOD_NS	1000000U
#define GP7101_MAX_DUTY		255

static int gp7101_apply(struct pwm_chip *chip, struct pwm_device *pwm,
			const struct pwm_state *state)
{
	struct i2c_client *client = to_i2c_client(chip->dev);
	u8 duty = 0;
	int ret;

	if (state->period != GP7101_PERIOD_NS ||
	    state->polarity != PWM_POLARITY_NORMAL)
		return -EINVAL;

	if (state->enabled)
		duty = DIV_ROUND_CLOSEST_ULL(state->duty_cycle * GP7101_MAX_DUTY,
					     GP7101_PERIOD_NS);

	ret = i2c_smbus_write_byte_data(client, GP7101_WRITE_DUTY_8BIT, duty);
	if (ret)
		dev_err_ratelimited(chip->dev, "failed to set duty cycle: %d\n", ret);

	return ret;
}

static const struct pwm_ops gp7101_pwm_ops = {
	.apply = gp7101_apply,
	.owner = THIS_MODULE,
};

static int gp7101_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct pwm_chip *chip;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_WRITE_BYTE_DATA))
		return -EOPNOTSUPP;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	/* The adapter pulls its backlight enable up until PWM is configured. */
	ret = i2c_smbus_write_byte_data(client, GP7101_WRITE_DUTY_8BIT, 0);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize PWM output\n");

	chip->dev = dev;
	chip->ops = &gp7101_pwm_ops;
	chip->base = -1;
	chip->npwm = 1;

	return devm_pwmchip_add(dev, chip);
}

static const struct of_device_id gp7101_of_match[] = {
	{ .compatible = "guestgood,gp7101" },
	{ }
};
MODULE_DEVICE_TABLE(of, gp7101_of_match);

static struct i2c_driver gp7101_driver = {
	.probe_new = gp7101_probe,
	.driver = {
		.name = "pwm-gp7101",
		.of_match_table = gp7101_of_match,
	},
};
module_i2c_driver(gp7101_driver);

MODULE_DESCRIPTION("GuestGood GP7101 I2C PWM converter");
MODULE_LICENSE("GPL");
