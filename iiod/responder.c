// SPDX-License-Identifier: MIT
/*
 * libiio - Library for interfacing industrial I/O (IIO) devices
 *
 * Copyright (C) 2021-2026 Analog Devices, Inc.
 * Author: Paul Cercueil <paul.cercueil@analog.com>
 */

#include <fcntl.h>
#include <iio/iio-lock.h>
#include <stdio.h>
#include <stdlib.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "../iiod-responder.h"
#include "debug.h"
#include "iio/iio.h"
#include "ops.h"
#include "udp-stream.h"

#define IIO_ARRAY_SIZE(x) (sizeof(x) ? sizeof(x) / sizeof((x)[0]) : 0)

#if WITH_LIBTINYIIOD
#define READ_ATTR_BUF_SIZE 256
#define DISCARD_BUF_SIZE 256
#else
#define READ_ATTR_BUF_SIZE 0x10000
#define DISCARD_BUF_SIZE 4096
#endif

/* Forward declaration */
static struct buffer_entry *get_iio_buffer_entry(
		struct parser_pdata *pdata, const struct iiod_command *cmd);

static SLIST_HEAD(BufferList, buffer_entry) bufferlist;

/* Protect bufferlist from parallel access */
struct iio_mutex *buflist_lock;

static SLIST_HEAD(EventStreamList, evstream_entry) evlist;

/* Protect evlist from parallel access */
struct iio_mutex *evlist_lock;

/* The UDP sample stream provider, if one is registered (udp-stream.h) */
static const struct iiod_udp_stream_ops *udp_stream_ops;
static void *udp_stream_priv;

void iiod_udp_stream_set_ops(const struct iiod_udp_stream_ops *ops, void *priv)
{
	udp_stream_ops = ops;
	udp_stream_priv = priv;
}

/* Stop the buffer's UDP stream if one is running, and drop any setup that no
 * enable has used */
static void udp_stream_stop(struct buffer_entry *entry)
{
	if (udp_stream_ops && entry->udp_active)
		udp_stream_ops->stop(udp_stream_priv, entry);

	entry->udp_active = false;
	entry->udp_setup = false;
}

/* The buffer is going away: closed, or its connection is gone */
static void udp_stream_release(struct buffer_entry *entry)
{
	udp_stream_stop(entry);

	if (udp_stream_ops && entry->udp_priv)
		udp_stream_ops->release(udp_stream_priv, entry);
}

static void free_block_entry(struct block_entry *entry)
{
	iiod_io_cancel(entry->io);
	iiod_io_unref(entry->io);
	iio_block_destroy(entry->block);
	iio_task_token_destroy(entry->enqueue_token);
	iio_task_token_destroy(entry->dequeue_token);
	free(entry);
}

static void free_buffer_entry(struct buffer_entry *entry)
{
	struct block_entry *block_entry, *block_next;

	udp_stream_release(entry);

	iio_buffer_stream_cancel(entry->buf_stream);

	if (!NO_THREADS) {
		iio_task_stop(entry->dequeue_task);
		iio_task_stop(entry->enqueue_task);
	}

	iio_task_destroy(entry->enqueue_task);
	iio_task_destroy(entry->dequeue_task);

	iio_mutex_lock(entry->lock);

	for (block_entry = SLIST_FIRST(&entry->blocklist); block_entry; block_entry = block_next) {
		block_next = SLIST_NEXT(block_entry, entry);
		free_block_entry(block_entry);
	}

	iio_mutex_unlock(entry->lock);

	iio_buffer_close(entry->buf_stream);
	iio_mutex_destroy(entry->lock);
	free(entry->words);
	free(entry);
}

static void handle_print(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	struct iiod_buf buf;

	if (pdata->xml_zstd) {
		buf.ptr = (void *)pdata->xml_zstd;
		buf.size = pdata->xml_zstd_len;

		iiod_io_send_response(io, (int32_t)pdata->xml_zstd_len, &buf, 1);
	} else {
		iiod_io_send_response_code(io, -EINVAL);
	}
}

static void handle_timeout(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	int ret;

	ret = iio_context_set_timeout(pdata->ctx, cmd->code);
	iiod_io_send_response_code(io, ret);
}

static void handle_nop(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);

	/* Simply return success - this is a no-op */
	iiod_io_send_response_code(io, 0);
}

static struct buffer_entry *get_iio_buffer_entry_unlocked(
		struct parser_pdata *pdata, const struct iiod_command *cmd)
{
	const struct iio_device *dev;
	struct buffer_entry *entry;

	dev = iio_context_get_device(pdata->ctx, cmd->dev);
	if (!dev)
		return iio_ptr(-EINVAL);

	SLIST_FOREACH(entry, &bufferlist, entry)
	{
		if (entry->dev == dev && entry->idx == (cmd->code & 0xffff))
			return entry;
	}

	return iio_ptr(-EBADF);
}

