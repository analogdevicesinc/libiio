// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * libiio - Library for interfacing industrial I/O (IIO) devices
 *
 * Copyright (C) 2014-2026 Analog Devices, Inc.
 * Author: Paul Cercueil <paul.cercueil@analog.com>
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <iio/iio-backend.h>
#include <iio/iio-debug.h>
#include <iio/iio-lock.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include "attr.h"
#include "deps/libini/ini.h"
#include "iio-config.h"
#include "iio-private.h"
#include "local.h"
#include "sort.h"

#define NB_BLOCKS 4

#define IIO_GET_EVENT_FD_IOCTL _IOR('i', 0x90, int)
#define IIO_BUFFER_GET_FD_IOCTL _IOWR('i', 0x91, int)

/* Forward declarations */
static ssize_t local_write_dev_attr(const struct iio_device *dev, unsigned int buf_id,
		const char *attr, const char *src, size_t len, enum iio_attr_type type);
static struct iio_context *local_create_context(
		const struct iio_context_params *params, const char *args);
static int local_context_scan(
		const struct iio_context_params *params, struct iio_scan *ctx, const char *args);

struct iio_context_pdata {
	struct iio_mutex *lock;
};

struct iio_device_pdata {
	int fd;
};

struct iio_channel_pdata {
	char *type_attr_path;

	/* sysfs name prefix of the parent channel, until it is resolved */
	char *parent_prefix;
};

struct iio_event_stream_pdata {
	const struct iio_device *dev;
	int fd, cancel_fd;
};

static const char *const device_attrs_denylist[] = {
	"dev",
	"uevent",
	"waiting_for_supplier",
};

static const char *const buffer_attrs_reserved[] = {
	"length",
	"enable",
	"watermark",
	"direction",
};

int ioctl_nointr(int fd, unsigned long request, void *data)
{
	int ret;

	do {
		ret = ioctl(fd, request, data);
	} while (ret == -1 && errno == EINTR);

	if (ret == -1)
		ret = -errno;

	return ret;
}

static void local_shutdown(struct iio_context *ctx)
{
	unsigned int i, j;

	for (i = 0; i < iio_context_get_devices_count(ctx); i++) {
		struct iio_device *dev = iio_context_get_device(ctx, i);

		/* Free channel pdata */
		for (j = 0; j < iio_device_get_channels_count(dev); j++) {
			struct iio_channel *chn = iio_device_get_channel(dev, j);
			if (chn->pdata) {
				struct iio_channel_pdata *pdata = chn->pdata;
				free(pdata->type_attr_path);
				free(pdata->parent_prefix);
				free(pdata);
			}
		}

		if (dev->pdata && dev->pdata->fd >= 0)
			close(dev->pdata->fd);
		free(dev->pdata);
	}

	if (ctx->pdata && ctx->pdata->lock)
		iio_mutex_destroy(ctx->pdata->lock);
}

/** Shrinks the first nb characters of a string
 * e.g. strcut("foobar", 4) replaces the content with "ar". */
static void strcut(char *str, int nb)
{
	char *ptr = str + nb;

	while (*ptr)
		*str++ = *ptr++;
	*str = 0;
}

static int set_channel_name(struct iio_channel *chn)
{
	size_t prefix_len = 0;
	const char *attr0;
	const char *ptr;
	unsigned int i;

	const struct iio_attr_list *alist = &chn->attrlist[CHN_ATTRLIST_IDX(IIO_ATTR_TYPE_CHANNEL)];

	if (alist->num < 2)
		return 0;

	attr0 = ptr = alist->attrs[0].name;

	while (true) {
		bool can_fix = true;
		size_t len;

		ptr = strchr(ptr, '_');
		if (!ptr)
			break;

		len = ptr - attr0 + 1;
		for (i = 1; can_fix && i < alist->num; i++)
			can_fix = !strncmp(attr0, alist->attrs[i].name, len);

		if (!can_fix)
			break;

		prefix_len = len;
		ptr = ptr + 1;
	}

	if (prefix_len) {
		char *name;

		name = malloc(prefix_len);
		if (!name)
			return -ENOMEM;
		iio_strlcpy(name, attr0, prefix_len);
		chn->name = name;
		chn_dbg(chn, "Setting name of channel %s to %s\n", chn->id, name);

		/* Shrink the attribute name */
		for (i = 0; i < alist->num; i++)
			strcut((char *)alist->attrs[i].name, prefix_len);
	}

	return 0;
}

/*
 * Used to generate the timeout parameter for operations like poll. Returns the
 * number of ms until it is timeout_rel ms after the time specified in start. If
 * timeout_rel is 0 returns -1 to indicate no timeout.
 *
 * The timeout that is specified for IIO operations is the maximum time a buffer
 * push() or refill() operation should take before returning. poll() is used to
 * wait for either data activity or for the timeout to elapse. poll() might get
 * interrupted in which case it is called again or the read()/write() operation
 * might not complete the full buffer size in one call in which case we go back
 * to poll() again as well. Passing the same timeout as before would increase
 * the total timeout and if repeated interruptions occur (e.g. by a timer
 * signal) the operation might never time out or with significant delay. Hence
 * before each poll() invocation the timeout is recalculated relative to the
 * start of refill() or push() operation.
 */
static int get_rel_timeout_ms(struct timespec *start, int timeout_rel)
{
	struct timespec now;
	int diff_ms;

	if (timeout_rel < 0) /* Infinite timeout */
		return -1;

	if (timeout_rel == 0) /* Non-blocking */
		return 0;

	clock_gettime(CLOCK_MONOTONIC, &now);

	diff_ms = (now.tv_sec - start->tv_sec) * 1000;
	diff_ms += (now.tv_nsec - start->tv_nsec) / 1000000;

	if (diff_ms >= timeout_rel) /* Expired */
		return 0;
	if (diff_ms > 0) /* Should never be false, but lets be safe */
		timeout_rel -= diff_ms;

	return timeout_rel;
}

int buffer_check_ready(struct iio_buffer_pdata *pdata, int fd, short events, struct timespec *start)
{
	struct pollfd pollfd[2] = { {
						    .fd = fd,
						    .events = events,
				    },
		{
				.fd = pdata->cancel_fd,
				.events = POLLIN,
		} };
	int rw_timeout_ms = pdata->dev->ctx->params.timeout_ms;
	int timeout_rel, ret;

	do {
		if (start)
			timeout_rel = get_rel_timeout_ms(start, rw_timeout_ms);
		else
			timeout_rel = 0; /* non-blocking */

		ret = poll(pollfd, 2, timeout_rel);
	} while (ret == -1 && errno == EINTR);

	if ((pollfd[1].revents & POLLIN))
		return -EBADF;

	if (ret < 0)
		return -errno;
	if (!ret)
		return start ? -ETIMEDOUT : -EBUSY;
	if (pollfd[0].revents & POLLNVAL)
		return -EBADF;
	if (!(pollfd[0].revents & events))
		return -EIO;
	return 0;
}

static int local_set_buffer_size(const struct iio_buffer_pdata *pdata, size_t nb_samples)
{
	char buf[32];
	ssize_t ret;

	iio_snprintf(buf, sizeof(buf), "%zu", nb_samples);

	ret = local_write_dev_attr(pdata->dev, pdata->idx, "length", buf, strlen(buf) + 1,
			IIO_ATTR_TYPE_BUFFER);
	if (ret < 0)
		return (int)ret;

	return 0;
}

static int local_set_watermark(const struct iio_buffer_pdata *pdata, size_t nb_samples)
{
	char buf[32];
	ssize_t ret;

	iio_snprintf(buf, sizeof(buf), "%zu", nb_samples);

	ret = local_write_dev_attr(pdata->dev, pdata->idx, "watermark", buf, strlen(buf) + 1,
			IIO_ATTR_TYPE_BUFFER);
	if (ret < 0 && ret != -ENOENT && ret != -EACCES)
		return (int)ret;

	return 0;
}

static int local_do_enable_buffer(struct iio_buffer_pdata *pdata, bool enable)
{
	int ret;

	ret = (int)local_write_dev_attr(pdata->dev, pdata->idx, "enable", enable ? "1" : "0", 2,
			IIO_ATTR_TYPE_BUFFER);
	if (ret < 0)
		return ret;

	return 0;
}

static int local_enable_buffer(
		struct iio_buffer_pdata *pdata, size_t nb_samples, bool enable, bool cyclic)
{
	int ret;
	size_t bufsize = nb_samples;

	if ((pdata->dmabuf_supported | pdata->mmap_supported) != !nb_samples)
		return -EINVAL;

