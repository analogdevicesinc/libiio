/* SPDX-License-Identifier: MIT */
/*
 * libiio - Library for interfacing industrial I/O (IIO) devices
 *
 * Copyright (C) 2026 Analog Devices, Inc.
 */

#include <errno.h>
#include <iio/iio-lock.h>
#include <iio/iio.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_framework.h"
#include "test_helpers.h"

#define NB_THREADS 2
#define NB_ITERATIONS 2000
#define TEST_TIMEOUT_MS 30000

struct worker_data {
	const struct iio_attr *attr;
	const char *value;
	size_t value_len;
	bool write;
	int error;
};

struct watchdog_data {
	struct iio_mutex *lock;
	struct iio_cond *cond;
	bool finished;
};

static int attr_worker(void *d)
{
	struct worker_data *data = d;
	char buf[1024];
	unsigned int i;

	for (i = 0; i < NB_ITERATIONS; i++) {
		ssize_t ret;

		if (data->write)
			ret = iio_attr_write_raw(data->attr, data->value, data->value_len);
		else
			ret = iio_attr_read_raw(data->attr, buf, sizeof(buf));

		if (ret < 0) {
			data->error = (int)ret;
			break;
		}
	}

	return 0;
}

static int watchdog(void *d)
{
	struct watchdog_data *data = d;
	int ret;

	iio_mutex_lock(data->lock);
	while (!data->finished) {
		ret = iio_cond_wait(data->cond, data->lock, TEST_TIMEOUT_MS);
		if (ret) {
			iio_mutex_unlock(data->lock);
			fprintf(stderr, "FAIL: concurrent attribute test hung\n");
			fflush(stderr);
			_Exit(EXIT_FAILURE);
		}
	}
	iio_mutex_unlock(data->lock);

	return 0;
}

static const struct iio_attr *find_readable_attr(struct iio_context *ctx)
{
	char buf[1024];
	unsigned int i, j, k;

	for (i = 0; i < iio_context_get_devices_count(ctx); i++) {
		const struct iio_device *dev = iio_context_get_device(ctx, i);

		for (j = 0; j < iio_device_get_attrs_count(dev); j++) {
			const struct iio_attr *attr = iio_device_get_attr(dev, j);

			if (iio_attr_read_raw(attr, buf, sizeof(buf)) >= 0)
				return attr;
		}

		for (j = 0; j < iio_device_get_channels_count(dev); j++) {
			const struct iio_channel *chn = iio_device_get_channel(dev, j);

			for (k = 0; k < iio_channel_get_attrs_count(chn); k++) {
				const struct iio_attr *attr = iio_channel_get_attr(chn, k);

				if (iio_attr_read_raw(attr, buf, sizeof(buf)) >= 0)
					return attr;
			}
		}
	}

	return NULL;
}

static const struct iio_attr *find_writable_attr(
		struct iio_context *ctx, char *value, size_t *value_len)
{
	char buf[1024];
	unsigned int i, j, k;

	for (i = 0; i < iio_context_get_devices_count(ctx); i++) {
		const struct iio_device *dev = iio_context_get_device(ctx, i);
		const struct iio_attr *attr;
		const struct iio_channel *chn;
		ssize_t ret;

		for (j = 0; j < iio_device_get_attrs_count(dev); j++) {
			attr = iio_device_get_attr(dev, j);
			ret = iio_attr_read_raw(attr, buf, sizeof(buf));
			if (ret <= 0 || (size_t)ret > sizeof(buf))
				continue;
			if (iio_attr_write_raw(attr, buf, (size_t)ret) < 0)
				continue;

			memcpy(value, buf, (size_t)ret);
			*value_len = (size_t)ret;
			return attr;
		}

		for (j = 0; j < iio_device_get_channels_count(dev); j++) {
			chn = iio_device_get_channel(dev, j);

			for (k = 0; k < iio_channel_get_attrs_count(chn); k++) {
				attr = iio_channel_get_attr(chn, k);
				ret = iio_attr_read_raw(attr, buf, sizeof(buf));
				if (ret <= 0 || (size_t)ret > sizeof(buf))
					continue;
				if (iio_attr_write_raw(attr, buf, (size_t)ret) < 0)
					continue;

				memcpy(value, buf, (size_t)ret);
				*value_len = (size_t)ret;
				return attr;
			}
		}
	}

