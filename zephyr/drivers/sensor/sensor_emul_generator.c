/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT iio_sensor_emul_generator

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/emul_sensor.h>
#include <zephyr/drivers/sensor/generic_emul.h>
#include <zephyr/logging/log.h>

#include <sensor_emul_generator.h>

LOG_MODULE_REGISTER(sensor_emul_generator, CONFIG_SENSOR_LOG_LEVEL);

BUILD_ASSERT(CONFIG_SENSOR_EMUL_GENERATOR_INIT_PRIORITY > CONFIG_SENSOR_INIT_PRIORITY,
	     "the generator must init after the sensors");

struct generator_config {
	const struct emul *const *sensors;
	size_t num_sensors;
	const uint16_t *channels;
	size_t num_channels;
};

static int generator_sample(const struct emul *target, struct sensor_chan_spec ch, uint32_t seq,
			    q31_t *value, void *user_data)
{
	const struct generator_config *config = user_data;

	ARG_UNUSED(target);

	/* The axis is the channel's index in sensor-channels */
	for (size_t i = 0; i < config->num_channels; i++) {
		if (config->channels[i] == ch.chan_type) {
			*value = SENSOR_EMUL_RAMP(seq, i);
			break;
		}
	}

	/* Other channels keep their set values */
	return 0;
}

static int generator_init(const struct device *dev)
{
	const struct generator_config *config = dev->config;
	q31_t zero = 0;
	int err;

	for (size_t i = 0; i < config->num_sensors; i++) {
		const struct emul *emul = config->sensors[i];

		if (!device_is_ready(emul->dev)) {
			LOG_ERR("%s not ready", emul->dev->name);
			return -ENODEV;
		}

		/* A stream carries the channels that have been set */
		for (size_t c = 0; c < config->num_channels; c++) {
			struct sensor_chan_spec ch = {config->channels[c], 0};

			err = emul_sensor_backend_set_channel(emul, ch, &zero,
							      SENSOR_EMUL_RAMP_SHIFT);
			if (err < 0) {
				LOG_ERR("Error setting %s channel %u", emul->dev->name,
					config->channels[c]);
				return err;
			}
		}

		generic_emul_set_sample_source(emul, generator_sample, (void *)config);
	}

	return 0;
}

#define SENSOR_EMUL_GENERATOR_CHECK(node_id, prop, idx)					\
	BUILD_ASSERT(DT_NODE_HAS_COMPAT(DT_PHANDLE_BY_IDX(node_id, prop, idx),		\
					zephyr_generic_emul_sensor) &&			\
		     DT_NODE_HAS_PROP(DT_PHANDLE_BY_IDX(node_id, prop, idx),		\
				      sampling_frequency),				\
		     "sensors must be streaming generic sensor emulators");

/* As generic_emul streams them */
#define SENSOR_EMUL_GENERATOR_STREAMS(chan)						\
	((chan) < SENSOR_CHAN_ALL && !SENSOR_CHANNEL_3_AXIS(chan) &&			\
	 (chan) != SENSOR_CHAN_PROX && (chan) != SENSOR_CHAN_GAUGE_CYCLE_COUNT)

#define SENSOR_EMUL_GENERATOR_CHANNEL_CHECK(node_id, prop, idx)				\
	BUILD_ASSERT(SENSOR_EMUL_GENERATOR_STREAMS(DT_PROP_BY_IDX(node_id, prop, idx)),	\
		     "sensor-channels must be single channels a stream carries");

#define SENSOR_EMUL_GENERATOR_SENSOR(node_id, prop, idx)				\
	EMUL_DT_GET(DT_PHANDLE_BY_IDX(node_id, prop, idx))

#define SENSOR_EMUL_GENERATOR_INIT(inst)						\
DT_INST_FOREACH_PROP_ELEM(inst, sensors, SENSOR_EMUL_GENERATOR_CHECK)			\
DT_INST_FOREACH_PROP_ELEM(inst, sensor_channels, SENSOR_EMUL_GENERATOR_CHANNEL_CHECK)	\
BUILD_ASSERT(DT_INST_PROP_LEN(inst, sensor_channels) <= SENSOR_EMUL_RAMP_AXES,		\
	     "too many sensor-channels for the ramp");					\
											\
static const struct emul *const sensors_##inst[] = {					\
	DT_INST_FOREACH_PROP_ELEM_SEP(inst, sensors, SENSOR_EMUL_GENERATOR_SENSOR, (,))	\
};											\
											\
static const uint16_t channels_##inst[] = DT_INST_PROP(inst, sensor_channels);		\
											\
static const struct generator_config generator_config_##inst = {			\
	.sensors = sensors_##inst,							\
	.num_sensors = ARRAY_SIZE(sensors_##inst),					\
	.channels = channels_##inst,							\
	.num_channels = ARRAY_SIZE(channels_##inst),					\
};											\
											\
DEVICE_DT_INST_DEFINE(inst, generator_init, NULL, NULL,					\
	&generator_config_##inst,							\
	POST_KERNEL, CONFIG_SENSOR_EMUL_GENERATOR_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(SENSOR_EMUL_GENERATOR_INIT)