	/*
	 * The read/write path sizes length/watermark in samples
	 * (nb_samples). mmap/dmabuf always pass nb_samples == 0 here, and
	 * the kernel's DMA buffer core tracks their readiness in bytes, so
	 * use pdata->size (the byte size of the smallest block allocated)
	 * instead.
	 */
	if (!bufsize && (pdata->dmabuf_supported || pdata->mmap_supported))
		bufsize = pdata->size;

	if (enable && bufsize) {
		ret = local_set_buffer_size(pdata, bufsize);
		if (ret)
			return ret;

		ret = local_set_watermark(pdata, bufsize);
		if (ret)
			return ret;
	}

	return local_do_enable_buffer(pdata, enable);
}

static ssize_t local_readbuf(struct iio_buffer_pdata *buffer, void *dst, size_t len)
{
	uintptr_t ptr = (uintptr_t)dst;
	struct timespec start;
	int fd = buffer->fd;
	ssize_t readsize;
	ssize_t ret;

	if (fd == -1)
		return -EBADF;

	if (len == 0)
		return 0;

	clock_gettime(CLOCK_MONOTONIC, &start);

	while (len > 0) {
		ret = buffer_check_ready(buffer, fd, POLLIN, &start);
		if (ret < 0)
			break;

		do {
			ret = read(fd, (void *)ptr, len);
		} while (ret == -1 && errno == EINTR);

		if (ret == -1) {
			if (errno == EAGAIN)
				continue;
			ret = -errno;
			break;
		} else if (ret == 0) {
			ret = -EIO;
			break;
		}

		ptr += ret;
		len -= ret;
	}

	readsize = (ssize_t)(ptr - (uintptr_t)dst);
	if ((ret > 0 || ret == -EAGAIN) && (readsize > 0))
		return readsize;
	else
		return ret;
}

static ssize_t local_writebuf(struct iio_buffer_pdata *buffer, const void *src, size_t len)
{
	uintptr_t ptr = (uintptr_t)src;
	struct timespec start;
	int fd = buffer->fd;
	ssize_t writtensize;
	ssize_t ret;

	if (fd == -1)
		return -EBADF;

	if (len == 0)
		return 0;

	clock_gettime(CLOCK_MONOTONIC, &start);

	while (len > 0) {
		ret = buffer_check_ready(buffer, fd, POLLOUT, &start);
		if (ret < 0)
			break;

		do {
			ret = write(fd, (void *)ptr, len);
		} while (ret == -1 && errno == EINTR);

		if (ret == -1) {
			if (errno == EAGAIN)
				continue;

			ret = -errno;
			break;
		} else if (ret == 0) {
			ret = -EIO;
			break;
		}

		ptr += ret;
		len -= ret;
	}

	writtensize = (ssize_t)(ptr - (uintptr_t)src);
	if ((ret > 0 || ret == -EAGAIN) && (writtensize > 0))
		return writtensize;
	else
		return ret;
}

static ssize_t local_do_read_dev_attr(const char *id, unsigned int buf_id, const char *attr,
		char *dst, size_t len, enum iio_attr_type type)
{
	FILE *f;
	char buf[1024];
	ssize_t ret;

	switch (type) {
	case IIO_ATTR_TYPE_DEVICE:
	case IIO_ATTR_TYPE_CHANNEL:
		if (WITH_HWMON && id[0] == 'h') {
			iio_snprintf(buf, sizeof(buf), "/sys/class/hwmon/%s/%s", id, attr);
		} else {
			iio_snprintf(buf, sizeof(buf), "/sys/bus/iio/devices/%s/%s", id, attr);
		}
		break;
	case IIO_ATTR_TYPE_DEBUG:
		iio_snprintf(buf, sizeof(buf), "/sys/kernel/debug/iio/%s/%s", id, attr);
		break;
	case IIO_ATTR_TYPE_DEVICE_EVENT:
	case IIO_ATTR_TYPE_CHANNEL_EVENT:
		iio_snprintf(buf, sizeof(buf), "/sys/bus/iio/devices/%s/events/%s", id, attr);
		break;
	case IIO_ATTR_TYPE_DEVICE_FWU:
		iio_snprintf(buf, sizeof(buf), "/sys/class/firmware/%s:%s", id, attr);
		break;
	case IIO_ATTR_TYPE_BUFFER:
		if (buf_id > 0) {
			iio_snprintf(buf, sizeof(buf), "/sys/bus/iio/devices/%s/buffer%u/%s", id,
					buf_id, attr);
		} else {
			iio_snprintf(buf, sizeof(buf), "/sys/bus/iio/devices/%s/buffer/%s", id,
					attr);
		}
		break;
	default:
		return -EINVAL;
	}

	f = fopen(buf, "re");
	if (!f)
		return -errno;

	ret = fread(dst, 1, len, f);

	/* if we didn't read the entire file, fail */
	if (!feof(f))
		ret = -EFBIG;

	if (ret > 0)
		dst[ret - 1] = '\0';
	else
		dst[0] = '\0';

	if (ferror(f))
		ret = -errno;
	fclose(f);
	return ret;
}

static ssize_t local_read_dev_attr(const struct iio_device *dev, unsigned int buf_id,
		const char *attr, char *dst, size_t len, enum iio_attr_type type)
{
	const char *id = iio_device_get_id(dev);

	return local_do_read_dev_attr(id, buf_id, attr, dst, len, type);
}

static ssize_t local_write_dev_attr(const struct iio_device *dev, unsigned int buf_id,
		const char *attr, const char *src, size_t len, enum iio_attr_type type)
{
	FILE *f;
	char buf[1024];
	ssize_t ret;

	switch (type) {
	case IIO_ATTR_TYPE_DEVICE:
	case IIO_ATTR_TYPE_CHANNEL:
		if (WITH_HWMON && iio_device_is_hwmon(dev)) {
			iio_snprintf(buf, sizeof(buf), "/sys/class/hwmon/%s/%s", dev->id, attr);
		} else {
			iio_snprintf(buf, sizeof(buf), "/sys/bus/iio/devices/%s/%s", dev->id, attr);
		}
		break;
	case IIO_ATTR_TYPE_DEBUG:
		iio_snprintf(buf, sizeof(buf), "/sys/kernel/debug/iio/%s/%s", dev->id, attr);
		break;
	case IIO_ATTR_TYPE_DEVICE_EVENT:
	case IIO_ATTR_TYPE_CHANNEL_EVENT:
		iio_snprintf(buf, sizeof(buf), "/sys/bus/iio/devices/%s/events/%s", dev->id, attr);
		break;
	case IIO_ATTR_TYPE_DEVICE_FWU:
		iio_snprintf(buf, sizeof(buf), "/sys/class/firmware/%s:%s", dev->id, attr);
		break;
	case IIO_ATTR_TYPE_BUFFER:
		if (buf_id > 0) {
			iio_snprintf(buf, sizeof(buf), "/sys/bus/iio/devices/%s/buffer%u/%s",
					dev->id, buf_id, attr);
		} else {
			iio_snprintf(buf, sizeof(buf), "/sys/bus/iio/devices/%s/buffer/%s", dev->id,
					attr);
		}
		break;
	default:
		return -EINVAL;
	}

	f = fopen(buf, "we");
	if (!f)
		return -errno;

	ret = fwrite(src, 1, len, f);
	fflush(f);
	if (ferror(f))
		ret = -errno;
	else if ((size_t)ret < len)
		ret = -EIO;
	fclose(f);
	return ret ? ret : -EIO;
}

static struct iio_scan_element *channel_find_scan_element(
		const struct iio_channel *chn, unsigned int buf_idx)
{
	struct iio_device *dev = chn->dev;
	unsigned int b, s;

	for (b = 0; b < dev->nb_buffers; b++) {
		if (dev->buffers[b]->idx != buf_idx)
			continue;

		for (s = 0; s < dev->buffers[b]->nb_scans; s++) {
			struct iio_scan_element *se = dev->buffers[b]->scans[s];

			if (se->chn == chn)
				return se;
		}
	}

	return NULL;
}

static int channel_write_state(const struct iio_channel *chn, unsigned int idx, bool en)
{
	struct iio_scan_element *se = channel_find_scan_element(chn, idx);
	ssize_t ret;

	if (!se) {
		chn_err(chn, "Channel %s is not part of buffer%u\n", chn->id, idx);
		return -ENOENT;
	}

	ret = local_write_dev_attr(
			chn->dev, idx, se->en_path, en ? "1" : "0", 2, IIO_ATTR_TYPE_DEVICE);
	if (ret < 0)
		return (int)ret;

	return 0;
}

static int channel_read_state(const struct iio_channel *chn, unsigned int idx)
{
	struct iio_scan_element *se = channel_find_scan_element(chn, idx);
	char buf[8];
	int err;

	if (!se) {
		chn_err(chn, "Channel %s is not part of buffer%u\n", chn->id, idx);
		return -ENOENT;
	}

	err = local_read_dev_attr(
			chn->dev, idx, se->en_path, buf, sizeof(buf), IIO_ATTR_TYPE_DEVICE);
	if (err < 0)
		return err;

	return buf[0] == '1';
}

