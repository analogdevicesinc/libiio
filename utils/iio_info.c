// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * iio_info - Part of Industrial I/O (IIO) utilities
 *
 * Copyright (C) 2014-2026 Analog Devices, Inc.
 * Author: Paul Cercueil <paul.cercueil@analog.com>
 * */

#include <errno.h>
#include <getopt.h>
#include <iio/iio-backend.h>
#include <iio/iio-debug.h>
#include <iio/iio.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* For isatty() */
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "iio_common.h"

#define MY_NAME "iio_info"

#ifdef _WIN32
#define snprintf sprintf_s
#define isatty _isatty
#endif

static struct iio_context *ctx;

static const struct option options[] = {
	{ "read-debug-attr", no_argument, NULL, 'd' },
	{ "no-read-attr", no_argument, NULL, 'n' },
	{ 0, 0, 0, 0 },
};

static const char *options_descriptions[] = {
	("\t[-u <uri>]"),
	("Read and print the value of debug attributes."),
	("Do not read or print the value of regular attributes."),
};

static int dev_is_buffer_capable(const struct iio_device *dev)
{
	const struct iio_channel *chn;
	unsigned int i;

	for (i = 0; i < iio_device_get_channels_count(dev); i++) {
		chn = iio_device_get_channel(dev, i);

		if (iio_channel_is_scan_element(chn))
			return true;
	}

	return false;
}

#define MY_OPTS "dn"

static bool colors;

#ifndef _MSC_BUILD
#define FMT_ERR "\e[1;31mERROR: %s\e[0m"
#define FMT_DEV "\e[1;32m%s\e[0m"
#define FMT_CHN "\e[0;33m%s\e[0m"
#define FMT_ATTR "\e[1;34m%s\e[0m"
#define FMT_BUF "\e[0;36m%s\e[0m"
#else
/* MSVC doesn't like escape codes. But those will never be used anyway,
 * as color support is disabled when building with MSVC. */
#define FMT_ERR "%s"
#define FMT_DEV "%s"
#define FMT_CHN "%s"
#define FMT_ATTR "%s"
#define FMT_BUF "%s"
#endif

/* Keeps Codacy happy */
#define print_fmt(fmt, ...) printf(fmt, __VA_ARGS__) /* Flawfinder: ignore */

static void print_attr(const struct iio_attr *attr, unsigned int level, unsigned int idx,
		bool read_sysfs_attr, bool read_debug_attr)
{
	char buf[BUF_SIZE];
	const char *name, *fn, *value;
	ssize_t ret = 0;
	char **available_list;
	size_t available_count, i;
	double min, step, max;

	printf("%.*sattr %2u: ", level, "\t\t\t\t", idx);

	name = iio_attr_get_name(attr);
	fn = iio_attr_get_filename(attr);

	if (colors)
		print_fmt(FMT_ATTR, name);
	else
		printf("%s", name);

	if (strcmp(name, fn))
		printf(" (%s)", fn);

	/*
	 * Depending on command line options, we may or may not read and print
	 * the value of the attribute. Context attributes are always printed.
	 * Sysfs attributes (device, channel, buffer) are controlled by the -n
	 * option. Debug attributes are controlled by the -d option.
	 */
	if (attr->type != IIO_ATTR_TYPE_CONTEXT &&
			((!read_sysfs_attr && attr->type != IIO_ATTR_TYPE_DEBUG) ||
					(!read_debug_attr && attr->type == IIO_ATTR_TYPE_DEBUG))) {
		printf("\n");
		return;
	}

	buf[BUF_SIZE - 1] = '\0';
	value = iio_attr_get_static_value(attr);
	if (value) {
		printf(" value: %s\n", value);
	} else {
		ret = iio_attr_get_available(attr, &available_list, &available_count);
		if (ret == 0) {
			printf(" options:");
			for (i = 0; i < available_count; i++) {
				printf(" %s", available_list[i]);
			}
			printf("\n");
			iio_available_list_free(available_list, available_count);
		} else if (ret == -EOPNOTSUPP) {
			ret = iio_attr_get_range(attr, &min, &step, &max);
			if (ret == 0)
				printf(" range: [min: %g step: %g max: %g]\n", min, step, max);
		} else if (ret == -ENXIO) {
			ret = iio_attr_read_raw(attr, buf, sizeof(buf) - 1);
			if (ret >= 0)
				printf(" value: %s\n", buf);
		}
	}

	if (ret < 0) {
		iio_strerror((int)ret, buf, sizeof(buf));
		if (colors)
			print_fmt(" value: " FMT_ERR "\n", buf);
		else
			printf(" value: ERROR: %s\n", buf);
	}
}