static const struct iio_attr *get_attr(struct parser_pdata *pdata, const struct iiod_command *cmd)
{
	const struct iio_buffer *buf;
	const struct iio_device *dev;
	const struct iio_channel *chn;
	uint16_t arg1 = (uint16_t)((uint32_t)cmd->code >> 16),
		 arg2 = (uint16_t)(cmd->code & 0xffff);

	dev = iio_context_get_device(pdata->ctx, cmd->dev);
	if (!dev)
		return NULL;

	switch (cmd->op) {
	case IIOD_OP_READ_ATTR:
	case IIOD_OP_WRITE_ATTR:
		return iio_device_get_attr(dev, arg1);
	case IIOD_OP_READ_DBG_ATTR:
	case IIOD_OP_WRITE_DBG_ATTR:
		return iio_device_get_debug_attr(dev, arg1);
	case IIOD_OP_READ_DEV_EVT_ATTR:
	case IIOD_OP_WRITE_DEV_EVT_ATTR:
		return iio_device_get_event_attr(dev, arg1);
	case IIOD_OP_READ_FWU_ATTR:
	case IIOD_OP_WRITE_FWU_ATTR:
		return iio_device_get_fwu_attr(dev, arg1, (enum iio_fwu_file)arg2);
	case IIOD_OP_READ_BUF_ATTR:
	case IIOD_OP_WRITE_BUF_ATTR:
		buf = iio_device_get_buffer(dev, arg2);
		if (!buf)
			break;

		return iio_buffer_get_attr(buf, arg1);
	case IIOD_OP_READ_CHN_ATTR:
	case IIOD_OP_WRITE_CHN_ATTR:
		chn = iio_device_get_channel(dev, arg2);
		if (!chn)
			break;

		return iio_channel_get_attr(chn, arg1);
	case IIOD_OP_READ_CHN_EVT_ATTR:
	case IIOD_OP_WRITE_CHN_EVT_ATTR:
		chn = iio_device_get_channel(dev, arg2);
		if (!chn)
			break;

		return iio_channel_get_event_attr(chn, arg1);
	default:
		break;
	}

	return NULL;
}

static void handle_read_attr(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	ssize_t ret = -EINVAL;
	char buf[READ_ATTR_BUF_SIZE];
	const struct iio_attr *attr;
	struct iiod_buf iiod_buf;

	attr = get_attr(pdata, cmd);
	if (attr)
		ret = iio_attr_read_raw(attr, buf, sizeof(buf));

	if (ret < 0) {
		iiod_io_send_response_code(io, (int32_t)ret);
	} else {
		iiod_buf.ptr = buf;
		iiod_buf.size = ret;

		/* TODO: async? */
		iiod_io_send_response(io, (int32_t)ret, &iiod_buf, 1);
	}
}

static void handle_write_attr(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	const struct iio_attr *attr;
	ssize_t ret = -EINVAL;
	uint64_t len;
	struct iiod_buf buf;

	attr = get_attr(pdata, cmd);
	if (!attr)
		goto out_send_response;

	buf.ptr = &len;
	buf.size = sizeof(len);

	ret = iiod_command_data_read(cmd_data, &buf);
	if (ret < 0)
		goto out_send_response;

	buf.ptr = malloc(len);
	if (!buf.ptr) {
		ret = -ENOMEM;
		goto out_send_response;
	}

	buf.size = (size_t)len;

	ret = iiod_command_data_read(cmd_data, &buf);
	if (ret < 0)
		goto out_free_buf;

	ret = iio_attr_write_raw(attr, buf.ptr, (size_t)len);

out_free_buf:
	free(buf.ptr);
out_send_response:
	iiod_io_send_response_code(io, (int32_t)ret);
}

static void handle_gettrig(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	const struct iio_context *ctx = pdata->ctx;
	const struct iio_device *dev, *trigger;
	unsigned int i;
	int ret = -EINVAL;

	dev = iio_context_get_device(ctx, cmd->dev);
	if (!dev)
		goto out_send_response;

	trigger = iio_device_get_trigger(dev);
	ret = iio_err(trigger);
	if (ret)
		goto out_send_response;

	for (i = 0; i < iio_context_get_devices_count(ctx); i++)
		if (trigger == iio_context_get_device(ctx, i))
			break;

	ret = i < iio_context_get_devices_count(ctx) ? (int)i : -ENODEV;

out_send_response:
	iiod_io_send_response_code(io, ret);
}

static void handle_settrig(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	const struct iio_context *ctx = pdata->ctx;
	const struct iio_device *dev, *trigger;
	int ret = -EINVAL;

	dev = iio_context_get_device(ctx, cmd->dev);
	if (!dev)
		goto out_send_response;

	if (cmd->code == -1) {
		trigger = NULL;
	} else {
		trigger = iio_context_get_device(ctx, cmd->code);
		if (!trigger)
			goto out_send_response;
	}

	ret = iio_device_set_trigger(dev, trigger);

out_send_response:
	iiod_io_send_response_code(io, ret);
}

static void handle_refresh_format(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	const struct iio_device *dev;
	struct iio_channel *chn;
	struct iiod_buf iiod_buf;
	char format_str[256];
	uint16_t chn_idx = (uint16_t)(cmd->code & 0xffff);
	ssize_t ret;

	dev = iio_context_get_device(pdata->ctx, cmd->dev);
	if (!dev) {
		ret = -ENODEV;
		goto out_send_error;
	}

	chn = (struct iio_channel *)iio_device_get_channel(dev, chn_idx);
	if (!chn) {
		ret = -EINVAL;
		goto out_send_error;
	}

	ret = iio_channel_refresh_format(chn);
	if (ret < 0)
		goto out_send_error;

	if (WITH_IIOD_V0_COMPAT)
		invalidate_sample_size_cache(dev);

	const struct iio_data_format *fmt = iio_channel_get_data_format(chn);
	char endian = fmt->is_be ? 'b' : 'l';
	char sign = fmt->is_float ? 'f' : (fmt->is_signed ? 's' : 'u');
	char repeat[12] = "";

	if (fmt->repeat > 1)
		iio_snprintf(repeat, sizeof(repeat), "X%u", fmt->repeat);

	ret = iio_snprintf(format_str, sizeof(format_str), "%ce:%c%u/%u%s>>%u", endian, sign,
			fmt->bits, fmt->length, repeat, fmt->shift);
	if (ret < 0)
		goto out_send_error;

	iiod_buf.ptr = format_str;
	iiod_buf.size = ret;
	iiod_io_send_response(io, (int32_t)ret, &iiod_buf, 1);
	return;

out_send_error:
	iiod_io_send_response_code(io, (int32_t)ret);
}