static const struct iio_device *local_get_trigger(const struct iio_device *dev)
{
	const struct iio_device *cur;
	char buf[1024];
	unsigned int i;
	ssize_t nb;

	nb = local_read_dev_attr(
			dev, 0, "trigger/current_trigger", buf, sizeof(buf), IIO_ATTR_TYPE_DEVICE);
	if (nb < 0)
		return iio_ptr(nb);

	if (buf[0] == '\0')
		return iio_ptr(-ENODEV);

	nb = iio_context_get_devices_count(dev->ctx);
	for (i = 0; i < (size_t)nb; i++) {
		cur = iio_context_get_device(dev->ctx, i);

		if (cur->name && !strcmp(cur->name, buf))
			return cur;
	}

	return iio_ptr(-ENXIO);
}

static int local_set_trigger(const struct iio_device *dev, const struct iio_device *trigger)
{
	ssize_t nb;
	const char *value = trigger ? trigger->name : "";

	nb = local_write_dev_attr(dev, 0, "trigger/current_trigger", value, strlen(value) + 1,
			IIO_ATTR_TYPE_DEVICE);
	if (nb < 0)
		return (int)nb;

	return 0;
}

static int local_reg_read(const struct iio_device *dev, uint32_t address, uint32_t *value)
{
	char buf[1024];
	char addr_str[32];
	char val_str[32];
	FILE *f;
	int fd;
	ssize_t ret;

	iio_snprintf(buf, sizeof(buf), "/sys/kernel/debug/iio/%s/direct_reg_access", dev->id);

	f = fopen(buf, "r+");
	if (!f)
		return -errno;

	fd = fileno(f);

	/* Get exclusive lock for atomic write-then-read */
	if (flock(fd, LOCK_EX) < 0) {
		ret = -errno;
		fclose(f);
		return ret;
	}

	iio_snprintf(addr_str, sizeof(addr_str), "0x%" PRIx32, address);
	ret = fwrite(addr_str, 1, strlen(addr_str), f);
	fflush(f);
	if ((size_t)ret < strlen(addr_str)) {
		if (ferror(f))
			ret = -errno;
		else
			ret = -EIO;

		goto unlock;
	}

	rewind(f);
	ret = fread(val_str, 1, sizeof(val_str) - 1, f);
	if (!feof(f)) {
		ret = -EFBIG;
		goto unlock;
	}
	if (ferror(f)) {
		ret = -errno;
		goto unlock;
	}

	if (ret > 0)
		val_str[ret - 1] = '\0';
	else
		val_str[0] = '\0';

	if (sscanf(val_str, "0x%x", value) != 1) {
		ret = -EIO;
		goto unlock;
	}

	ret = 0;

unlock:
	flock(fd, LOCK_UN);
	fclose(f);
	return ret;
}

static int local_refresh_format(const struct iio_channel *chn)
{
	struct iio_channel_pdata *pdata = iio_channel_get_pdata(chn);
	struct iio_channel *chn_rw = (struct iio_channel *)chn;
	const struct iio_device *dev = chn->dev;
	const char *dev_id = iio_device_get_id(dev);
	struct iio_data_format new_format;
	char buf[256];
	ssize_t ret;

	if (!chn->is_scan_element) {
		chn_dbg(chn, "local_refresh_format: channel is not a scan element\n");
		return -EINVAL;
	}

	if (!pdata || !pdata->type_attr_path) {
		chn_dbg(chn, "local_refresh_format: no stored type path\n");
		return -ENOENT;
	}

	ret = local_do_read_dev_attr(dev_id, 0, pdata->type_attr_path, buf, sizeof(buf) - 1,
			IIO_ATTR_TYPE_DEVICE);
	if (ret < 0) {
		chn_dbg(chn, "local_refresh_format: failed to read sysfs: %zd\n", ret);
		return (int)ret;
	}

	ret = iio_parse_format_string(buf, &new_format);
	if (ret < 0) {
		chn_dbg(chn, "local_refresh_format: failed to parse format string\n");
		return (int)ret;
	}

	new_format.with_scale = chn->format.with_scale;
	new_format.scale = chn->format.scale;
	new_format.offset = chn->format.offset;

	chn_rw->format = new_format;

	return 0;
}

static int local_ping(struct iio_context *ctx)
{
	return 0;
}

static int local_reg_write(const struct iio_device *dev, uint32_t address, uint32_t value)
{
	char buf[1024];
	char write_str[64];
	FILE *f;
	int fd;
	ssize_t ret;

	iio_snprintf(buf, sizeof(buf), "/sys/kernel/debug/iio/%s/direct_reg_access", dev->id);

	f = fopen(buf, "w");
	if (!f)
		return -errno;

	fd = fileno(f);

	/* Get exclusive lock for atomic write operation */
	if (flock(fd, LOCK_EX) < 0) {
		ret = -errno;
		fclose(f);
		return ret;
	}

	iio_snprintf(write_str, sizeof(write_str), "0x%" PRIx32 " 0x%" PRIx32, address, value);
	ret = fwrite(write_str, 1, strlen(write_str), f);
	fflush(f);
	if ((size_t)ret < strlen(write_str)) {
		if (ferror(f))
			ret = -errno;
		else
			ret = -EIO;
	} else {
		ret = 0;
	}

	flock(fd, LOCK_UN);
	fclose(f);
	return ret;
}

static bool is_channel(const struct iio_device *dev, const char *attr, bool strict)
{
	char *ptr = NULL;

	if (WITH_HWMON && iio_device_is_hwmon(dev))
		return iio_channel_is_hwmon(attr);
	if (!strncmp(attr, "in_timestamp_", sizeof("in_timestamp_") - 1))
		return true;
	if (!strncmp(attr, "in_", 3))
		ptr = strchr(attr + 3, '_');
	else if (!strncmp(attr, "out_", 4))
		ptr = strchr(attr + 4, '_');
	if (!ptr)
		return false;
	if (!strict)
		return true;
	if (*(ptr - 1) >= '0' && *(ptr - 1) <= '9')
		return true;

	if (find_channel_modifier(ptr + 1, NULL) != IIO_NO_MOD)
		return true;
	return false;
}

static char *get_channel_id(const struct iio_device *dev, const char *attr)
{
	char *res, *ptr = strchr(attr, '_');
	size_t len;

	if (!WITH_HWMON || !iio_device_is_hwmon(dev)) {
		attr = ptr + 1;
		ptr = strchr(attr, '_');
		if (ptr && find_channel_modifier(ptr + 1, &len) != IIO_NO_MOD)
			ptr += len + 1;
	}

	if (!ptr) {
		/*
		 * Attribute is 'pwmX' without underscore, or channel prefix
		 * without attribute name (e.g. "in_voltage0"): the remaining
		 * name is our channel ID.
		 */
		return iio_strdup(attr);
	}

	res = malloc(ptr - attr + 1);
	if (!res)
		return NULL;

	memcpy(res, attr, ptr - attr);
	res[ptr - attr] = 0;
	return res;
}

static const char *get_short_attr_name(struct iio_channel *chn, const char *attr)
{
	char *ptr = strchr(attr, '_');
	size_t len;

	if (WITH_HWMON && iio_device_is_hwmon(chn->dev)) {
		/*
		 * PWM hwmon devices can have an attribute named directly after
		 * the channel's ID; in that particular case we don't need to
		 * strip the prefix.
		 */
		return ptr ? ptr + 1 : attr;
	}

	ptr = strchr(ptr + 1, '_') + 1;
	if (find_channel_modifier(ptr, &len) != IIO_NO_MOD)
		ptr += len + 1;

	if (chn->name) {
		len = strlen(chn->name);
		if (strncmp(chn->name, ptr, len) == 0 && ptr[len] == '_')
			ptr += len + 1;
	}

	return ptr;
}

static int add_attr_to_device(struct iio_device *dev, const char *attr)
{
	unsigned int i;

	for (i = 0; i < IIO_ARRAY_SIZE(device_attrs_denylist); i++)
		if (!strcmp(device_attrs_denylist[i], attr))
			return 0;

	if (!strcmp(attr, "name") || !strcmp(attr, "label"))
		return 0;

	return iio_device_add_attr(dev, attr, IIO_ATTR_TYPE_DEVICE);
}

