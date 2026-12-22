/* SPDX-License-Identifier: MIT */
/*
 * libiio - Library for interfacing industrial I/O (IIO) devices
 *
 * Copyright (C) 2026 Analog Devices, Inc.
 */

#include <iio/iio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_framework.h"

#ifdef TESTS_XMLS_DIR
#define PARENT_FIXTURE TESTS_XMLS_DIR "/parent.xml"

static struct iio_context *open_fixture(const char *uri)
{
	struct iio_context *ctx = iio_create_context(NULL, uri);
	int err = iio_err(ctx);

	if (err)
		DEBUG_PRINT("  INFO: iio_create_context(\"%s\") returned %d\n", uri, err);

	TEST_ASSERT(!err, "Parent fixture can be opened");

	return err ? NULL : ctx;
}

static const struct iio_channel *find_chn(const struct iio_device *dev, const char *id, bool output)
{
	const struct iio_channel *chn = iio_device_find_channel(dev, id, output);

	TEST_ASSERT_PTR_NOT_NULL(chn, "Fixture channel exists");

	return chn;
}

static void check_parent(const struct iio_device *dev, const char *id, bool output,
		const char *parent_id, bool parent_output, const char *message)
{
	const struct iio_channel *chn = find_chn(dev, id, output);
	const struct iio_channel *parent;

	if (!chn)
		return;

	parent = iio_channel_get_parent(chn);

	if (!parent_id) {
		TEST_ASSERT_PTR_NULL(parent, message);
		return;
	}

	TEST_ASSERT_PTR_NOT_NULL(parent, message);
	if (!parent)
		return;

	TEST_ASSERT_STR_EQ(iio_channel_get_id(parent), parent_id, message);
	TEST_ASSERT_EQ(iio_channel_is_output(parent), parent_output, message);
	TEST_ASSERT(iio_channel_get_device(parent) == dev, "Parent belongs to the same device");
}

static void check_parents(const struct iio_context *ctx)
{
	const struct iio_device *dev = ctx ? iio_context_find_device(ctx, "iio:device0") : NULL;

	TEST_ASSERT_PTR_NOT_NULL(dev, "Fixture device exists");
	if (!dev)
		return;

	check_parent(dev, "altvoltage0", true, NULL, false, "Top-level channel has no parent");
	check_parent(dev, "altvoltage1", true, "altvoltage0", true,
			"Parent can be described after its subchannel");
	check_parent(dev, "altvoltage2", true, "altvoltage0", true,
			"Parent with an explicit, identical direction");
	check_parent(dev, "altvoltage10", true, "altvoltage1", true,
			"Subchannel can have a parent");
	check_parent(dev, "voltage0", false, "altvoltage0", true,
			"Parent can have a different direction");
	check_parent(dev, "voltage0", true, "voltage0", false,
			"Parent with the same ID and a different direction");
	check_parent(dev, "voltage1", false, NULL, false, "Channel without parent attribute");
	check_parent(dev, "voltage2", false, NULL, false,
			"Parent has the direction of the channel by default");
	check_parent(dev, "voltage3", false, NULL, false, "Unknown parent is ignored");
	check_parent(dev, "voltage4", false, NULL, false, "Channel cannot be its own parent");
}

#endif /* TESTS_XMLS_DIR */

TEST_FUNCTION(parent_xml)
{
#ifdef TESTS_XMLS_DIR
	struct iio_context *ctx = open_fixture("xml:" PARENT_FIXTURE);
	struct iio_context *ctx2;
	char *xml, *uri;
	size_t uri_len;

	if (!ctx)
		return;

	check_parents(ctx);

	xml = iio_context_get_xml(ctx);
	TEST_ASSERT(!iio_err(xml), "Context XML can be generated");
	if (iio_err(xml))
		goto out;

	TEST_ASSERT(strstr(xml, "<channel id=\"altvoltage1\" label=\"profile0\" parent=\"altvoltage0\" type=\"output\"") !=
					NULL,
			"Parent with the same direction is described without its type");
	TEST_ASSERT(strstr(xml, "<channel id=\"voltage0\" parent=\"altvoltage0\" parent-type=\"output\" type=\"input\"") !=
					NULL,
			"Parent with a different direction is described with its type");

	uri_len = strlen(xml) + sizeof("xml:");
	uri = malloc(uri_len);
	if (uri)
		snprintf(uri, uri_len, "xml:%s", xml);
	free(xml);

	TEST_ASSERT_PTR_NOT_NULL(uri, "URI can be allocated");
	if (!uri)
		goto out;

	ctx2 = iio_create_context(NULL, uri);
	free(uri);

	TEST_ASSERT(!iio_err(ctx2), "Generated XML can be parsed back");
	if (!iio_err(ctx2)) {
		check_parents(ctx2);
		iio_context_destroy(ctx2);
	}
out:
	iio_context_destroy(ctx);
#else
	DEBUG_PRINT("  SKIP: TESTS_XMLS_DIR not defined\n");
	TEST_ASSERT(true, "Parent XML test skipped");
#endif
}

TEST_FUNCTION(parent_emu)
{
#if defined(TESTS_XMLS_DIR) && defined(TESTS_WITH_EMU)
	struct iio_context *ctx = open_fixture("emu:" PARENT_FIXTURE);

	if (!ctx)
		return;

	check_parents(ctx);
	iio_context_destroy(ctx);
#else
	DEBUG_PRINT("  SKIP: EMU backend or TESTS_XMLS_DIR not available\n");
	TEST_ASSERT(true, "Parent EMU test skipped");
#endif
}

int main(void)
{
	DEBUG_PRINT("=== libiio Channel Parent Tests ===\n\n");

	RUN_TEST(parent_xml);
	RUN_TEST(parent_emu);

	TEST_SUMMARY();
	return 0;
}