static int buffer_enqueue_block(void *priv, void *d)
{
	struct block_entry *entry = d;
	intptr_t ret;

	ret = iio_block_enqueue(entry->block, (size_t)entry->bytes_used, entry->cyclic);
	if (ret) {
		/* Shift the error code by 16 bits to the left. This notifies
		 * the client that the error happened during the enqueue, and
		 * not the dequeue of the block. */
		ret <<= 16;
		goto out_send_response;
	}

	if (entry->cyclic)
		goto out_send_response;

	ret = iio_task_token_enqueue(entry->dequeue_token);
	if (ret)
		goto out_send_response;

	return 0;

out_send_response:
	iiod_io_send_response_code(entry->io, (int32_t)ret);
	return 0;
}

static int buffer_dequeue_block(void *priv, void *d)
{
	struct buffer_entry *buffer = priv;
	struct block_entry *entry = d;
	struct iiod_buf data;
	unsigned int nb_data = 0;
	intptr_t ret;

	ret = iio_block_dequeue(entry->block, false);
	if (ret < 0)
		goto out_send_response;

	if (!buffer->is_tx) {
		if (WITH_IIOD_USB_DMABUF && entry->dmabuf_fd > 0) {
			/* We need to send the error code before the data.
			 * If usb_transfer_dmabuf() fails, we're screwed... */
			iiod_io_send_response_code(entry->io, (int32_t)entry->bytes_used);

			return usb_transfer_dmabuf(
					buffer->pdata->fd_out, entry->dmabuf_fd, entry->bytes_used);
		}

		data.ptr = iio_block_start(entry->block);
		data.size = (char *)iio_block_end(entry->block) - (char *)data.ptr;
		nb_data++;

		ret = data.size;
	}

out_send_response:
	iiod_io_send_response(entry->io, (int32_t)ret, &data, nb_data);
	return 0;
}

static void handle_open_buffer(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	const struct iio_context *ctx = pdata->ctx;
	struct iio_channels_mask *mask;
	const struct iio_device *dev;
	struct iio_channel *chn;
	struct buffer_entry *entry;
	struct iio_buffer_stream *buf_stream;
	struct iio_buffer *buf;
	struct iiod_buf data;
	unsigned int i, nb_channels;
	size_t nb_words;
	int ret = -EINVAL;

	dev = iio_context_get_device(ctx, cmd->dev);
	if (!dev)
		goto err_send_response;

	entry = zalloc(sizeof(*entry));
	if (!entry) {
		ret = -ENOMEM;
		goto err_send_response;
	}

	entry->pdata = pdata;

	nb_channels = iio_device_get_channels_count(dev);
	nb_words = (nb_channels + 31) / 32;

	entry->words = malloc(nb_words * 4);
	if (!entry->words) {
		ret = -ENOMEM;
		goto err_free_entry;
	}

	/* TODO: endianness */
	data.ptr = entry->words;
	data.size = nb_words * 4;

	/* Read the mask whatever the answer will be: left unread, it would be
	 * taken for the next command */
	ret = iiod_command_data_read(cmd_data, &data);
	if (ret < 0)
		goto err_free_words;

	if (!iio_err(get_iio_buffer_entry(pdata, cmd))) {
		/* No error? This buffer already exists, so return
		 * -EEXIST. */
		ret = -EEXIST;
		goto err_free_words;
	}

	/* Create a temporary mask object */
	mask = iio_create_channels_mask(nb_channels);
	if (!mask) {
		ret = -ENOMEM;
		goto err_free_words;
	}

	entry->dev = dev;
	entry->idx = (uint16_t)cmd->code;

	/* Fill it according to the "words" bitmask */
	for (i = 0; i < nb_channels; i++) {
		chn = iio_device_get_channel(dev, i);

		if (IIO_TEST_BIT(entry->words, i))
			iio_channel_enable(chn, mask);
		else
			iio_channel_disable(chn, mask);
	}

	entry->enqueue_task = iio_task_create(buffer_enqueue_block, entry, "buffer-enqueue");
	ret = iio_err(entry->enqueue_task);
	if (ret)
		goto err_free_mask;

	entry->dequeue_task = iio_task_create(buffer_dequeue_block, entry, "buffer-dequeue");
	ret = iio_err(entry->dequeue_task);
	if (ret)
		goto err_destroy_enqueue_task;

	entry->lock = iio_mutex_create();
	ret = iio_err(entry->lock);
	if (ret)
		goto err_destroy_dequeue_task;

	iio_mutex_lock(buflist_lock);
	if (!iio_err(get_iio_buffer_entry_unlocked(pdata, cmd))) {
		iio_mutex_unlock(buflist_lock);
		ret = -EEXIST;
		goto err_destroy_lock;
	}
	iio_mutex_unlock(buflist_lock);

	buf = iio_device_get_buffer(dev, entry->idx);
	if (!buf) {
		ret = -ENODEV;
		goto err_destroy_lock;
	}

	buf_stream = iio_buffer_open(buf, mask);
	ret = iio_err(buf_stream);
	if (ret)
		goto err_destroy_lock;

	/* Rewrite the "words" bitmask according to the mask object,
	 * which may have been modified when creating the buffer. */
	for (i = 0; i < nb_channels; i++) {
		chn = iio_device_get_channel(dev, i);

		if (iio_channel_is_enabled(chn, mask))
			entry->words[IIO_BIT_WORD(i)] |= IIO_BIT_MASK(i);
		else
			entry->words[IIO_BIT_WORD(i)] &= ~IIO_BIT_MASK(i);
	}

	entry->is_tx = iio_buffer_is_output(buf);

	/* Success, destroy the temporary mask object */
	iio_channels_mask_destroy(mask);

	entry->buf_stream = buf_stream;
	entry->pdata = pdata;

	iio_mutex_lock(buflist_lock);
	SLIST_INSERT_HEAD(&bufferlist, entry, entry);
	iio_mutex_unlock(buflist_lock);

	IIO_DEBUG("Buffer %u created.\n", entry->idx);

	if (!NO_THREADS) {
		iio_task_start(entry->enqueue_task);
		iio_task_start(entry->dequeue_task);
	}

	/* Send the success code + updated mask back */
	iiod_io_send_response(io, (int32_t)data.size, &data, 1);
	return;

err_destroy_lock:
	iio_mutex_destroy(entry->lock);
err_destroy_dequeue_task:
	iio_task_destroy(entry->dequeue_task);
err_destroy_enqueue_task:
	iio_task_destroy(entry->enqueue_task);
err_free_mask:
	iio_channels_mask_destroy(mask);
err_free_words:
	free(entry->words);
err_free_entry:
	free(entry);
err_send_response:
	iiod_io_send_response_code(io, ret);
}