static int handle_scan_element_attr(struct iio_channel *chn, const char *name, const char *path)
{
	struct iio_device *dev = chn->dev;
	char buf[1024];
	int ret;

	if (!strcmp(name, "index")) {
		ret = local_read_dev_attr(dev, 0, path, buf, sizeof(buf), IIO_ATTR_TYPE_DEVICE);
		if (ret > 0) {
			char *end;
			long long value;

			errno = 0;
			value = strtoll(buf, &end, 0);
			if (end == buf || value < 0 || errno == ERANGE)
				return -EINVAL;

			chn->index = (long)value;
		}
	} else if (!strcmp(name, "type")) {
		struct iio_channel_pdata *chn_pdata;

		chn_pdata = iio_channel_get_pdata(chn);
		if (chn_pdata && chn_pdata->type_attr_path)
			return 0;

		ret = local_read_dev_attr(dev, 0, path, buf, sizeof(buf), IIO_ATTR_TYPE_DEVICE);
		if (ret > 0) {
			ret = iio_parse_format_string(buf, &chn->format);
			if (ret < 0)
				return ret;

			if (!chn_pdata) {
				chn_pdata = zalloc(sizeof(*chn_pdata));
				if (!chn_pdata)
					return -ENOMEM;
				iio_channel_set_pdata(chn, chn_pdata);
			}

			chn_pdata->type_attr_path = iio_strdup(path);
			if (!chn_pdata->type_attr_path) {
				if (!iio_channel_get_pdata(chn))
					free(chn_pdata);
				return -ENOMEM;
			}
		}
	} else {
		return -EINVAL;
	}

	return 0;
}

static int set_channel_parent_prefix(struct iio_channel *chn, const char *prefix)
{
	struct iio_channel_pdata *pdata = iio_channel_get_pdata(chn);
	char *new_prefix;

	new_prefix = iio_strdup(prefix);
	if (!new_prefix)
		return -ENOMEM;

	if (!pdata) {
		pdata = zalloc(sizeof(*pdata));
		if (!pdata) {
			free(new_prefix);
			return -ENOMEM;
		}
		iio_channel_set_pdata(chn, pdata);
	}

	free(pdata->parent_prefix);
	pdata->parent_prefix = new_prefix;

	return 0;
}

/* The parent is described by its sysfs name prefix, which may contain a
 * modifier and an extended name, e.g. "in_accel_x" or "in_voltage0_supply".
 * It is parsed like the attribute names are when creating the channels. */
static void resolve_channel_parents(struct iio_device *dev)
{
	struct iio_channel_pdata *pdata;
	struct iio_channel *chn, *parent;
	const char *prefix;
	unsigned int i, j;
	bool output;
	char *id;

	for (i = 0; i < dev->nb_channels; i++) {
		chn = dev->channels[i];
		pdata = iio_channel_get_pdata(chn);
		if (!pdata || !pdata->parent_prefix)
			continue;

		parent = NULL;
		prefix = pdata->parent_prefix;
		output = !strncmp(prefix, "out_", 4);
		id = output || !strncmp(prefix, "in_", 3) ? get_channel_id(dev, prefix) : NULL;

		for (j = 0; id && !parent && j < dev->nb_channels; j++) {
			if (dev->channels[j]->is_output == output &&
					!strcmp(dev->channels[j]->id, id))
				parent = dev->channels[j];
		}

		if (!parent || iio_channel_set_parent(chn, parent))
			chn_warn(chn, "Unable to find parent channel \'%s\'\n",
					pdata->parent_prefix);

		free(id);
		free(pdata->parent_prefix);
		pdata->parent_prefix = NULL;
	}
}

static int add_attr_to_channel(struct iio_channel *chn, const char *name, const char *path)
{
	union iio_pointer p = {
		.chn = chn,
	};
	int ret;
	size_t lbl_len = strlen("_label"), parent_len = strlen("_parent");
	char label[512];
	const char *dev_id;

	if (strlen(name) >= lbl_len && !strcmp(name + strlen(name) - lbl_len, "_label")) {
		dev_id = iio_device_get_id(iio_channel_get_device(chn));
		ret = local_do_read_dev_attr(
				dev_id, 0, name, label, sizeof(label), IIO_ATTR_TYPE_CHANNEL);
		if (ret > 0)
			chn->label = iio_strdup(label);
		else
			chn_dbg(chn, "Unable to read channel label: %s (%d)\n", strerror(-ret),
					-ret);

		return 0;
	}

	if (strlen(name) >= parent_len && !strcmp(name + strlen(name) - parent_len, "_parent")) {
		dev_id = iio_device_get_id(iio_channel_get_device(chn));
		ret = local_do_read_dev_attr(
				dev_id, 0, name, label, sizeof(label), IIO_ATTR_TYPE_CHANNEL);
		if (ret > 0 && label[0])
			return set_channel_parent_prefix(chn, label);

		chn_dbg(chn, "Unable to read channel parent: %s (%d)\n", strerror(-ret), -ret);
		return 0;
	}

	name = get_short_attr_name(chn, name);

	ret = iio_add_attr(p, &chn->attrlist[CHN_ATTRLIST_IDX(IIO_ATTR_TYPE_CHANNEL)], name, path,
			IIO_ATTR_TYPE_CHANNEL);
	if (ret)
		return ret;

	chn_dbg(chn, "Added%s attr to channel \'%s\'\n", name, chn->id);
	return 0;
}

static int add_channel_to_device(struct iio_device *dev, struct iio_channel *chn)
{
	struct iio_channel **channels = realloc(
			dev->channels, (dev->nb_channels + 1) * sizeof(struct iio_channel *));
	if (!channels)
		return -ENOMEM;

	channels[dev->nb_channels++] = chn;
	dev->channels = channels;

	dev_dbg(dev, "Added %s channel \'%s\' to device \'%s\'\n",
			chn->is_output ? "output" : "input", chn->id, dev->id);

	return 0;
}

static struct iio_channel *create_channel(
		struct iio_device *dev, char *id, const char *attr, bool is_scan_element)
{
	struct iio_channel *chn;
	int err = -ENOMEM;

	chn = zalloc(sizeof(*chn));
	if (!chn)
		return iio_ptr(-ENOMEM);

	if (!WITH_HWMON || !iio_device_is_hwmon(dev)) {
		if (!strncmp(attr, "out_", 4)) {
			chn->is_output = true;
		} else if (strncmp(attr, "in_", 3)) {
			err = -EINVAL;
			goto err_free_chn;
		}
	}

	chn->dev = dev;
	chn->id = id;
	chn->is_scan_element = is_scan_element;
	chn->index = -ENOENT;

	return chn;
err_free_chn:
	free(chn);
	return iio_ptr(err);
}

static int add_channel(struct iio_device *dev, const char *name, const char *path)
{
	struct iio_channel *chn;
	char *channel_id;
	unsigned int i;
	int ret;

	channel_id = get_channel_id(dev, name);
	if (!channel_id)
		return -ENOMEM;

	for (i = 0; i < dev->nb_channels; i++) {
		chn = dev->channels[i];
		if (!strcmp(chn->id, channel_id) && chn->is_output == (name[0] == 'o')) {
			free(channel_id);
			return add_attr_to_channel(chn, name, path);
		}
	}

	chn = create_channel(dev, channel_id, name, false);
	ret = iio_err(chn);
	if (ret) {
		free(channel_id);
		return ret;
	}

	iio_channel_init_finalize(chn);

	ret = add_channel_to_device(dev, chn);
	if (ret) {
		free_channel(chn);
		return ret;
	}

	return add_attr_to_channel(chn, name, path);
}

/*
 * Possible return values:
 * 0 = Attribute should not be moved to the channel
 * 1 = Attribute should be moved to the channel and it is a shared attribute
 * 2 = Attribute should be moved to the channel and it is a private attribute
 */
static unsigned int is_global_attr(struct iio_channel *chn, const char *attr)
{
	unsigned int len;
	char *ptr, *dashptr;

	if (!chn->is_output && !strncmp(attr, "in_", 3))
		attr += 3;
	else if (chn->is_output && !strncmp(attr, "out_", 4))
		attr += 4;
	else
		return 0;

	ptr = strchr(attr, '_');
	if (!ptr)
		return 0;

	len = ptr - attr;

	// Check for matching global differential attr, like "voltage-voltage"
	dashptr = strchr(attr, '-');
	if (dashptr && dashptr > attr && dashptr < ptr) {
		unsigned int len1 = dashptr - attr;
		unsigned int len2 = ptr - dashptr - 1;
		const char *iddashptr = strchr(chn->id, '-');

		if (iddashptr && strlen(iddashptr + 1) > len2 &&
				(unsigned int)(iddashptr - chn->id) > len1 &&
				chn->id[len1] >= '0' && chn->id[len1] <= '9' &&
				!strncmp(chn->id, attr, len1) && iddashptr[len2 + 1] >= '0' &&
				iddashptr[len2 + 1] <= '9' &&
				!strncmp(iddashptr + 1, dashptr + 1, len2))
			return 1;
	}

	if (strncmp(chn->id, attr, len))
		return 0;

	chn_dbg(chn, "Found match: %s and %s\n", chn->id, attr);
	if (chn->id[len] >= '0' && chn->id[len] <= '9') {
		if (chn->name) {
			size_t name_len = strlen(chn->name);
			if (strncmp(chn->name, attr + len + 1, name_len) == 0 &&
					attr[len + 1 + name_len] == '_')
				return 2;
		}
		return 1;
	}

	if (chn->id[len] != '_')
		return 0;

	if (find_channel_modifier(chn->id + len + 1, NULL) != IIO_NO_MOD)
		return 1;

	return 0;
}