	return NULL;
}

TEST_FUNCTION(attr_concurrent_ops)
{
	struct iio_context *ctx = create_test_context("TESTS_API_URI", "local:", NULL);
	struct worker_data data[NB_THREADS] = { 0 };
	struct watchdog_data watchdog_data = { 0 };
	struct iio_thrd *thrds[NB_THREADS];
	struct iio_thrd *watchdog_thrd;
	const struct iio_attr *attr, *write_attr = NULL;
	char write_value[1024];
	size_t write_len = 0;
	unsigned int created = 0, i;
	bool create_failed = false;

	if (!ctx) {
		DEBUG_PRINT("  SKIP: No test context available\n");
		TEST_ASSERT(true, "Concurrent attribute test skipped");
		return;
	}

	attr = find_readable_attr(ctx);
	if (!attr) {
		DEBUG_PRINT("  SKIP: No readable attribute found\n");
		TEST_ASSERT(true, "Concurrent attribute test skipped");
		iio_context_destroy(ctx);
		return;
	}

	/* Only write back attribute values on explicitly selected test
	 * contexts; a default local context may be real hardware. */
	if (getenv("TESTS_API_URI"))
		write_attr = find_writable_attr(ctx, write_value, &write_len);

	watchdog_data.lock = iio_mutex_create();
	watchdog_data.cond = iio_cond_create();
	if (iio_err(watchdog_data.lock) || iio_err(watchdog_data.cond)) {
		TEST_ASSERT(false, "Should create watchdog synchronization primitives");
		if (!iio_err(watchdog_data.cond))
			iio_cond_destroy(watchdog_data.cond);
		if (!iio_err(watchdog_data.lock))
			iio_mutex_destroy(watchdog_data.lock);
		iio_context_destroy(ctx);
		return;
	}

	watchdog_thrd = iio_thrd_create(watchdog, &watchdog_data, "attr-watchdog");
	if (iio_err(watchdog_thrd)) {
		TEST_ASSERT(false, "Should create watchdog thread");
		iio_cond_destroy(watchdog_data.cond);
		iio_mutex_destroy(watchdog_data.lock);
		iio_context_destroy(ctx);
		return;
	}

	for (i = 0; i < NB_THREADS; i++) {
		data[i].attr = attr;

		if (write_attr && i == NB_THREADS - 1) {
			data[i].attr = write_attr;
			data[i].value = write_value;
			data[i].value_len = write_len;
			data[i].write = true;
		}

		thrds[i] = iio_thrd_create(attr_worker, &data[i], "attr-worker");
		if (iio_err(thrds[i])) {
			create_failed = true;
			break;
		}
		created++;
	}

	for (i = 0; i < created; i++)
		iio_thrd_join_and_destroy(thrds[i]);

	TEST_ASSERT(!create_failed, "Should create all worker threads");
	for (i = 0; i < created; i++)
		TEST_ASSERT_EQ(data[i].error, 0,
				data[i].write ? "Concurrent attribute write should succeed"
					      : "Concurrent attribute read should succeed");

	iio_context_destroy(ctx);

	iio_mutex_lock(watchdog_data.lock);
	watchdog_data.finished = true;
	iio_cond_signal(watchdog_data.cond);
	iio_mutex_unlock(watchdog_data.lock);
	iio_thrd_join_and_destroy(watchdog_thrd);

	iio_cond_destroy(watchdog_data.cond);
	iio_mutex_destroy(watchdog_data.lock);
}

int main(void)
{
	DEBUG_PRINT("=== libiio Attribute Thread Tests ===\n\n");

	RUN_TEST(attr_concurrent_ops);

	TEST_SUMMARY();
	return 0;
}