static struct buffer_entry *get_iio_buffer_entry(
		struct parser_pdata *pdata, const struct iiod_command *cmd)
{
	struct buffer_entry *entry;

	iio_mutex_lock(buflist_lock);
	entry = get_iio_buffer_entry_unlocked(pdata, cmd);
	iio_mutex_unlock(buflist_lock);

	return entry;
}

static struct iio_block *get_iio_block_unlocked(struct buffer_entry *entry_buf,
		const struct iiod_command *cmd, struct block_entry **entry_ptr)
{
	struct block_entry *entry;
	struct iio_block *block = NULL;

	SLIST_FOREACH(entry, &entry_buf->blocklist, entry)
	{
		if (entry->idx == cmd->code >> 16) {
			block = entry->block;
			break;
		}
	}

	if (block && entry_ptr)
		*entry_ptr = entry;

	return block ? block : iio_ptr(-EBADF);
}

static struct iio_block *get_iio_block(struct parser_pdata *pdata, struct buffer_entry *entry_buf,
		const struct iiod_command *cmd, struct block_entry **entry_ptr)
{
	struct iio_block *block = NULL;

	iio_mutex_lock(entry_buf->lock);
	block = get_iio_block_unlocked(entry_buf, cmd, entry_ptr);
	iio_mutex_unlock(entry_buf->lock);

	return block;
}

static void handle_close_buffer(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	struct buffer_entry *entry;
	int ret = -ENODEV;

	iio_mutex_lock(buflist_lock);

	entry = get_iio_buffer_entry_unlocked(pdata, cmd);
	ret = iio_err(entry);
	if (ret) {
		iio_mutex_unlock(buflist_lock);
		goto out_send_response;
	}

	SLIST_REMOVE(&bufferlist, entry, buffer_entry, entry);
	iio_mutex_unlock(buflist_lock);
	free_buffer_entry(entry);
	ret = 0;

	IIO_DEBUG("Buffer %u freed.\n", cmd->code);

out_send_response:
	iiod_io_send_response_code(io, ret);
}

/* The buffer was just enabled: start its UDP stream if a setup is pending.
 * The setup is used up whatever start() returns. */
static int udp_stream_start(struct buffer_entry *entry)
{
	int ret;

	if (!udp_stream_ops || !entry->udp_setup || entry->udp_active)
		return 0;

	entry->udp_setup = false;

	ret = udp_stream_ops->start(udp_stream_priv, entry);
	if (!ret)
		entry->udp_active = true;

	return ret;
}

static void handle_set_enabled_buffer(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data, bool enabled)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	struct buffer_entry *entry;
	int ret;

	entry = get_iio_buffer_entry(pdata, cmd);
	ret = iio_err(entry);
	if (ret)
		goto out_send_response;

	if (enabled) {
		ret = iio_buffer_stream_start(entry->buf_stream);

		if (NO_THREADS) {
			iio_task_start(entry->enqueue_task);
			iio_task_start(entry->dequeue_task);
		}

		if (!ret)
			ret = udp_stream_start(entry);
	} else {
		udp_stream_stop(entry);

		if (NO_THREADS) {
			iio_task_stop(entry->enqueue_task);
			iio_task_stop(entry->dequeue_task);
		}

		ret = iio_buffer_stream_stop(entry->buf_stream);
	}

out_send_response:
	iiod_io_send_response_code(io, ret);
}

static void handle_enable_buffer(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	handle_set_enabled_buffer(pdata, cmd, cmd_data, true);
}

static void handle_disable_buffer(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	handle_set_enabled_buffer(pdata, cmd, cmd_data, false);
}