static int detect_global_attr(
		struct iio_device *dev, const char *attr, unsigned int level, bool *match)
{
	unsigned int i;

	*match = false;
	for (i = 0; i < dev->nb_channels; i++) {
		struct iio_channel *chn = dev->channels[i];

		if (is_global_attr(chn, attr) == level) {
			int ret;
			*match = true;
			ret = add_attr_to_channel(chn, attr, attr);
			if (ret)
				return ret;
		}
	}

	return 0;
}

static int detect_and_move_global_attrs(struct iio_device *dev)
{
	struct iio_attr_list *list = &dev->attrlist[IIO_ATTR_TYPE_DEVICE];
	struct iio_attr *attrs = list->attrs;
	unsigned int i, j;

	for (i = 0; i < list->num; i++) {
		bool match;
		int ret;

		ret = detect_global_attr(dev, attrs[i].name, 2, &match);
		if (ret)
			return ret;

		if (!match) {
			ret = detect_global_attr(dev, attrs[i].name, 1, &match);
			if (ret)
				return ret;
		}

		if (match)
			iio_free_attr_data(&attrs[i]);
	}

	/* Find channels without an index */
	for (i = 0; i < list->num; i++) {
		int ret;

		if (!attrs[i].name)
			continue;

		if (is_channel(dev, attrs[i].name, false)) {
			ret = add_channel(dev, attrs[i].name, attrs[i].name);
			if (ret)
				return ret;

			iio_free_attr_data(&attrs[i]);
		}
	}

	for (i = 0, j = 0; i < list->num; i++) {
		if (attrs[i].name)
			attrs[j++] = attrs[i];
	}

	list->num = j;
	if (!list->num) {
		free(list->attrs);
		list->attrs = NULL;
	}

	return 0;
}

static int add_scan_element(void *d, const char *path)
{
	const char *attr = strrchr(path, '/') + 1;
	struct iio_buffer *buffer = d;
	/* We might need to add new channels to the device so we really need to cast the const away */
	struct iio_device *dev = (struct iio_device *)buffer->dev;
	struct iio_channel *chn;
	const char *attr_path;
	char *channel_id;
	int ret;

	attr_path = strchr(strstr(path, dev->id), '/') + 1;

	channel_id = get_channel_id(dev, attr);
	if (!channel_id)
		return -ENOMEM;

	chn = iio_device_find_channel(dev, channel_id, attr[0] == 'o');
	if (!chn) {
		/* If we can't find it, it means the channel is meant only for buffering which means
		 * it has no other attributes than the scans. We still need to add it to the
		 * device though.
		 */
		chn = create_channel(dev, channel_id, attr, true);
		ret = iio_err(chn);
		if (ret)
			return ret;

		iio_channel_init_finalize(chn);
		ret = add_channel_to_device(dev, chn);
		if (ret) {
			free_channel(chn);
			return ret;
		}
	} else {
		chn->is_scan_element = true;
		free(channel_id);
	}

	/* A scan element fundamentlly has _en, _index and _type attributes but we just want to
	 * add it once to the buffer (as the channel is only one) and we also need to save the
	 * _en path for when enabling/disabling the scan element. Hence, let's only add it
	 * when we see the _en attribute.
	 */
	if (string_ends_with(attr, "_en"))
		return iio_buffer_add_scan_element(buffer, chn, attr_path);

	/* _index and _type are very much constant for the channel (even if the channel is
	 * present in multiple buffers). Hence, if the channel is already marked as a scan, don't
	 * bother in getting those attributes again.
	 *
	 * !\FIXME: In fact, the above is not quite true for _type as we can have multiple scan
	 * types for the same channel (that can change at runtime). But that is not currently
	 * supported anyways.
	 */
	if (string_ends_with(attr, "_index"))
		return handle_scan_element_attr(chn, "index", attr_path);

	return handle_scan_element_attr(chn, "type", attr_path);
}

static bool is_scan_element_attr(const char *name)
{
	return string_ends_with(name, "_en") || string_ends_with(name, "_index") ||
	       string_ends_with(name, "_type");
}

static int add_buffer_attr(void *d, const char *path)
{
	struct iio_buffer *buf = (struct iio_buffer *)d;
	const char *name = strrchr(path, '/') + 1;
	unsigned int i;

	for (i = 0; i < IIO_ARRAY_SIZE(buffer_attrs_reserved); i++)
		if (!strcmp(buffer_attrs_reserved[i], name))
			return 0;

	/* If it is a multibuffer path we also have scan elements, hence
	 * check for it.
	 */
	if (buf->idx && is_scan_element_attr(name))
		return add_scan_element(buf, path);

	return iio_buffer_add_attr(buf, name);
}

static int add_attr_or_channel_helper(struct iio_device *dev, const char *path, const char *prefix)
{
	char buf[1024];
	const char *name = strrchr(path, '/') + 1;

	if (!is_channel(dev, name, true))
		return add_attr_to_device(dev, name);

	iio_snprintf(buf, sizeof(buf), "%s%s", prefix, name);

	return add_channel(dev, name, buf);
}

static int add_attr_or_channel(void *d, const char *path)
{
	return add_attr_or_channel_helper((struct iio_device *)d, path, "");
}

/* Return true if attribute name is a device-level event attribute,
   false if it's a channel event attribute.
 */
static bool is_device_event_attr(struct iio_device *dev, const char *name)
{
	unsigned int i;

	for (i = 0; i < dev->nb_channels; i++) {
		const char *id = dev->channels[i]->id;

		if (strncmp(name, "in_", 3) == 0 || strncmp(name, "out_", 4) == 0) {
			if (strstr(name, id) == name + 3 || strstr(name, id) == name + 4)
				return false;
		}
	}

	return true;
}

static int add_event(void *d, const char *path)
{
	struct iio_device *dev = (struct iio_device *)d;
	const char *name = strrchr(path, '/') + 1;
	const char *short_name;
	struct iio_channel *chn;
	char *channel_id;
	unsigned int i;
	int ret;

	if (is_device_event_attr(dev, name))
		return iio_device_add_attr(dev, name, IIO_ATTR_TYPE_DEVICE_EVENT);

	/* Channel event attribute - find the matching channel */
	channel_id = get_channel_id(dev, name);
	if (!channel_id)
		return -ENOMEM;

	for (i = 0; i < dev->nb_channels; i++) {
		chn = dev->channels[i];
		if (!strcmp(chn->id, channel_id) && chn->is_output == (name[0] == 'o')) {
			free(channel_id);
			short_name = get_short_attr_name(chn, name);
			ret = iio_channel_add_attr(
					chn, short_name, IIO_ATTR_TYPE_CHANNEL_EVENT, name);
			return ret;
		}
	}

	/* No matching channel found */
	dev_err(dev, "Channel event attribute \'%s\' has no matching channel \'%s\'\n", name,
			channel_id);
	free(channel_id);
	return -ENODEV;
}

static int foreach_in_dir(const struct iio_context *ctx, void *d, const char *path, bool is_dir,
		int (*callback)(void *, const char *))
{
	struct dirent *entry;
	DIR *dir;
	int ret = 0;

	dir = opendir(path);
	if (!dir)
		return -errno;

	while (true) {
		struct stat st;
		char buf[PATH_MAX];

		errno = 0;
		entry = readdir(dir);
		if (!entry) {
			if (!errno)
				break;

			ret = -errno;
			ctx_perror(ctx, ret, "Unable to open directory");
			goto out_close_dir;
		}

		iio_snprintf(buf, sizeof(buf), "%s/%s", path, entry->d_name);
		if (stat(buf, &st) < 0) {
			ret = -errno;
			ctx_perror(ctx, ret, "Unable to stat file");
			goto out_close_dir;
		}

		if (is_dir && S_ISDIR(st.st_mode) && entry->d_name[0] != '.')
			ret = callback(d, buf);
		else if (!is_dir && S_ISREG(st.st_mode))
			ret = callback(d, buf);
		else
			continue;

		if (ret < 0)
			goto out_close_dir;
	}

out_close_dir:
	closedir(dir);
	return ret;
}

