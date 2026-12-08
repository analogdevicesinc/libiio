/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/emul_sensor.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/generic_emul.h>
#include <zephyr/drivers/sensor_data_types.h>
#include <zephyr/rtio/rtio.h>
#include <zephyr/ztest.h>

#include <sensor_emul_generator.h>

#define RAMP_NODE  DT_NODELABEL(ramp_sensor)
#define EXTRA_NODE DT_NODELABEL(extra_sensor)
#define ENV_NODE   DT_NODELABEL(env_sensor)
#define PLAIN_NODE DT_NODELABEL(plain_sensor)
#define DEPTH      DT_PROP(RAMP_NODE, fifo_depth)
#define PERIOD_MS  (MSEC_PER_SEC / DT_PROP(RAMP_NODE, sampling_frequency))

/* Decoder output for up to n frames, extending the trailing readings[1] */
#define THREE_AXIS_DATA(n)                                                              \
	union {                                                                         \
		struct sensor_three_axis_data data;                                     \
		uint8_t size[sizeof(struct sensor_three_axis_data) +                    \
			     ((n) - 1) * sizeof(struct sensor_three_axis_sample_data)]; \
	}

#define Q31_DATA(n)                                                                     \
	union {                                                                         \
		struct sensor_q31_data data;                                            \
		uint8_t size[sizeof(struct sensor_q31_data) +                           \
			     ((n) - 1) * sizeof(struct sensor_q31_sample_data)];        \
	}

SENSOR_DT_STREAM_IODEV(ramp_iodev, RAMP_NODE,
		       {SENSOR_TRIG_FIFO_WATERMARK, SENSOR_STREAM_DATA_INCLUDE});
SENSOR_DT_STREAM_IODEV(extra_iodev, EXTRA_NODE,
		       {SENSOR_TRIG_FIFO_WATERMARK, SENSOR_STREAM_DATA_INCLUDE});
SENSOR_DT_STREAM_IODEV(env_iodev, ENV_NODE,
		       {SENSOR_TRIG_FIFO_WATERMARK, SENSOR_STREAM_DATA_INCLUDE});
SENSOR_DT_STREAM_IODEV(plain_iodev, PLAIN_NODE,
		       {SENSOR_TRIG_FIFO_WATERMARK, SENSOR_STREAM_DATA_INCLUDE});
RTIO_DEFINE_WITH_MEMPOOL(stream_rtio, 4, 4, 4, 128, 4);

static rtio_sqe_handle_t handle = RTIO_SQE_HANDLE_INVALID;

/* Consume one stream completion, returning its buffer */
static uint8_t *consume_buf(uint32_t *len)
{
	struct rtio_cqe *cqe = rtio_cqe_consume_block(&stream_rtio);
	uint8_t *buf = NULL;
	int res = cqe->result;

	if (res == 0) {
		res = rtio_cqe_get_mempool_buffer(&stream_rtio, cqe, &buf, len);
	}
	rtio_cqe_release(&stream_rtio, cqe);
	zassert_ok(res);

	return buf;
}

/* Decode every frame of @p chan in @p buf */
static uint16_t decode(const struct device *dev, const uint8_t *buf, enum sensor_channel chan,
		       void *out)
{
	const struct sensor_decoder_api *decoder;
	struct sensor_chan_spec spec = {chan, 0};
	uint32_t fit = 0;
	uint16_t frames;

	zassert_ok(sensor_get_decoder(dev, &decoder));
	zassert_ok(decoder->get_frame_count(buf, spec, &frames));
	zassert_true(frames > 0);
	zassert_equal(decoder->decode(buf, spec, &fit, DEPTH, out), frames);

	return frames;
}

/* Consume one stream completion and decode its accel axes */
static uint16_t consume(const struct device *dev, struct sensor_three_axis_data *out)
{
	uint32_t len;
	uint8_t *buf = consume_buf(&len);
	uint16_t frames = decode(dev, buf, SENSOR_CHAN_ACCEL_XYZ, out);

	rtio_release_buffer(&stream_rtio, buf, len);

	return frames;
}

/* Check @p frames of accel axes continue the ramp from @p next */
static uint32_t check_xyz(const struct sensor_three_axis_data *out, uint16_t frames,
			  uint32_t next)
{
	zassert_equal(out->shift, SENSOR_EMUL_RAMP_SHIFT);
	for (int f = 0; f < frames; f++, next++) {
		for (int a = 0; a < 3; a++) {
			zassert_equal(out->readings[f].values[a], SENSOR_EMUL_RAMP(next, a),
				      "sample %u axis %d", next, a);
		}
	}

	return next;
}

ZTEST(sensor_emul_generator, test_listed_sensor_streams_the_ramp)
{
	const struct device *dev = DEVICE_DT_GET(RAMP_NODE);
	THREE_AXIS_DATA(DEPTH) out;
	uint32_t next = 0;

	zassert_ok(sensor_stream(&ramp_iodev, &stream_rtio, NULL, &handle));

	/* From index 0, across a wrap */
	while (next <= SENSOR_EMUL_RAMP_MODULO) {
		uint16_t frames = consume(dev, &out.data);

		next = check_xyz(&out.data, frames, next);
	}

	zassert_equal(generic_emul_stream_overruns(EMUL_DT_GET(RAMP_NODE)), 0);
}