static void handle_udp_stream_setup(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	uint8_t req_tail[IIOD_UDP_STREAM_REQ_LEN], resp_tail[IIOD_UDP_STREAM_RESP_LEN];
	struct iiod_udp_stream_resp resp = { 0 };
	struct iiod_udp_stream_req req;
	struct buffer_entry *entry;
	struct iiod_buf buf;
	int ret;

	/* Read the request whatever the answer will be: left unread, it would
	 * be taken for the next command. */
	buf.ptr = req_tail;
	buf.size = sizeof(req_tail);

	ret = iiod_command_data_read(cmd_data, &buf);
	if (ret < 0)
		goto out_send_response;

	if (!udp_stream_ops) {
		/* A client must not send it: this server does not advertise
		 * iiod,udp-stream */
		IIO_WARNING("UDP stream setup for device %u buffer %u refused: no UDP stream provider\n",
				(unsigned int)cmd->dev, (unsigned int)cmd->code);
		ret = -ENOTSUP;
		goto out_send_response;
	}

	entry = get_iio_buffer_entry(pdata, cmd);
	if (iio_err(entry)) {
		/* No such device, or the buffer is not open */
		ret = -EINVAL;
		goto out_send_response;
	}

	/* A running stream must be stopped (disabled) before a new setup */
	if (entry->udp_active) {
		ret = -EBUSY;
		goto out_send_response;
	}

	iiod_udp_stream_req_unpack(req_tail, &req);

	ret = udp_stream_ops->setup(udp_stream_priv, entry, &req, &resp);
	if (ret) {
		/* A positive code would be read as the length of a response tail */
		if (ret > 0)
			ret = -EIO;
		goto out_send_response;
	}

	entry->udp_setup = true;

	iiod_udp_stream_resp_pack(&resp, resp_tail);
	buf.ptr = resp_tail;
	buf.size = sizeof(resp_tail);

	iiod_io_send_response(io, IIOD_UDP_STREAM_RESP_LEN, &buf, 1);
	return;

out_send_response:
	iiod_io_send_response_code(io, ret);
}

static void handle_create_block(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct buffer_entry *buf_entry;
	struct block_entry *entry;
	struct iio_block *block;
	struct iiod_buf data;
	uint64_t block_size;
	struct iiod_io *io;
	int ret, ep_fd;

	io = iiod_command_create_io(cmd, cmd_data);
	ret = iio_err(io);
	if (ret) {
		/* TODO: How to handle this error? */
		return;
	}

	data.ptr = &block_size;
	data.size = sizeof(block_size);

	ret = iiod_command_data_read(cmd_data, &data);
	if (ret < 0)
		goto out_send_response;

	buf_entry = get_iio_buffer_entry(pdata, cmd);
	ret = iio_err(buf_entry);
	if (ret)
		goto out_send_response;

	block = get_iio_block(pdata, buf_entry, cmd, NULL);
	ret = iio_err(block);
	if (ret == 0) {
		/* No error? This block already exists, so return
		 * -EEXIST. */
		ret = -EEXIST;
		goto out_send_response;
	}

	block = iio_buffer_stream_create_block(buf_entry->buf_stream, (size_t)block_size);
	ret = iio_err(block);
	if (ret)
		goto out_send_response;

	entry = zalloc(sizeof(*entry));
	if (!entry) {
		ret = -ENOMEM;
		goto out_block_destroy;
	}

	entry->block = block;
	entry->io = io;
	entry->idx = (uint16_t)((uint32_t)cmd->code >> 16);

	entry->enqueue_token = iio_task_token_create(buf_entry->enqueue_task, entry);
	ret = iio_err(entry->enqueue_token);
	if (ret)
		goto out_free_entry;

	entry->dequeue_token = iio_task_token_create(buf_entry->dequeue_task, entry);
	ret = iio_err(entry->dequeue_token);
	if (ret)
		goto out_destroy_token;

	if (WITH_IIOD_USB_DMABUF && pdata->is_usb) {
		entry->dmabuf_fd = iio_block_get_dmabuf_fd(block);
		if (entry->dmabuf_fd > 0) {
			ep_fd = buf_entry->is_tx ? pdata->fd_in : pdata->fd_out;
			entry->ep_fd = ep_fd;

			ret = usb_attach_dmabuf(ep_fd, entry->dmabuf_fd);
			if (!ret) {
				/* We could attach to functionfs. Disable CPU
				 * access to the block as we won't need it. */
				iio_block_disable_cpu_access(block, true);
			} else {
				/* If we can't attach - no problem. The
				 * data will be transferred the regular way. */
				entry->dmabuf_fd = -ENOSYS;
			}
		}
	}

	/* Keep a reference to the iiod_io until the block is freed. */
	iiod_io_ref(io);

	iio_mutex_lock(buf_entry->lock);
	SLIST_INSERT_HEAD(&buf_entry->blocklist, entry, entry);
	iio_mutex_unlock(buf_entry->lock);

	goto out_send_response;

out_destroy_token:
	iio_task_token_destroy(entry->enqueue_token);
out_free_entry:
	free(entry);
out_block_destroy:
	iio_block_destroy(block);
out_send_response:
	iiod_io_send_response_code(io, ret);
	iiod_io_unref(io);
}

static void handle_free_block(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct buffer_entry *buf_entry;
	struct block_entry *entry;
	struct iio_block *block;
	struct iiod_io *io;
	int ret;

	buf_entry = get_iio_buffer_entry(pdata, cmd);
	ret = iio_err(buf_entry);
	if (ret)
		goto out_send_response;

	iio_mutex_lock(buf_entry->lock);

	block = get_iio_block_unlocked(buf_entry, cmd, &entry);
	ret = iio_err(block);
	if (ret) {
		iio_mutex_unlock(buf_entry->lock);
		goto out_send_response;
	}

	/* make sure the block is not being used by the enqueue or dequeue tasks */
	iio_task_cancel_sync(entry->enqueue_token, -1);
	iio_task_cancel_sync(entry->dequeue_token, -1);

	if (WITH_IIOD_USB_DMABUF && entry->dmabuf_fd > 0)
		usb_detach_dmabuf(entry->ep_fd, entry->dmabuf_fd);

	SLIST_REMOVE(&buf_entry->blocklist, entry, block_entry, entry);
	free_block_entry(entry);

	iio_mutex_unlock(buf_entry->lock);

	IIO_DEBUG("Block %u freed.\n", cmd->code);

out_send_response:
	/* We may have freed the block's iiod_io, so create a new one to
	 * answer the request. */
	io = iiod_command_create_io(cmd, cmd_data);
	if (iio_err(io)) {
		/* TODO: How to handle the error? */
		return;
	}
	iiod_io_send_response_code(io, ret);
	iiod_io_unref(io);
}