static const char *const fwu_status_names[] = {
	[IIO_FWU_IDLE] = "idle",
	[IIO_FWU_RECEIVING] = "receiving",
	[IIO_FWU_PREPARING] = "preparing",
	[IIO_FWU_TRANSFERRING] = "transferring",
	[IIO_FWU_PROGRAMMING] = "programming",
};

static void print_fwu(const struct iio_device *dev, unsigned int idx, bool read_sysfs_attr)
{
	const struct iio_attr *err_attr = iio_device_get_fwu_attr(dev, idx, IIO_FWU_FILE_ERROR);
	const char *id = iio_device_get_fwu_id(dev, idx);
	enum iio_fwu_status status;
	uint64_t remaining;
	char buf[256];
	ssize_t ret;

	printf("\t\t\tfwu %2u: ", idx);
	if (colors)
		print_fmt(FMT_ATTR, id);
	else
		printf("%s", id);

	if (!read_sysfs_attr) {
		printf("\n");
		return;
	}

	ret = iio_device_fwu_get_status(dev, id, &status, &remaining);
	if (ret < 0) {
		iio_strerror((int)ret, buf, sizeof(buf));
		if (colors)
			print_fmt(" status: " FMT_ERR "\n", buf);
		else
			printf(" status: ERROR: %s\n", buf);
		return;
	}

	printf(" status: %s (%" PRIu64 " bytes remaining)", fwu_status_names[status], remaining);

	ret = iio_attr_read_raw(err_attr, buf, sizeof(buf));
	if (ret > 0 && buf[0]) {
		if (colors)
			print_fmt(" last " FMT_ERR, buf);
		else
			printf(" last ERROR: %s", buf);
	}

	printf("\n");
}

static void print_buffer(const struct iio_buffer *buf, unsigned int buf_idx, bool read_sysfs_attr,
		bool read_debug_attr)
{
	unsigned int nb_scans, nb_attrs, i;
	const char *type_name;

	if (iio_buffer_is_output(buf))
		type_name = "output";
	else
		type_name = "input";

	if (colors) {
		char buf[20];

		snprintf(buf, sizeof(buf), "buffer%u", buf_idx);
		print_fmt("\t\t\t" FMT_BUF ":  (" FMT_BUF ")\n", buf, type_name);
	} else {
		printf("\t\t\tbuffer%u: (%s)\n", buf_idx, type_name);
	}

	nb_scans = iio_buffer_get_scan_elements_count(buf);
	printf("\t\t\t%u scan elements found:\n", nb_scans);
	for (i = 0; i < nb_scans; i++) {
		const struct iio_channel *se = iio_buffer_get_scan_element(buf, i);

		printf("\t\t\t\tScan element %u: %s (%s)\n", i, iio_channel_get_id(se),
				iio_channel_is_output(se) ? "output" : "input");
	}

	nb_attrs = iio_buffer_get_attrs_count(buf);
	printf("\t\t\t%u buffer attributes found:\n", nb_attrs);
	for (i = 0; i < nb_attrs; i++) {
		const struct iio_attr *attr = iio_buffer_get_attr(buf, i);

		print_attr(attr, 4, i, read_sysfs_attr, read_debug_attr);
	}
}

