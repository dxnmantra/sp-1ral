/*
 * sp1-sim PWM model (sprl,pwm-sim): keeps period/pulse per channel and reports each
 * change to sprl_sim_pwm_changed() (the sim bridge, docs/CONTRACTS.md §7).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define DT_DRV_COMPAT sprl_pwm_sim

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/pwm.h>

#define PWM_SIM_CHANNELS 4
#define PWM_SIM_HZ       16000000u /* nRF52840 PWM base clock */

struct pwm_sim_data {
	uint32_t period[PWM_SIM_CHANNELS];
	uint32_t pulse[PWM_SIM_CHANNELS];
};

__weak void sprl_sim_pwm_changed(const struct device *dev, uint32_t channel,
				 uint32_t period_cycles, uint32_t pulse_cycles)
{
}

static int pwm_sim_set_cycles(const struct device *dev, uint32_t channel,
			      uint32_t period_cycles, uint32_t pulse_cycles, pwm_flags_t flags)
{
	struct pwm_sim_data *d = dev->data;

	ARG_UNUSED(flags);
	if (channel >= PWM_SIM_CHANNELS || pulse_cycles > period_cycles) {
		return -EINVAL;
	}
	if (d->period[channel] != period_cycles || d->pulse[channel] != pulse_cycles) {
		d->period[channel] = period_cycles;
		d->pulse[channel] = pulse_cycles;
		sprl_sim_pwm_changed(dev, channel, period_cycles, pulse_cycles);
	}
	return 0;
}

static int pwm_sim_get_cycles_per_sec(const struct device *dev, uint32_t channel,
				      uint64_t *cycles)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel);
	*cycles = PWM_SIM_HZ;
	return 0;
}

static DEVICE_API(pwm, pwm_sim_api) = {
	.set_cycles = pwm_sim_set_cycles,
	.get_cycles_per_sec = pwm_sim_get_cycles_per_sec,
};

#define PWM_SIM_DEFINE(n)                                                                  \
	static struct pwm_sim_data pwm_sim_data_##n;                                       \
	DEVICE_DT_INST_DEFINE(n, NULL, NULL, &pwm_sim_data_##n, NULL, POST_KERNEL,         \
			      CONFIG_PWM_INIT_PRIORITY, &pwm_sim_api);

DT_INST_FOREACH_STATUS_OKAY(PWM_SIM_DEFINE)