static void handle_transfer_block(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct buffer_entry *entry;
	struct block_entry *block_entry;
	struct iio_block *block;
	struct iiod_buf readbuf;
	uint64_t bytes_used;
	int ret;

	entry = get_iio_buffer_entry(pdata, cmd);
	ret = iio_err(entry);
	if (ret) {
		IIO_PERROR(ret, "handle_transfer_block: Could not find IIO buffer");
		return;
	}

	iio_mutex_lock(entry->lock);

	block = get_iio_block_unlocked(entry, cmd, &block_entry);
	ret = iio_err(block);
	if (ret) {
		IIO_PERROR(ret, "handle_transfer_block: Could not find IIO block");
		goto out_unlock;
	}

	readbuf.ptr = &bytes_used;
	readbuf.size = 8;

	/* Read bytes_used */
	ret = iiod_command_data_read(cmd_data, &readbuf);
	if (ret < 0)
		goto out_send_response;

	if (bytes_used == 0) {
		IIO_ERROR("Cannot enqueue a block with size 0\n");
		ret = -EINVAL;
		goto out_send_response;
	}

	/* Read the data into the block if we are dealing with a TX buffer */
	if (entry->is_tx) {
		if (WITH_IIOD_USB_DMABUF && block_entry->dmabuf_fd > 0) {
			ret = usb_transfer_dmabuf(pdata->fd_in, block_entry->dmabuf_fd, bytes_used);
			if (ret)
				goto out_send_response;
		} else {
			readbuf.ptr = iio_block_start(block);
			readbuf.size = (char *)iio_block_end(block) - (char *)readbuf.ptr;

			ret = iiod_command_data_read(cmd_data, &readbuf);
			if (ret < 0)
				goto out_send_response;
		}
	}

	block_entry->bytes_used = bytes_used;
	block_entry->cyclic = cmd->op == IIOD_OP_ENQUEUE_BLOCK_CYCLIC;

	ret = iio_task_token_enqueue(block_entry->enqueue_token);
	if (ret)
		goto out_send_response;

out_unlock:
	iio_mutex_unlock(entry->lock);
	/* The return code and/or data will be sent from the task handler. */
	return;
out_send_response:
	iio_mutex_unlock(entry->lock);
	iiod_io_send_response_code(block_entry->io, ret);
}

static void handle_retry_dequeue_block(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct buffer_entry *entry;
	struct block_entry *block_entry;
	struct iio_block *block;
	int ret;

	entry = get_iio_buffer_entry(pdata, cmd);
	ret = iio_err(entry);
	if (ret) {
		IIO_PERROR(ret, "handle_transfer_block: Could not find IIO buffer");
		return;
	}

	iio_mutex_lock(entry->lock);

	block = get_iio_block_unlocked(entry, cmd, &block_entry);
	ret = iio_err(block);
	if (ret) {
		IIO_PERROR(ret, "handle_transfer_block: Could not find IIO block");
		goto out_unlock;
	}

	ret = iio_task_token_enqueue(block_entry->dequeue_token);
	if (ret)
		goto out_send_response;

out_unlock:
	iio_mutex_unlock(entry->lock);
	/* The return code and/or data will be sent from the task handler. */
	return;

out_send_response:
	iio_mutex_unlock(entry->lock);
	iiod_io_send_response_code(block_entry->io, ret);
}

void iiod_set_event(struct iio_event_stream *stream, const struct iio_event *event,
		int err_code_or_zero)
{
	struct evstream_entry *elm, *entry = NULL;
	struct iiod_buf buf = {
		.ptr = (void *)event,
		.size = sizeof(*event),
	};

	iio_mutex_lock(evlist_lock);

	SLIST_FOREACH(elm, &evlist, entry)
	{
		if (elm->stream == stream) {
			entry = elm;
			break;
		}
	}

	iio_mutex_unlock(evlist_lock);

	if (err_code_or_zero)
		iiod_io_send_response_code(entry->io, err_code_or_zero);
	else
		iiod_io_send_response(entry->io, sizeof(*event), &buf, 1);
}

static int evstream_read(void *priv, void *d)
{
	struct evstream_entry *entry = priv;
	struct iio_event event;
	struct iiod_buf buf = {
		.ptr = &event,
		.size = sizeof(event),
	};
	int ret;

	ret = iio_event_stream_read(entry->stream, &event, false);
	if (ret == -EAGAIN) {
		/* If iio_event_stream_read() returned -EAGAIN for a blocking
		 * read, trust that the application will call iiod_set_event(). */
		return 0;
	}

	if (ret < 0)
		return iiod_io_send_response_code(entry->io, ret);

	return iiod_io_send_response(entry->io, sizeof(event), &buf, 1);
}

