/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Test-only wrapper around a streaming sensor. Captures go to the wrapped
 * sensor; its decoder is narrowed to SENSOR_CHAN_ACCEL_XYZ, as some real
 * three-axis drivers do, and a decode can be held to race a cancel.
 */

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor_data_types.h>
#include <zephyr/rtio/rtio.h>

#include "xyz_only_stream.h"

#define DT_DRV_COMPAT vnd_xyz_only_stream

/* The decoder and gate are shared static variables */
BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1);

struct xyz_only_stream_config {
	const struct device *sensor;
};

static const struct sensor_decoder_api *inner;
static struct k_sem *gate_reached;
static struct k_sem *gate_release;

void xyz_only_stream_set_decode_gate(struct k_sem *reached, struct k_sem *release)
{
	gate_reached = reached;
	gate_release = release;
}

static int xyz_only_get_frame_count(const uint8_t *buffer, struct sensor_chan_spec spec,
				    uint16_t *frame_count)
{
	if (spec.chan_type != SENSOR_CHAN_ACCEL_XYZ) {
		return -ENOTSUP;
	}

	return inner->get_frame_count(buffer, spec, frame_count);
}

static int xyz_only_get_size_info(struct sensor_chan_spec spec, size_t *base_size,
				  size_t *frame_size)
{
	if (spec.chan_type != SENSOR_CHAN_ACCEL_XYZ) {
		return -ENOTSUP;
	}

	return inner->get_size_info(spec, base_size, frame_size);
}

static int xyz_only_decode(const uint8_t *buffer, struct sensor_chan_spec spec, uint32_t *fit,
			   uint16_t max_count, void *data_out)
{
	struct k_sem *release = gate_release;
	uint16_t frames;

	if (release != NULL) {
		gate_release = NULL;
		k_sem_give(gate_reached);
		k_sem_take(release, K_FOREVER);
	}

	if (spec.chan_type != SENSOR_CHAN_ACCEL_XYZ) {
		return -ENOTSUP;
	}

	/* Like the generic RTIO decoder, an exhausted iterator is -EINVAL */
	if (inner->get_frame_count(buffer, spec, &frames) == 0 && *fit >= frames) {
		return -EINVAL;
	}

	return inner->decode(buffer, spec, fit, max_count, data_out);
}

static bool xyz_only_has_trigger(const uint8_t *buffer, enum sensor_trigger_type trigger)
{
	return inner->has_trigger(buffer, trigger);
}

static const struct sensor_decoder_api xyz_only_decoder = {
	.get_frame_count = xyz_only_get_frame_count,
	.get_size_info = xyz_only_get_size_info,
	.decode = xyz_only_decode,
	.has_trigger = xyz_only_has_trigger,
};

static int xyz_only_get_decoder(const struct device *dev,
				const struct sensor_decoder_api **decoder)
{
	ARG_UNUSED(dev);

	*decoder = &xyz_only_decoder;

	return 0;
}

static void xyz_only_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct xyz_only_stream_config *cfg = dev->config;
	const struct sensor_driver_api *api = cfg->sensor->api;

	api->submit(cfg->sensor, iodev_sqe);
}

static int xyz_only_init(const struct device *dev)
{
	const struct xyz_only_stream_config *cfg = dev->config;

	if (!device_is_ready(cfg->sensor)) {
		return -ENODEV;
	}

	return sensor_get_decoder(cfg->sensor, &inner);
}

static DEVICE_API(sensor, xyz_only_driver_api) = {
	.get_decoder = xyz_only_get_decoder,
	.submit = xyz_only_submit,
};

#define XYZ_ONLY_DEFINE(inst)								\
	static const struct xyz_only_stream_config xyz_only_config_##inst = {		\
		.sensor = DEVICE_DT_GET(DT_INST_PHANDLE(inst, sensor)),			\
	};										\
	DEVICE_DT_INST_DEFINE(inst, xyz_only_init, NULL, NULL,				\
			      &xyz_only_config_##inst, POST_KERNEL,			\
			      CONFIG_SENSOR_INIT_PRIORITY, &xyz_only_driver_api);

DT_INST_FOREACH_STATUS_OKAY(XYZ_ONLY_DEFINE)