static int add_scan_elements(struct iio_buffer *buffer, const char *devpath)
{
	const struct iio_context *ctx = iio_device_get_context(buffer->dev);
	struct stat st;
	char buf[1024];

	iio_snprintf(buf, sizeof(buf), "%s/scan_elements", devpath);

	if (!stat(buf, &st) && S_ISDIR(st.st_mode)) {
		int ret = foreach_in_dir(ctx, buffer, buf, false, add_scan_element);
		if (ret < 0)
			return ret;
	}

	return 0;
}

static int create_buffer(struct iio_device *dev, unsigned int buf_idx, const char *devpath,
		const char *bufpath)
{
	const struct iio_context *ctx = iio_device_get_context(dev);
	struct iio_buffer *buffer;
	char dir_buf[16];
	int ret;

	buffer = iio_device_add_buffer(dev, buf_idx);
	if (!buffer)
		return -ENOMEM;

	/* A buffer's direction cannot change at runtime, read it now */
	ret = (int)local_do_read_dev_attr(iio_device_get_id(dev), buf_idx, "direction", dir_buf,
			sizeof(dir_buf), IIO_ATTR_TYPE_BUFFER);
	if (ret > 0) {
		if (!strcmp(dir_buf, "in"))
			buffer->direction = IIO_BUFFER_DIRECTION_INPUT;
		else
			buffer->direction = IIO_BUFFER_DIRECTION_OUTPUT;
	}

	ret = foreach_in_dir(ctx, buffer, bufpath, false, add_buffer_attr);
	if (ret < 0)
		return ret;

	iio_sort_attrs(&buffer->attrlist);

	/* For legacy devpath/scan_elements/ */
	if (!buf_idx)
		return add_scan_elements(buffer, devpath);

	return 0;
}

static int add_buffers(struct iio_device *dev, const char *devpath)
{
	unsigned int idx = 0;
	char bufpath[256];
	struct stat st;
	int ret;

	/* Always use legacy interface for buffer 0 to make it simpler and compatible
	 * with older kernels
	 */
	iio_snprintf(bufpath, sizeof(bufpath), "%s/buffer", devpath);
	if (stat(bufpath, &st) < 0 || !S_ISDIR(st.st_mode))
		return 0;

	do {
		ret = create_buffer(dev, idx, devpath, bufpath);
		if (ret < 0)
			return ret;

		idx++;
		iio_snprintf(bufpath, sizeof(bufpath), "%s/buffer%u", devpath, idx);
		if (stat(bufpath, &st) < 0 || !S_ISDIR(st.st_mode))
			return 0;
	} while (true);

	return 0;
}

static int add_events(struct iio_device *dev, const char *devpath)
{
	const struct iio_context *ctx = iio_device_get_context(dev);
	struct stat st;
	char buf[1024];

	iio_snprintf(buf, sizeof(buf), "%s/events", devpath);

	if (!stat(buf, &st) && S_ISDIR(st.st_mode)) {
		int ret = foreach_in_dir(ctx, dev, buf, false, add_event);
		if (ret < 0)
			return ret;
	}

	return 0;
}

static int create_device(void *d, const char *path)
{
	unsigned int i;
	int ret;
	struct iio_context *ctx = d;
	struct iio_device *dev;
	const char *id, *name_ptr = NULL, *label_ptr = NULL;
	char name[512], label[512];

	id = strrchr(path, '/') + 1;

	ret = (int)local_do_read_dev_attr(id, 0, "name", name, sizeof(name), IIO_ATTR_TYPE_DEVICE);
	if (ret > 0)
		name_ptr = name;

	ret = (int)local_do_read_dev_attr(
			id, 0, "label", label, sizeof(label), IIO_ATTR_TYPE_DEVICE);
	if (ret > 0)
		label_ptr = label;

	dev = iio_context_add_device(ctx, id, name_ptr, label_ptr);
	if (!dev)
		return -ENOMEM;

	ret = foreach_in_dir(ctx, dev, path, false, add_attr_or_channel);
	if (ret < 0)
		return ret;

	ret = add_buffers(dev, path);
	if (ret < 0)
		return ret;

	ret = add_events(dev, path);
	if (ret < 0)
		return ret;

	for (i = 0; i < dev->nb_channels; i++) {
		struct iio_channel *chn = dev->channels[i];

		ret = set_channel_name(chn);
		if (ret < 0)
			return ret;
	}

	resolve_channel_parents(dev);

	ret = detect_and_move_global_attrs(dev);
	if (ret < 0)
		return ret;

	/* sorting is done after global attrs are added */
	for (i = 0; i < dev->nb_channels; i++) {
		enum iio_attr_type type;

		for (type = IIO_ATTR_TYPE_CHANNEL; type <= IIO_ATTR_TYPE_CHANNEL_EVENT; type++)
			iio_sort_attrs(&dev->channels[i]->attrlist[CHN_ATTRLIST_IDX(type)]);
	}

	iio_sort_attrs(&dev->attrlist[IIO_ATTR_TYPE_DEVICE]);

	return 0;
}

static int add_debug_attr(void *d, const char *path)
{
	struct iio_device *dev = d;
	const char *attr = strrchr(path, '/') + 1;

	return iio_device_add_attr(dev, attr, IIO_ATTR_TYPE_DEBUG);
}

static int add_debug(void *d, const char *path)
{
	struct iio_context *ctx = d;
	const char *name = strrchr(path, '/') + 1;
	struct iio_device *dev = iio_context_find_device(ctx, name);

	if (!dev)
		return -ENODEV;

	return foreach_in_dir(ctx, dev, path, false, add_debug_attr);
}

static int add_fwu(void *d, const char *path)
{
	struct iio_context *ctx = d;
	const char *name = strrchr(path, '/') + 1;
	unsigned int i, nb = iio_context_get_devices_count(ctx);
	char buf[1024];
	struct stat st;

	/* Firmware upload instances are named "<dev-id>:<fwu-id>" */
	for (i = 0; i < nb; i++) {
		struct iio_device *dev = ctx->devices[i];
		size_t len = strlen(dev->id);

		if (WITH_HWMON && iio_device_is_hwmon(dev))
			continue;

		if (strncmp(name, dev->id, len) || name[len] != ':')
			continue;

		/* Skip the firmware fallback loader, which has no "status" file */
		iio_snprintf(buf, sizeof(buf), "%s/status", path);
		if (stat(buf, &st) < 0 || !S_ISREG(st.st_mode))
			return 0;

		return iio_device_add_fwu(dev, &name[len + 1]);
	}

	return 0;
}

static void local_signal_cancel_fd(const struct iio_device *dev, int fd)
{
	uint64_t event = 1;
	int ret;

	ret = write(fd, &event, sizeof(event));
	if (ret == -1) {
		/* If this happens something went very seriously wrong */
		dev_perror(dev, -errno, "Unable to signal cancellation event");
	}
}

static void local_cancel_buffer(struct iio_buffer_pdata *pdata)
{
	local_signal_cancel_fd(pdata->dev, pdata->cancel_fd);
}

static char *local_get_description(const struct iio_context *ctx)
{
	char *description;
	unsigned int len;
	struct utsname uts;

	uname(&uts);
	len = strlen(uts.sysname) + strlen(uts.nodename) + strlen(uts.release) +
	      strlen(uts.version) + strlen(uts.machine);
	description = malloc(len + 5); /* 4 spaces + EOF */
	if (!description)
		return NULL;

	iio_snprintf(description, len + 5, "%s %s %s %s %s", uts.sysname, uts.nodename, uts.release,
			uts.version, uts.machine);

	return description;
}

static ssize_t local_read_attr(const struct iio_attr *attr, char *dst, size_t len)
{
	const struct iio_device *dev = iio_attr_get_device(attr);
	enum iio_attr_type type = attr->type;
	const char *filename = attr->filename;
	unsigned int buf_id = 0;

	if (type == IIO_ATTR_TYPE_BUFFER)
		buf_id = attr->iio.buf->idx;

	return local_read_dev_attr(dev, buf_id, filename, dst, len, type);
}

static ssize_t local_write_attr(const struct iio_attr *attr, const char *src, size_t len)
{
	const struct iio_device *dev = iio_attr_get_device(attr);
	enum iio_attr_type type = attr->type;
	const char *filename = attr->filename;
	unsigned int buf_id = 0;

	if (type == IIO_ATTR_TYPE_BUFFER)
		buf_id = attr->iio.buf->idx;

	return local_write_dev_attr(dev, buf_id, filename, src, len, type);
}