static void handle_create_evstream(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	const struct iio_context *ctx = pdata->ctx;
	const struct iio_device *dev;
	struct evstream_entry *entry;
	struct iiod_io *io;
	int ret = -EINVAL;

	io = iiod_command_create_io(cmd, cmd_data);
	ret = iio_err(io);
	if (ret) {
		/* TODO: How to handle this error? */
		return;
	}

	dev = iio_context_get_device(ctx, cmd->dev);
	if (!dev)
		goto out_send_response;

	entry = zalloc(sizeof(*entry));
	if (!entry) {
		ret = -ENOMEM;
		goto out_send_response;
	}

	entry->io = io;
	entry->dev = dev;
	entry->client_id = cmd->client_id;
	entry->pdata = pdata;

	entry->stream = iio_device_create_event_stream(dev);
	ret = iio_err(entry->stream);
	if (ret) {
		free(entry);
		goto out_send_response;
	}

	entry->task = iio_task_create(evstream_read, entry, "evstream-read");
	ret = iio_err(entry->task);
	if (ret) {
		iio_event_stream_destroy(entry->stream);
		free(entry);
		goto out_send_response;
	}

	iio_task_start(entry->task);

	/* Keep a reference to the iiod_io until the evstream is freed. */
	iiod_io_ref(io);

	iio_mutex_lock(evlist_lock);
	SLIST_INSERT_HEAD(&evlist, entry, entry);
	iio_mutex_unlock(evlist_lock);

out_send_response:
	iiod_io_send_response_code(io, ret);
	iiod_io_unref(io);
}

static struct evstream_entry *get_evstream(struct parser_pdata *pdata,
		const struct iiod_command *cmd, uint16_t idx, bool remove)
{
	const struct iio_context *ctx = pdata->ctx;
	const struct iio_device *dev;
	struct evstream_entry *entry;

	dev = iio_context_get_device(ctx, cmd->dev);
	if (!dev)
		return NULL;

	iio_mutex_lock(evlist_lock);
	SLIST_FOREACH(entry, &evlist, entry)
	{
		if (entry->client_id == idx && entry->dev == dev && entry->pdata == pdata) {
			break;
		}
	}

	if (entry && remove)
		SLIST_REMOVE(&evlist, entry, evstream_entry, entry);

	iio_mutex_unlock(evlist_lock);

	return entry;
}

static void free_evstream(struct evstream_entry *entry)
{
	iio_event_stream_destroy(entry->stream);
	iiod_io_cancel(entry->io);

	iio_task_stop(entry->task);
	iio_task_destroy(entry->task);

	iiod_io_unref(entry->io);
	free(entry);
}

static void handle_free_evstream(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct evstream_entry *entry;
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	int ret = 0;

	entry = get_evstream(pdata, cmd, (uint16_t)cmd->code, true);
	if (!entry) {
		ret = -EBADF;
		goto out_send_response;
	}

	free_evstream(entry);

out_send_response:
	iiod_io_send_response_code(io, ret);
}

static void handle_read_event(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct evstream_entry *entry;
	int ret;

	entry = get_evstream(pdata, cmd, cmd->client_id, false);
	if (!entry) {
		/* TODO: How to handle this error? */
		return;
	}

	if (cmd->code) {
		struct iio_event event;
		struct iiod_buf buf = {
			.ptr = &event,
			.size = sizeof(event),
		};

		/* Nonblock mode: run iio_event_stream_read() inline,
		 * and respond here. */
		ret = iio_event_stream_read(entry->stream, &event, true);
		if (ret < 0)
			iiod_io_send_response_code(entry->io, ret);
		else
			iiod_io_send_response(entry->io, sizeof(event), &buf, 1);
	} else {
		/* Blocking mode: defer the answer. */
		ret = iio_task_enqueue_autoclear(entry->task, entry);
		if (ret)
			iiod_io_send_response_code(entry->io, ret);
	}
}

static void handle_reg_read(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	const struct iio_context *ctx = pdata->ctx;
	const struct iio_device *dev;
	uint32_t address, value;
	struct iiod_buf buf;
	int ret;

	dev = iio_context_get_device(ctx, cmd->dev);
	if (!dev) {
		ret = -ENODEV;
		goto out_send_response;
	}

	address = (uint32_t)cmd->code;

	ret = iio_device_reg_read((struct iio_device *)dev, address, &value);
	if (ret < 0) {
		iiod_io_send_response_code(io, ret);
	} else {
		buf.ptr = &value;
		buf.size = sizeof(value);
		iiod_io_send_response(io, sizeof(value), &buf, 1);
	}

	return;

out_send_response:
	iiod_io_send_response_code(io, ret);
}

static void handle_reg_write(struct parser_pdata *pdata, const struct iiod_command *cmd,
		struct iiod_command_data *cmd_data)
{
	struct iiod_io *io = iiod_command_get_default_io(cmd_data);
	const struct iio_context *ctx = pdata->ctx;
	const struct iio_device *dev;
	uint32_t address, value;
	struct iiod_buf buf;
	int ret;

	dev = iio_context_get_device(ctx, cmd->dev);
	if (!dev) {
		ret = -ENODEV;
		goto out_send_response;
	}

	address = (uint32_t)cmd->code;
	buf.ptr = &value;
	buf.size = sizeof(value);
	ret = iiod_command_data_read(cmd_data, &buf);
	if (ret < 0)
		goto out_send_response;

	ret = iio_device_reg_write((struct iio_device *)dev, address, value);

out_send_response:
	iiod_io_send_response_code(io, ret);
}

typedef void (*iiod_opcode_fn)(struct parser_pdata *, const struct iiod_command *,
		struct iiod_command_data *cmd_data);