ZTEST(sensor_emul_generator, test_axis_follows_the_channel_list)
{
	static const enum sensor_channel chans[] = {
		SENSOR_CHAN_HUMIDITY,
		SENSOR_CHAN_AMBIENT_TEMP,
		SENSOR_CHAN_PRESS,
		SENSOR_CHAN_DIE_TEMP,
	};
	const struct device *dev = DEVICE_DT_GET(ENV_NODE);
	Q31_DATA(DEPTH) out;
	uint32_t next = 0, len;

	zassert_ok(sensor_stream(&env_iodev, &stream_rtio, NULL, &handle));

	/* Up to the last axis at the end of the ramp, its largest value */
	while (next <= SENSOR_EMUL_RAMP_MODULO) {
		uint8_t *buf = consume_buf(&len);
		uint16_t frames = 0;

		for (int a = 0; a < ARRAY_SIZE(chans); a++) {
			frames = decode(dev, buf, chans[a], &out);
			zassert_equal(out.data.shift, SENSOR_EMUL_RAMP_SHIFT);
			for (int f = 0; f < frames; f++) {
				zassert_equal(out.data.readings[f].value,
					      SENSOR_EMUL_RAMP(next + f, a), "sample %u axis %d",
					      next + f, a);
			}
		}
		rtio_release_buffer(&stream_rtio, buf, len);
		next += frames;
	}
}

ZTEST(sensor_emul_generator, test_other_channels_keep_their_set_values)
{
	const struct device *dev = DEVICE_DT_GET(EXTRA_NODE);
	struct sensor_chan_spec die = {SENSOR_CHAN_DIE_TEMP, 0};
	THREE_AXIS_DATA(DEPTH) xyz;
	Q31_DATA(DEPTH) temp;
	q31_t value = INT32_MAX / 2;
	uint32_t next = 0, len;

	zassert_ok(emul_sensor_backend_set_channel(EMUL_DT_GET(EXTRA_NODE), die, &value, 4));
	zassert_ok(sensor_stream(&extra_iodev, &stream_rtio, NULL, &handle));

	for (int i = 0; i < 4; i++) {
		uint8_t *buf = consume_buf(&len);
		uint16_t frames = decode(dev, buf, SENSOR_CHAN_ACCEL_XYZ, &xyz);

		zassert_equal(decode(dev, buf, SENSOR_CHAN_DIE_TEMP, &temp), frames);
		rtio_release_buffer(&stream_rtio, buf, len);

		next = check_xyz(&xyz.data, frames, next);
		zassert_equal(temp.data.shift, 4);
		for (int f = 0; f < frames; f++) {
			zassert_equal(temp.data.readings[f].value, value, "frame %d", f);
		}
	}

	zassert_equal(generic_emul_stream_overruns(EMUL_DT_GET(EXTRA_NODE)), 0);
}

ZTEST(sensor_emul_generator, test_unlisted_sensor_streams_set_values)
{
	const struct device *dev = DEVICE_DT_GET(PLAIN_NODE);
	struct sensor_chan_spec xyz = {SENSOR_CHAN_ACCEL_XYZ, 0};
	THREE_AXIS_DATA(DEPTH) out;
	q31_t value = INT32_MAX / 2;
	uint16_t frames;

	zassert_ok(emul_sensor_backend_set_channel(EMUL_DT_GET(PLAIN_NODE), xyz, &value, 4));
	zassert_ok(sensor_stream(&plain_iodev, &stream_rtio, NULL, &handle));

	frames = consume(dev, &out.data);
	zassert_equal(out.data.shift, 4);
	for (int f = 0; f < frames; f++) {
		for (int a = 0; a < 3; a++) {
			zassert_equal(out.data.readings[f].values[a], value, "frame %d axis %d",
				      f, a);
		}
	}
}

static void generator_after(void *unused)
{
	ARG_UNUSED(unused);

	/* Wait for the cancel to complete, and drop what is left */
	(void)rtio_sqe_cancel(&stream_rtio, handle);
	handle = RTIO_SQE_HANDLE_INVALID;
	k_msleep(2 * DEPTH * PERIOD_MS);

	for (struct rtio_cqe *cqe; (cqe = rtio_cqe_consume(&stream_rtio)) != NULL;) {
		uint8_t *buf;
		uint32_t len;

		if (cqe->result == 0 &&
		    rtio_cqe_get_mempool_buffer(&stream_rtio, cqe, &buf, &len) == 0) {
			rtio_release_buffer(&stream_rtio, buf, len);
		}
		rtio_cqe_release(&stream_rtio, cqe);
	}
}

ZTEST_SUITE(sensor_emul_generator, NULL, NULL, NULL, generator_after, NULL);