static int local_open_fd(const struct iio_device *dev, bool events, unsigned int idx)
{
	struct iio_mutex *lock = dev->ctx->pdata->lock;
	int ret, dev_fd, fd;
	char buf[1024];
	bool open_dev_fd;
	long io_cmd;

	if (events)
		io_cmd = IIO_GET_EVENT_FD_IOCTL;
	else
		io_cmd = IIO_BUFFER_GET_FD_IOCTL;

	iio_snprintf(buf, sizeof(buf), "/dev/%s", dev->id);

	iio_mutex_lock(lock);

	dev_fd = dev->pdata->fd;
	open_dev_fd = dev_fd < 0;

	if (open_dev_fd) {
		dev_fd = open(buf, O_RDWR | O_CLOEXEC | O_NONBLOCK);
		if (dev_fd == -1) {
			ret = -errno;
			goto out_unlock;
		}
	}

	fd = idx;
	ret = ioctl_nointr(dev_fd, io_cmd, &fd);
	if (ret == 0) {
		ret = fd;
	} else if (!events && idx == 0) {
		ret = dev_fd;

		/* Multi-buffer is not available. We need to keep the buffer
		 * FD opened. */
		dev->pdata->fd = dev_fd;

		goto out_unlock;
	}

	if (open_dev_fd)
		close(dev_fd);
out_unlock:
	iio_mutex_unlock(lock);

	return ret;
}

static void local_close_fd(const struct iio_device *dev, int fd)
{
	struct iio_mutex *lock = dev->ctx->pdata->lock;

	iio_mutex_lock(lock);
	if (dev->pdata->fd == fd)
		dev->pdata->fd = -1;

	close(fd);
	iio_mutex_unlock(lock);
}

static struct iio_buffer_pdata *local_open_buffer(
		const struct iio_device *dev, unsigned int idx, struct iio_channels_mask *mask)
{
	struct iio_buffer *buffer = iio_device_get_buffer(dev, idx);
	struct iio_buffer_pdata *pdata;
	const struct iio_channel *chn;
	int err, cancel_fd, fd;
	unsigned int i;

	/* In theory the below should never happen but better be safe at this point */
	if (!buffer)
		return iio_ptr(-ENOENT);

	pdata = zalloc(sizeof(*pdata));
	if (!pdata)
		return iio_ptr(-ENOMEM);

	pdata->dev = dev;

	if (WITH_LOCAL_MMAP_API) {
		pdata->pdata = local_alloc_mmap_buffer_impl();
		err = iio_err(pdata->pdata);
		if (err)
			goto err_free_pdata;
	}

	cancel_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (cancel_fd == -1) {
		err = -errno;
		goto err_free_mmap_pdata;
	}

	err = local_open_fd(dev, false, idx);
	if (err < 0)
		goto err_close_eventfd;

	fd = err;

	pdata->cancel_fd = cancel_fd;
	pdata->fd = fd;
	pdata->idx = idx;

	/* Disable buffer */
	err = local_do_enable_buffer(pdata, false);
	if (err < 0)
		goto err_close;

	/* Disable all scan elements in this buffer */
	for (i = 0; i < buffer->nb_scans; i++) {
		chn = buffer->scans[i]->chn;
		err = channel_write_state(chn, idx, false);
		if (err < 0)
			goto err_close;
	}

	/* Enable channels */
	for (i = 0; i < buffer->nb_scans; i++) {
		chn = buffer->scans[i]->chn;
		if (iio_channel_is_enabled(chn, mask)) {
			err = channel_write_state(chn, idx, true);
			if (err < 0)
				goto err_close;
		}
	}

	/* Finally, update the channels mask by reading the hardware again,
	 * since some channels may be coupled together. */
	for (i = 0; i < buffer->nb_scans; i++) {
		chn = buffer->scans[i]->chn;
		err = channel_read_state(chn, idx);
		if (err < 0)
			goto err_close;

		if (err > 0)
			iio_channel_enable(chn, mask);
	}

	return pdata;

err_close:
	local_close_fd(dev, fd);
err_close_eventfd:
	close(cancel_fd);
err_free_mmap_pdata:
	free(pdata->pdata);
err_free_pdata:
	free(pdata);
	return iio_ptr(err);
}

static void local_close_buffer(struct iio_buffer_pdata *pdata)
{
	free(pdata->pdata);
	local_close_fd(pdata->dev, pdata->fd);
	close(pdata->cancel_fd);
	local_do_enable_buffer(pdata, false);

	free(pdata);
}

static struct iio_block_pdata *local_create_block(
		struct iio_buffer_pdata *pdata, size_t size, void **data)
{
	struct iio_block_pdata *block;
	int ret;

	if (WITH_LOCAL_DMABUF_API) {
		block = local_create_dmabuf(pdata, size, data);
		ret = iio_err(block);

		if (ret != -ENOSYS)
			return block;
	}

	if (WITH_LOCAL_MMAP_API) {
		block = local_create_mmap_block(pdata, size, data);
		ret = iio_err(block);

		if (ret != -ENOSYS)
			return block;
	}

	return iio_ptr(-ENOSYS);
}

static struct iio_block_pdata *local_create_block_from_dmabuf(
		struct iio_buffer_pdata *pdata, int dmabuf_fd, size_t size)
{
	if (WITH_LOCAL_DMABUF_API)
		return local_create_dmabuf_from_fd(pdata, dmabuf_fd, size);

	return iio_ptr(-ENOSYS);
}

static void local_free_block(struct iio_block_pdata *pdata)
{
	if (WITH_LOCAL_DMABUF_API && pdata->buf->dmabuf_supported)
		local_free_dmabuf(pdata);
	else if (WITH_LOCAL_MMAP_API && pdata->buf->mmap_supported)
		local_free_mmap_block(pdata);
}

static int local_enqueue_block(struct iio_block_pdata *pdata, size_t bytes_used, bool cyclic)
{
	if (WITH_LOCAL_DMABUF_API && pdata->buf->dmabuf_supported)
		return local_enqueue_dmabuf(pdata, bytes_used, cyclic);

	if (WITH_LOCAL_MMAP_API && pdata->buf->mmap_supported)
		return local_enqueue_mmap_block(pdata, bytes_used, cyclic);

	return -ENOSYS;
}

int local_dequeue_block(struct iio_block_pdata *pdata, bool nonblock)
{
	if (WITH_LOCAL_DMABUF_API && pdata->buf->dmabuf_supported)
		return local_dequeue_dmabuf(pdata, nonblock);

	if (WITH_LOCAL_MMAP_API && pdata->buf->mmap_supported)
		return local_dequeue_mmap_block(pdata, nonblock);

	return -ENOSYS;
}

static struct iio_event_stream_pdata *local_open_events_fd(const struct iio_device *dev)
{
	struct iio_event_stream_pdata *pdata;
	int err;

	if (dev->pdata->fd < 0)
		return iio_ptr(dev->pdata->fd);

	pdata = zalloc(sizeof(*pdata));
	if (!pdata)
		return iio_ptr(-ENOMEM);

	pdata->dev = dev;

	pdata->cancel_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (pdata->cancel_fd == -1) {
		err = -errno;
		goto err_free_pdata;
	}

	err = local_open_fd(dev, true, 0);
	if (err < 0)
		goto err_close_eventfd;

	pdata->fd = err;

	return pdata;

err_close_eventfd:
	close(pdata->cancel_fd);
err_free_pdata:
	free(pdata);
	return iio_ptr(err);
}

static void local_close_events_fd(struct iio_event_stream_pdata *pdata)
{
	local_signal_cancel_fd(pdata->dev, pdata->cancel_fd);
	close(pdata->cancel_fd);

	close(pdata->fd);
	free(pdata);
}

static int local_read_event(
		struct iio_event_stream_pdata *pdata, struct iio_event *out_event, bool nonblock)
{
	struct pollfd pollfd[2] = { {
						    .fd = pdata->fd,
						    .events = POLLIN,
				    },
		{
				.fd = pdata->cancel_fd,
				.events = POLLIN,
		} };
	int ret, timeout_rel = nonblock ? 0 : -1;

	do {
		ret = poll(pollfd, 2, timeout_rel);
	} while (ret == -1 && errno == EINTR);

	if ((pollfd[1].revents & (POLLIN | POLLNVAL)))
		return -EINTR;

	if (ret < 0)
		return -errno;

	if (!ret) {
		/* No event available */
		return nonblock ? -EAGAIN : -EBUSY;
	}

	if (!(pollfd[0].revents & POLLIN)) {
		/* Unknown error */
		return -EIO;
	}

	if (read(pdata->fd, out_event, sizeof(*out_event)) < 0) /* Flawfinder: ignore */
		return -errno;

	return 0;
}

static int local_get_dmabuf_fd(struct iio_block_pdata *pdata)
{
	if (WITH_LOCAL_DMABUF_API && pdata->buf->dmabuf_supported)
		return local_dmabuf_get_fd(pdata);

	return -EINVAL;
}