static const iiod_opcode_fn iiod_op_functions[] = {
	[IIOD_OP_PRINT] = handle_print,
	[IIOD_OP_TIMEOUT] = handle_timeout,
	[IIOD_OP_READ_ATTR] = handle_read_attr,
	[IIOD_OP_READ_DBG_ATTR] = handle_read_attr,
	[IIOD_OP_READ_BUF_ATTR] = handle_read_attr,
	[IIOD_OP_READ_CHN_ATTR] = handle_read_attr,
	[IIOD_OP_READ_DEV_EVT_ATTR] = handle_read_attr,
	[IIOD_OP_READ_CHN_EVT_ATTR] = handle_read_attr,
	[IIOD_OP_WRITE_ATTR] = handle_write_attr,
	[IIOD_OP_WRITE_DBG_ATTR] = handle_write_attr,
	[IIOD_OP_WRITE_BUF_ATTR] = handle_write_attr,
	[IIOD_OP_WRITE_CHN_ATTR] = handle_write_attr,
	[IIOD_OP_WRITE_DEV_EVT_ATTR] = handle_write_attr,
	[IIOD_OP_WRITE_CHN_EVT_ATTR] = handle_write_attr,
	[IIOD_OP_GETTRIG] = handle_gettrig,
	[IIOD_OP_SETTRIG] = handle_settrig,

	[IIOD_OP_OPEN_BUFFER] = handle_open_buffer,
	[IIOD_OP_CLOSE_BUFFER] = handle_close_buffer,
	[IIOD_OP_ENABLE_BUFFER] = handle_enable_buffer,
	[IIOD_OP_DISABLE_BUFFER] = handle_disable_buffer,

	[IIOD_OP_CREATE_BLOCK] = handle_create_block,
	[IIOD_OP_FREE_BLOCK] = handle_free_block,
	[IIOD_OP_TRANSFER_BLOCK] = handle_transfer_block,
	[IIOD_OP_ENQUEUE_BLOCK_CYCLIC] = handle_transfer_block,
	[IIOD_OP_RETRY_DEQUEUE_BLOCK] = handle_retry_dequeue_block,

	[IIOD_OP_CREATE_EVSTREAM] = handle_create_evstream,
	[IIOD_OP_FREE_EVSTREAM] = handle_free_evstream,
	[IIOD_OP_READ_EVENT] = handle_read_event,

	[IIOD_OP_REG_READ] = handle_reg_read,
	[IIOD_OP_REG_WRITE] = handle_reg_write,

	[IIOD_OP_REFRESH_FORMAT] = handle_refresh_format,

	[IIOD_OP_NOP] = handle_nop,

	[IIOD_OP_READ_FWU_ATTR] = handle_read_attr,
	[IIOD_OP_WRITE_FWU_ATTR] = handle_write_attr,

	[IIOD_OP_UDP_STREAM_SETUP] = handle_udp_stream_setup,
};

static int iiod_cmd(const struct iiod_command *cmd, struct iiod_command_data *data, void *d)
{
	struct parser_pdata *pdata = d;

	if (cmd->op >= IIOD_NB_OPCODES) {
		IIO_ERROR("Received invalid opcode 0x%x\n", cmd->op);
		return -EINVAL;
	}

	iiod_op_functions[cmd->op](pdata, cmd, data);

	return 0;
}

static ssize_t iiod_read(void *d, const struct iiod_buf *buf, size_t nb)
{
	return read_all(d, buf->ptr, buf->size);
}

static ssize_t iiod_write(void *d, const struct iiod_buf *buf, size_t nb)
{
	return write_all(d, buf->ptr, buf->size);
}

static ssize_t iiod_discard(void *d, size_t bytes)
{
	struct parser_pdata *pdata = d;
	char buf[DISCARD_BUF_SIZE];
	size_t remaining = bytes;

	while (remaining) {
		size_t read_len;
		ssize_t ret;

		if (remaining > sizeof(buf))
			read_len = sizeof(buf);
		else
			read_len = remaining;

		ret = read_all(pdata, buf, read_len);
		if (ret < 0)
			return ret;

		remaining -= (size_t)ret;
	}

	return bytes;
}

static const struct iiod_responder_ops iiod_responder_ops = {
	.cmd = iiod_cmd,
	.read = iiod_read,
	.write = iiod_write,
	.discard = iiod_discard,
};

static void iiod_responder_free_resources(struct parser_pdata *pdata)
{
	struct buffer_entry *buf_entry, *buf_next;
	struct evstream_entry *ev_entry, *ev_next;

	iio_mutex_lock(buflist_lock);

	for (buf_entry = SLIST_FIRST(&bufferlist); buf_entry; buf_entry = buf_next) {
		buf_next = SLIST_NEXT(buf_entry, entry);

		/* Only free the buffers that this client created */
		if (buf_entry->pdata == pdata) {
			SLIST_REMOVE(&bufferlist, buf_entry, buffer_entry, entry);
			free_buffer_entry(buf_entry);
		}
	}

	iio_mutex_unlock(buflist_lock);

	iio_mutex_lock(evlist_lock);

	for (ev_entry = SLIST_FIRST(&evlist); ev_entry; ev_entry = ev_next) {
		ev_next = SLIST_NEXT(ev_entry, entry);

		/* Only free the event streams that this client created */
		if (ev_entry->pdata == pdata) {
			SLIST_REMOVE(&evlist, ev_entry, evstream_entry, entry);
			free_evstream(ev_entry);
		}
	}

	iio_mutex_unlock(evlist_lock);
}

int binary_parse(struct parser_pdata *pdata)
{
	struct iiod_responder *responder;
	int ret;

	responder = iiod_responder_create_sync(&iiod_responder_ops, pdata);
	ret = iio_err(responder);
	if (ret)
		return ret;

	/* TODO: poll main thread pool FD */

	iiod_responder_wait_done(responder);
	iiod_responder_free_resources(pdata);
	iiod_responder_destroy(responder);

	return 0;
}