static void print_channel(const struct iio_channel *chn)
{
	const struct iio_data_format *format;
	const struct iio_channel *parent;
	const char *type_name, *name, *label;
	char sign, repeat[12];

	if (iio_channel_is_output(chn))
		type_name = "output";
	else
		type_name = "input";

	name = iio_channel_get_name(chn);
	label = iio_channel_get_label(chn);
	if (colors) {
		print_fmt("\t\t\t" FMT_CHN ": " FMT_CHN, iio_channel_get_id(chn), name ? name : "");
	} else {
		printf("\t\t\t%s: %s", iio_channel_get_id(chn), name ? name : "");
	}

	if (label)
		printf(" (label: %s)", label);

	parent = iio_channel_get_parent(chn);
	if (parent) {
		if (iio_channel_is_output(parent) != iio_channel_is_output(chn))
			printf(" (parent: %s %s)",
					iio_channel_is_output(parent) ? "output" : "input",
					iio_channel_get_id(parent));
		else
			printf(" (parent: %s)", iio_channel_get_id(parent));
	}

	if (colors) {
		print_fmt(" (" FMT_CHN, type_name);
	} else {
		printf(" (%s", type_name);
	}

	if (iio_channel_get_type(chn) == IIO_CHAN_TYPE_UNKNOWN) {
		if (colors)
			print_fmt(", " FMT_ERR, "iio_channel_get_type() = UNKNOWN");
		else
			printf(", ERROR: iio_channel_get_type() = UNKNOWN");
	}

	if (iio_channel_is_scan_element(chn)) {
		format = iio_channel_get_data_format(chn);
		sign = format->is_float ? 'f' : (format->is_signed ? 's' : 'u');

		repeat[0] = '\0';

		if (format->is_fully_defined)
			sign += 'A' - 'a';

		if (format->repeat > 1)
			snprintf(repeat, sizeof(repeat), "X%u", format->repeat);

		printf(", index: %lu, format: %ce:%c%u/%u%s>>%u)\n", iio_channel_get_index(chn),
				format->is_be ? 'b' : 'l', sign, format->bits, format->length,
				repeat, format->shift);
	} else {
		printf(")\n");
	}
}