static int local_disable_cpu_access(struct iio_block_pdata *pdata, bool disable)
{
	if (WITH_LOCAL_DMABUF_API && pdata->buf->dmabuf_supported) {
		if (pdata->cpu_access_disabled == disable)
			return 0;

		return local_dmabuf_disable_cpu_access(pdata, disable);
	}

	return -EINVAL;
}

static const struct iio_backend_ops local_ops = {
	.scan = local_context_scan,
	.create = local_create_context,
	.read_attr = local_read_attr,
	.write_attr = local_write_attr,
	.get_trigger = local_get_trigger,
	.set_trigger = local_set_trigger,
	.shutdown = local_shutdown,

	.create_block = local_create_block,
	.free_block = local_free_block,
	.enqueue_block = local_enqueue_block,
	.dequeue_block = local_dequeue_block,

	.open_buffer = local_open_buffer,
	.close_buffer = local_close_buffer,
	.enable_buffer = local_enable_buffer,
	.cancel_buffer = local_cancel_buffer,

	.readbuf = local_readbuf,
	.writebuf = local_writebuf,

	.open_ev = local_open_events_fd,
	.close_ev = local_close_events_fd,
	.read_ev = local_read_event,

	.get_dmabuf_fd = local_get_dmabuf_fd,
	.disable_cpu_access = local_disable_cpu_access,
	.reg_read = local_reg_read,
	.reg_write = local_reg_write,
	.refresh_format = local_refresh_format,
	.ping = local_ping,
	.create_block_from_dmabuf = local_create_block_from_dmabuf,
};

const struct iio_backend iio_local_backend = {
	.api_version = IIO_BACKEND_API_V1,
	.name = "local",
	.uri_prefix = "local:",
	.ops = &local_ops,
	.default_timeout_ms = 1000,
};

static int init_devices(struct iio_context *ctx)
{
	struct iio_device *dev;
	unsigned int i;

	for (i = 0; i < ctx->nb_devices; i++) {
		dev = ctx->devices[i];

		dev->pdata = calloc(1, sizeof(*dev->pdata));
		if (!dev->pdata)
			return -ENOMEM;
		dev->pdata->fd = -1;
	}

	return 0;
}

static int populate_context_attrs(struct iio_context *ctx, const char *file)
{
	struct INI *ini;
	int ret;

	ini = ini_open(file);
	if (!ini) {
		/* INI file not present -> not an error */
		if (errno == ENOENT)
			return 0;
		else
			return -errno;
	}

	while (true) {
		const char *section;
		size_t len;

		ret = ini_next_section(ini, &section, &len);
		if (ret <= 0)
			goto out_close_ini;

		if (!strncmp(section, "Context Attributes", len))
			break;
	}

	do {
		const char *key, *value;
		char *new_key, *new_val;
		size_t klen, vlen;

		ret = ini_read_pair(ini, &key, &klen, &value, &vlen);
		if (ret <= 0)
			break;

		/* Create a dup of the strings read from the INI, since they are
		 * not NULL-terminated. */
		new_key = strndup(key, klen);
		new_val = strndup(value, vlen);

		if (!new_key || !new_val)
			ret = -ENOMEM;
		else
			ret = iio_context_add_attr(ctx, new_key, new_val);

		free(new_key);
		free(new_val);
	} while (!ret);

out_close_ini:
	ini_close(ini);
	return ret;
}

static struct iio_context *local_create_context(
		const struct iio_context_params *params, const char *args)
{
	struct iio_context *ctx;
	char *description;
	int ret = -ENOMEM;
	struct utsname uts;
	bool no_iio;

	description = local_get_description(NULL);
	if (!description)
		return iio_ptr(-ENOMEM);

	ctx = iio_context_create_from_backend(params, &iio_local_backend, description,
			LIBIIO_VERSION_MAJOR, LIBIIO_VERSION_MINOR, LIBIIO_VERSION_PATCH,
			LIBIIO_VERSION_GIT);
	free(description);
	ret = iio_err(ctx);
	if (ret)
		return iio_err_cast(ctx);

	ctx->pdata = calloc(1, sizeof(*ctx->pdata));
	if (!ctx->pdata) {
		ret = -ENOMEM;
		goto err_context_destroy;
	}

	ctx->pdata->lock = iio_mutex_create();
	ret = iio_err(ctx->pdata->lock);
	if (ret < 0)
		goto err_context_destroy;

	ret = foreach_in_dir(ctx, ctx, "/sys/bus/iio/devices", true, create_device);
	no_iio = ret == -ENOENT;
	if (WITH_HWMON && no_iio)
		ret = 0; /* Not an error, unless we also have no hwmon devices */
	if (ret < 0)
		goto err_context_destroy;

	if (WITH_HWMON) {
		ret = foreach_in_dir(ctx, ctx, "/sys/class/hwmon", true, create_device);
		if (ret == -ENOENT && !no_iio)
			ret = 0; /* IIO devices but no hwmon devices - not an error */
		if (ret < 0)
			goto err_context_destroy;
	}

	iio_sort_devices(ctx);

	foreach_in_dir(ctx, ctx, "/sys/kernel/debug/iio", true, add_debug);
	foreach_in_dir(ctx, ctx, "/sys/class/firmware", true, add_fwu);

	if (WITH_LOCAL_CONFIG) {
		ret = populate_context_attrs(ctx, "/etc/libiio.ini");
		if (ret < 0)
			prm_warn(params, "Unable to read INI file: %d\n", ret);
	}

	uname(&uts);
	ret = iio_context_add_attr(ctx, "local,kernel", uts.release);
	if (ret < 0)
		goto err_context_destroy;

	ret = iio_context_add_attr(ctx, "uri", "local:");
	if (ret < 0)
		goto err_context_destroy;

	ret = iio_context_init(ctx);
	if (ret < 0)
		goto err_context_destroy;

	ret = init_devices(ctx);
	if (ret < 0)
		goto err_context_destroy;

	return ctx;

err_context_destroy:
	iio_context_destroy(ctx);
	return iio_ptr(ret);
}

#define BUF_SIZE 128

static char *cat_file(const char *path)
{
	char buf[BUF_SIZE];
	ssize_t ret;
	FILE *f;

	f = fopen(path, "re");
	if (!f)
		return NULL;

	ret = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	if (ret <= 0)
		return NULL;

	buf[ret - 1] = '\0';

	return strndup(buf, sizeof(buf) - 1);
}

static int build_names(void *d, const char *path)
{
	char buf[BUF_SIZE], *dst;
	char *names = (char *)d;
	size_t len;

	if (!strstr(path, "iio:device") && !(WITH_HWMON && strstr(path, "class/hwmon")))
		return 0;

	iio_snprintf(buf, sizeof(buf), "%s/name", path);
	dst = cat_file(buf);
	if (dst) {
		len = strnlen(names, sizeof(buf));
		iio_snprintf(&names[len], BUF_SIZE - len - 1, "%s,", dst);
		free(dst);
	}
	return 0;
}

static int check_device(void *d, const char *path)
{
	*(bool *)d = true;
	return 0;
}

static int local_context_scan(
		const struct iio_context_params *params, struct iio_scan *ctx, const char *args)
{
	char *machine, buf[2 * BUF_SIZE], names[BUF_SIZE];
	bool no_iio, exists = false;
	const char *desc;
	int ret;

	ret = foreach_in_dir(NULL, &exists, "/sys/bus/iio", true, check_device);
	no_iio = !exists;
	if (WITH_HWMON && no_iio)
		ret = 0; /* Not an error, unless we also have no hwmon devices */
	if (ret < 0)
		return 0;

	names[0] = '\0';
	if (exists) {
		ret = foreach_in_dir(NULL, &names, "/sys/bus/iio/devices", true, build_names);
		if (ret < 0)
			return 0;
	}

	if (WITH_HWMON) {
		exists = false;
		ret = foreach_in_dir(NULL, &exists, "/sys/class/hwmon", true, check_device);
		if (!exists && !no_iio)
			ret = 0; /* IIO devices but no hwmon devices - not an error */
		if (ret < 0)
			return 0;

		ret = foreach_in_dir(NULL, &names, "/sys/class/hwmon", true, build_names);
		if (ret < 0)
			return 0;
	}

	machine = cat_file("/sys/firmware/devicetree/base/model");
	if (!machine)
		machine = cat_file("/sys/class/dmi/id/board_vendor");

	if (machine) {
		if (names[0]) {
			ret = strnlen(names, sizeof(names));
			names[ret - 1] = '\0';
			iio_snprintf(buf, sizeof(buf), "(%s on %s)", names, machine);
		} else
			iio_snprintf(buf, sizeof(buf), "(Local IIO devices on %s)", machine);
		free(machine);
		desc = buf;
	} else {
		desc = "(Local IIO devices)";
	}

	return iio_scan_add_result(ctx, desc, "local:");
}