int main(int argc, char **argv)
{
	char **argw;
	const struct iio_device *dev, *trig;
	const struct iio_channel *ch;
	const char *name, *label;
	unsigned int i, j, k, nb_devices, nb_channels, nb_ctx_attrs, nb_attrs, nb_buffers;
	struct iio_channels_mask *mask;
	const struct iio_attr *attr;
	struct iio_buffer *buffer;
	struct iio_event_stream *stream;
	struct option *opts;
	int c, ret = EXIT_FAILURE;
	bool read_sysfs_attr = true;
	bool read_debug_attr = false;

#ifndef _MSC_BUILD
	colors = isatty(STDOUT_FILENO) == 1;
#endif

	argw = dup_argv(MY_NAME, argc, argv);

	ctx = handle_common_opts(
			MY_NAME, argc, argw, MY_OPTS, options, options_descriptions, NULL, &ret);
	opts = add_common_options(options);
	if (!opts) {
		fprintf(stderr, "Failed to add common options\n");
		return EXIT_FAILURE;
	}
	while ((c = getopt_long(argc, argw, "+" COMMON_OPTIONS MY_OPTS, /* Flawfinder: ignore */
				opts, NULL)) != -1) {
		switch (c) {
			/* All these are handled in the common */
		case 'h':
		case 'V':
		case 'u':
		case 'T':
			break;
		case 'd':
			read_debug_attr = true;
			break;
		case 'n':
			read_sysfs_attr = false;
			break;
		case 'S':
		case 'a':
			if (!optarg && argc > optind && argw[optind] != NULL &&
					argw[optind][0] != '-')
				optind++;
			break;
		case '?':
			printf("Unknown argument '%c'\n", c);
			return EXIT_FAILURE;
		}
	}
	free(opts);

	if (optind != argc) {
		fprintf(stderr, "Incorrect number of arguments.\n\n");
		usage(MY_NAME, options, options_descriptions);
		return EXIT_FAILURE;
	}

	if (!ctx)
		return ret;

	version(MY_NAME);
	printf("IIO context created with %s backend.\n", iio_context_get_name(ctx));

	printf("Backend version: %u.%u.%u (git tag: %s)\n", iio_context_get_version_major(ctx),
			iio_context_get_version_minor(ctx), iio_context_get_version_patch(ctx),
			iio_context_get_version_tag(ctx));

	printf("Backend description string: %s\n", iio_context_get_description(ctx));

	nb_ctx_attrs = iio_context_get_attrs_count(ctx);
	if (nb_ctx_attrs > 0)
		printf("IIO context has %u attributes:\n", nb_ctx_attrs);

	for (i = 0; i < nb_ctx_attrs; i++) {
		attr = iio_context_get_attr(ctx, i);
		print_attr(attr, 1, i, read_sysfs_attr, read_debug_attr);
	}

	nb_devices = iio_context_get_devices_count(ctx);
	printf("IIO context has %u devices:\n", nb_devices);

	for (i = 0; i < nb_devices; i++) {
		dev = iio_context_get_device(ctx, i);
		name = iio_device_get_name(dev);
		label = iio_device_get_label(dev);
		stream = iio_device_create_event_stream(dev);

		if (colors)
			print_fmt("\t" FMT_DEV ":", iio_device_get_id(dev));
		else
			printf("\t%s:", iio_device_get_id(dev));
		if (name) {
			if (colors)
				print_fmt(" " FMT_DEV, name);
			else
				printf(" %s", name);
		}
		if (label)
			printf(" (label: %s)", label);
		if (dev_is_buffer_capable(dev))
			printf(" (buffer capable)");
		if (!iio_err(stream))
			printf(" (events supported)");
		printf("\n");

		if (!iio_err(stream))
			iio_event_stream_destroy(stream);

		nb_channels = iio_device_get_channels_count(dev);
		printf("\t\t%u channels found:\n", nb_channels);

		mask = nb_channels ? iio_create_channels_mask(nb_channels) : NULL;

		for (j = 0; j < nb_channels; j++) {
			ch = iio_device_get_channel(dev, j);

			if (mask)
				iio_channel_enable(ch, mask);

			print_channel(ch);

			nb_attrs = iio_channel_get_attrs_count(ch);
			if (!nb_attrs)
				continue;

			printf("\t\t\t%u channel-specific attributes found:\n", nb_attrs);

			for (k = 0; k < nb_attrs; k++) {
				attr = iio_channel_get_attr(ch, k);
				print_attr(attr, 4, k, read_sysfs_attr, read_debug_attr);
			}

			nb_attrs = iio_channel_get_event_attrs_count(ch);
			if (nb_attrs > 0)
				printf("\t\t\t%u event-specific attributes found:\n", nb_attrs);
			for (k = 0; k < nb_attrs; k++) {
				attr = iio_channel_get_event_attr(ch, k);
				print_attr(attr, 4, k, read_sysfs_attr, read_debug_attr);
			}
		}

		nb_attrs = iio_device_get_attrs_count(dev);
		if (nb_attrs) {
			printf("\t\t%u device-specific attributes found:\n", nb_attrs);
			for (j = 0; j < nb_attrs; j++) {
				attr = iio_device_get_attr(dev, j);
				print_attr(attr, 3, j, read_sysfs_attr, read_debug_attr);
			}
		}

		nb_buffers = iio_device_get_buffers_count(dev);
		printf("\t\t%u buffer%s found:\n", nb_buffers, nb_buffers == 1 ? "" : "s");
		for (j = 0; j < nb_buffers; j++) {
			buffer = iio_device_get_buffer(dev, j);

			print_buffer(buffer, j, read_sysfs_attr, read_debug_attr);
		}

		nb_attrs = iio_device_get_event_attrs_count(dev);
		if (nb_attrs) {
			printf("\t\t%u event attributes found:\n", nb_attrs);
			for (j = 0; j < nb_attrs; j++) {
				attr = iio_device_get_event_attr(dev, j);
				print_attr(attr, 3, j, read_sysfs_attr, read_debug_attr);
			}
		}

		nb_attrs = iio_device_get_debug_attrs_count(dev);
		if (nb_attrs) {
			printf("\t\t%u debug attributes found:\n", nb_attrs);
			for (j = 0; j < nb_attrs; j++) {
				attr = iio_device_get_debug_attr(dev, j);
				print_attr(attr, 3, j, read_sysfs_attr, read_debug_attr);
			}
		}

		nb_attrs = iio_device_get_fwu_count(dev);
		if (nb_attrs) {
			printf("\t\t%u firmware upload instance%s found:\n", nb_attrs,
					nb_attrs == 1 ? "" : "s");
			for (j = 0; j < nb_attrs; j++)
				print_fwu(dev, j, read_sysfs_attr);
		}

		trig = iio_device_get_trigger(dev);
		ret = iio_err(trig);
		if (ret == 0) {
			name = iio_device_get_name(trig);
			printf("\t\tCurrent trigger: %s(%s)\n", iio_device_get_id(trig),
					name ? name : "");
		} else if (ret == -ENODEV) {
			printf("\t\tNo trigger assigned to device\n");
		} else if (ret == -ENOENT) {
			printf("\t\tNo trigger on this device\n");
		} else if (ret < 0) {
			ctx_perror(ctx, ret, "Unable to get trigger");
		}

		if (mask)
			iio_channels_mask_destroy(mask);
	}

	free_argw(argc, argw);
	iio_context_destroy(ctx);
	return EXIT_SUCCESS;
}
