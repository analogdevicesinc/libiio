// SPDX-License-Identifier: MIT
/*
 * libiio - Library for interfacing industrial I/O (IIO) devices
 *
 * Copyright (C) 2026 Analog Devices, Inc.
 * Author: Marius Lucacel <marius.lucacel@analog.com>
 */

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iio-config.h"
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
#include <iio/iio-backend.h>
#include <iio/iio-debug.h>
#include <iio/iio-lock.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <math.h>

#include "iio-private.h"

struct iio_context_pdata {
	xmlDoc *doc;
	char *xml_path;
	/*
	 * One context can be shared by several threads, for instance by every
	 * client of iiod-emu. Guards <doc>, which attribute writes mutate in
	 * place, and the per-device register files.
	 */
	struct iio_mutex *lock;
};

struct iio_buffer_pdata {
	const struct iio_device *dev;
	unsigned int idx;
	FILE *file;
	struct iio_mutex *file_lock;
	struct iio_cond *file_ready;
	bool file_is_ready;
};

struct iio_block_pdata {
	struct iio_buffer_pdata *buf;
	void *data;
	size_t size;
	bool queued;
	size_t bytes_to_process;
};

struct iio_register_entry {
	uint32_t addr;
	uint32_t val;
};

struct iio_device_pdata {
	struct iio_register_entry *registers;
	size_t nb_registers;
};

static xmlNode *getNode(xmlNode *parent, const char *node_name, const char *attr_name,
		const char *attr_value)
{
	xmlNode *node;
	xmlAttr *attr;

	if (!parent)
		return NULL;

	for (node = parent->children; node; node = node->next) {
		if (strcmp((char *)node->name, node_name))
			continue;
		if (!attr_name)
			return node;

		for (attr = node->properties; attr; attr = attr->next) {
			if (strcmp((char *)attr->name, attr_name) == 0 &&
					strcmp((char *)attr->children->content, attr_value) == 0) {
				return node;
			}
		}
	}
	return NULL;
}

static xmlNode *find_buffer_node_by_idx(xmlNode *node_device, unsigned int idx)
{
	char idx_str[16];
	xmlNode *n;

	iio_snprintf(idx_str, sizeof(idx_str), "%u", idx);

	for (n = node_device->children; n; n = n->next) {
		xmlAttr *prop;

		if (strcmp((char *)n->name, "buffer"))
			continue;

		for (prop = n->properties; prop; prop = prop->next) {
			if (!strcmp((char *)prop->name, "index") &&
					!strcmp((char *)prop->children->content, idx_str))
				return n;
		}
	}
	return NULL;
}

static xmlNode *find_buffer_attribute_by_idx(
		xmlNode *node_device, unsigned int buf_idx, const char *attr)
{
	xmlNode *buf_node = find_buffer_node_by_idx(node_device, buf_idx);

	if (buf_node) {
		xmlNode *attr_node = getNode(buf_node, "attribute", "name", attr);
		if (attr_node)
			return attr_node;
	}

	/* Legacy format: <buffer-attribute> only applies to buffer 0 */
	if (buf_idx == 0)
		return getNode(node_device, "buffer-attribute", "name", attr);

	return NULL;
}

static xmlNode *getDeviceAttr(
		xmlDoc *doc, const char *device_id, enum iio_attr_type type, const char *attr)
{
	xmlNode *root, *node_device;
	const char *attr_type_name;
	if (!doc)
		return NULL;

	root = xmlDocGetRootElement(doc);
	if (!root)
		return NULL;

	node_device = getNode(root, "device", "id", device_id);
	if (!node_device)
		return NULL;

	switch (type) {
	case IIO_ATTR_TYPE_DEVICE:
		attr_type_name = "attribute";
		break;
	case IIO_ATTR_TYPE_DEBUG:
		attr_type_name = "debug-attribute";
		break;
	case IIO_ATTR_TYPE_DEVICE_EVENT:
		attr_type_name = "event-attribute";
		break;
	case IIO_ATTR_TYPE_BUFFER:
		/* Buffer attributes require special handling for both formats */
		return find_buffer_attribute_by_idx(node_device, 0, attr);
	default:
		return NULL;
	}
	return getNode(node_device, attr_type_name, "name", attr);
}

static xmlNode *getChannelAttr(xmlDoc *doc, const char *device_id, const char *channel_id,
		bool ch_out, const char *attr)
{
	xmlNode *root, *node_device, *node_channel;
	const char *channel_type;
	if (!doc)
		return NULL;

	root = xmlDocGetRootElement(doc);
	node_device = getNode(root, "device", "id", device_id);
	if (!node_device)
		return NULL;

	channel_type = ch_out ? "output" : "input";

	for (node_channel = node_device->children; node_channel;
			node_channel = node_channel->next) {
		if (strcmp((char *)node_channel->name, "channel"))
			continue;
		xmlAttr *prop;
		const char *id = NULL, *type = NULL;
		for (prop = node_channel->properties; prop; prop = prop->next) {
			if (strcmp((char *)prop->name, "id") == 0)
				id = (char *)prop->children->content;
			else if (strcmp((char *)prop->name, "type") == 0)
				type = (char *)prop->children->content;
		}
		if (id && type && strcmp(id, channel_id) == 0 && strcmp(type, channel_type) == 0) {
			return getNode(node_channel, "attribute", "name", attr);
		}
	}
	return NULL;
}

static xmlNode *getChannelEventAttr(xmlDoc *doc, const char *device_id, const char *channel_id,
		bool ch_out, const char *attr)
{
	xmlNode *root, *node_device, *node_channel;
	const char *channel_type;
	if (!doc)
		return NULL;

	root = xmlDocGetRootElement(doc);
	node_device = getNode(root, "device", "id", device_id);
	if (!node_device)
		return NULL;

	channel_type = ch_out ? "output" : "input";

	for (node_channel = node_device->children; node_channel;
			node_channel = node_channel->next) {
		if (strcmp((char *)node_channel->name, "channel"))
			continue;
		xmlAttr *prop;
		const char *id = NULL, *type = NULL;
		for (prop = node_channel->properties; prop; prop = prop->next) {
			if (strcmp((char *)prop->name, "id") == 0)
				id = (char *)prop->children->content;
			else if (strcmp((char *)prop->name, "type") == 0)
				type = (char *)prop->children->content;
		}
		if (id && type && strcmp(id, channel_id) == 0 && strcmp(type, channel_type) == 0) {
			return getNode(node_channel, "event-attribute", "name", attr);
		}
	}
	return NULL;
}

static ssize_t read_device_attr(xmlDoc *doc, const char *device_id, enum iio_attr_type type,
		const char *attr, char *buf, size_t len)
{
	char *value;
	xmlNode *node_attr = getDeviceAttr(doc, device_id, type, attr);
	if (!node_attr)
		return -ENOENT;
	value = (char *)xmlGetProp(node_attr, (const xmlChar *)"value");
	if (!value)
		return -ENOENT;

	iio_strlcpy(buf, value, len);
	xmlFree(value);

	return (ssize_t)strnlen(buf, len) + 1;
}

static int set_attr_value(xmlNode *node_attr, const char *buf, size_t len)
{
	char *val = iio_strndup(buf, len);

	if (!val)
		return -ENOMEM;

	xmlSetProp(node_attr, (const xmlChar *)"value", (const xmlChar *)val);
	free(val);

	return 0;
}

static ssize_t write_device_attr(xmlDoc *doc, const char *device_id, const char *attr,
		const char *buf, size_t len, enum iio_attr_type type)
{
	xmlNode *node_attr = getDeviceAttr(doc, device_id, type, attr);
	int ret;

	if (!node_attr)
		return -ENOENT;

	ret = set_attr_value(node_attr, buf, len);
	if (ret)
		return ret;

	return (ssize_t)len;
}

static ssize_t read_channel_attr(xmlDoc *doc, const char *device_id, const char *channel_id,
		bool ch_out, const char *attr, char *buf, size_t len)
{
	char *value;
	xmlNode *node_attr = getChannelAttr(doc, device_id, channel_id, ch_out, attr);
	if (!node_attr)
		return -ENOENT;
	value = (char *)xmlGetProp(node_attr, (const xmlChar *)"value");
	if (!value)
		return -ENOENT;

	iio_strlcpy(buf, value, len);
	xmlFree(value);

	return (ssize_t)strnlen(buf, len) + 1;
}

static ssize_t write_channel_attr(xmlDoc *doc, const char *device_id, const char *channel_id,
		bool ch_out, const char *attr, const char *buf, size_t len)
{
	xmlNode *node_attr = getChannelAttr(doc, device_id, channel_id, ch_out, attr);
	int ret;

	if (!node_attr)
		return -ENOENT;

	ret = set_attr_value(node_attr, buf, len);
	if (ret)
		return ret;

	return (ssize_t)len;
}

static ssize_t read_buffer_attr(xmlDoc *doc, const char *device_id, unsigned int buf_idx,
		const char *attr, char *buf, size_t len)
{
	char *value;
	xmlNode *root, *node_device, *attr_node;

	root = xmlDocGetRootElement(doc);
	node_device = getNode(root, "device", "id", device_id);
	if (!node_device)
		return -ENOENT;

	attr_node = find_buffer_attribute_by_idx(node_device, buf_idx, attr);
	if (!attr_node)
		return -ENOENT;

	value = (char *)xmlGetProp(attr_node, (const xmlChar *)"value");
	if (!value)
		return -ENOENT;

	iio_strlcpy(buf, value, len);
	xmlFree(value);
	return (ssize_t)strnlen(buf, len) + 1;
}

static ssize_t write_buffer_attr(xmlDoc *doc, const char *device_id, unsigned int buf_idx,
		const char *attr, const char *src, size_t len)
{
	xmlNode *root, *node_device, *attr_node;
	int ret;

	root = xmlDocGetRootElement(doc);
	node_device = getNode(root, "device", "id", device_id);
	if (!node_device)
		return -ENOENT;

	attr_node = find_buffer_attribute_by_idx(node_device, buf_idx, attr);
	if (!attr_node)
		return -ENOENT;

	ret = set_attr_value(attr_node, src, len);
	if (ret)
		return ret;

	return (ssize_t)len;
}

static ssize_t read_channel_event_attr(xmlDoc *doc, const char *device_id, const char *channel_id,
		bool ch_out, const char *attr, char *buf, size_t len)
{
	char *value;
	xmlNode *node_attr = getChannelEventAttr(doc, device_id, channel_id, ch_out, attr);
	if (!node_attr)
		return -ENOENT;
	value = (char *)xmlGetProp(node_attr, (const xmlChar *)"value");
	if (!value)
		return -ENOENT;

	iio_strlcpy(buf, value, len);
	xmlFree(value);

	return (ssize_t)strnlen(buf, len) + 1;
}

static ssize_t write_channel_event_attr(xmlDoc *doc, const char *device_id, const char *channel_id,
		bool ch_out, const char *attr, const char *buf, size_t len)
{
	xmlNode *node_attr = getChannelEventAttr(doc, device_id, channel_id, ch_out, attr);
	int ret;

	if (!node_attr)
		return -ENOENT;

	ret = set_attr_value(node_attr, buf, len);
	if (ret)
		return ret;

	return (ssize_t)len;
}

/*
 * Firmware upload instances are described by <firmware-upload id="..." />.
 * The optional "status", "error" and "remaining_size" properties of the node
 * provide the values returned for the corresponding files.
 */
static xmlNode *get_fwu_node(
		xmlDoc *doc, const char *device_id, const char *filename, const char **file)
{
	xmlNode *root, *node_device, *node;
	const char *sep = strrchr(filename, '/');
	char *fwu_id;

	if (!doc || !sep)
		return NULL;

	root = xmlDocGetRootElement(doc);
	if (!root)
		return NULL;

	node_device = getNode(root, "device", "id", device_id);
	if (!node_device)
		return NULL;

	fwu_id = iio_strndup(filename, (size_t)(sep - filename));
	if (!fwu_id)
		return NULL;

	node = getNode(node_device, "firmware-upload", "id", fwu_id);
	free(fwu_id);

	*file = sep + 1;

	return node;
}

static ssize_t read_fwu_attr(
		xmlDoc *doc, const char *device_id, const char *filename, char *buf, size_t len)
{
	const char *file, *def;
	xmlNode *node = get_fwu_node(doc, device_id, filename, &file);
	char *value;

	if (!node)
		return -ENOENT;

	if (!strcmp(file, "status"))
		def = "idle";
	else if (!strcmp(file, "error"))
		def = "";
	else if (!strcmp(file, "remaining_size"))
		def = "0";
	else
		return -EPERM;

	value = (char *)xmlGetProp(node, (const xmlChar *)file);
	iio_strlcpy(buf, value ? value : def, len);
	if (value)
		xmlFree(value);

	return (ssize_t)strnlen(buf, len) + 1;
}

static ssize_t write_fwu_attr(xmlDoc *doc, const char *device_id, const char *filename, size_t len)
{
	const char *file;
	xmlNode *node = get_fwu_node(doc, device_id, filename, &file);

	if (!node)
		return -ENOENT;

	if (strcmp(file, "loading") && strcmp(file, "data") && strcmp(file, "cancel"))
		return -EPERM;

	return (ssize_t)len;
}

static int add_fwu_to_device(struct iio_device *dev, xmlNode *n)
{
	char *id = (char *)xmlGetProp(n, (const xmlChar *)"id");
	int ret;

	if (!id) {
		dev_err(dev, "Incomplete firmware upload instance\n");
		return -EINVAL;
	}

	ret = iio_device_add_fwu(dev, id);
	xmlFree(id);

	return ret;
}

static int add_attr_to_device(struct iio_device *dev, xmlNode *n, enum iio_attr_type type)
{
	xmlAttr *attr;
	char *name = NULL;

	for (attr = n->properties; attr; attr = attr->next) {
		if (!strcmp((char *)attr->name, "name")) {
			name = (char *)attr->children->content;
		} else {
			dev_dbg(dev, "Unknown field \'%s\'\n", attr->name);
		}
	}

	if (!name) {
		dev_err(dev, "Incomplete attribute\n");
		return -EINVAL;
	}

	return iio_device_add_attr(dev, name, type);
}

static int add_attr_to_context(struct iio_context *ctx, xmlNode *n)
{
	xmlAttr *attr;
	char *name = NULL, *value = NULL;

	for (attr = n->properties; attr; attr = attr->next) {
		if (!strcmp((char *)attr->name, "name")) {
			name = (char *)attr->children->content;
		} else if (!strcmp((char *)attr->name, "value")) {
			value = (char *)attr->children->content;
		} else {
			ctx_dbg(ctx, "Unknown field \'%s\'\n", attr->name);
		}
	}

	if (!name || !value) {
		ctx_err(ctx, "Incomplete context attribute\n");
		return -EINVAL;
	}

	return iio_context_add_attr(ctx, name, value);
}

static int add_attr_to_buffer(struct iio_buffer *buf, xmlNode *n)
{
	xmlAttr *attr;
	const char *name = NULL;

	for (attr = n->properties; attr; attr = attr->next) {
		if (!strcmp((char *)attr->name, "name"))
			name = (char *)attr->children->content;
	}

	if (!name)
		return -EINVAL;

	return iio_buffer_add_attr(buf, name);
}

static int add_scan_element_to_buffer(struct iio_device *dev, struct iio_buffer *buf, xmlNode *node)
{
	char *chan_id = NULL, *type = NULL;
	struct iio_channel *chn;
	bool output = false;
	xmlAttr *attr;

	for (attr = node->properties; attr; attr = attr->next) {
		if (!strcmp((const char *)attr->name, "id"))
			chan_id = (char *)attr->children->content;
		else if (!strcmp((const char *)attr->name, "type"))
			type = (char *)attr->children->content;
		else
			dev_dbg(dev, "Unhandled attribute '%s' in buffer <channel>\n", attr->name);
	}

	if (!chan_id || !type) {
		dev_dbg(dev, "Missing id or type in buffer <channel>\n");
		return -ENOENT;
	}

	if (!strcmp(type, "output"))
		output = true;

	chn = iio_device_find_channel(dev, chan_id, output);
	if (!chn)
		return -ENOENT;

	return iio_buffer_add_scan_element(buf, chn, NULL);
}

static int create_buffers(struct iio_device *dev, xmlNode *node)
{
	struct iio_buffer *buf;
	const char *direction = NULL;
	unsigned int idx = 0;
	xmlAttr *attr;
	xmlNode *n;
	int err;

	for (attr = node->properties; attr; attr = attr->next) {
		if (!strcmp((const char *)attr->name, "index"))
			idx = (unsigned int)strtoul(
					(const char *)attr->children->content, NULL, 10);
		else if (!strcmp((const char *)attr->name, "direction"))
			direction = (const char *)attr->children->content;
		else
			dev_dbg(dev, "Unknown attribute \'%s\' in <buffer>\n", attr->name);
	}

	buf = iio_device_add_buffer(dev, idx);
	if (!buf)
		return -ENOMEM;

	if (direction)
		iio_buffer_set_direction(buf, direction);

	for (n = node->children; n; n = n->next) {
		if (!strcmp((const char *)n->name, "attribute")) {
			err = add_attr_to_buffer(buf, n);
			if (err < 0) {
				dev_err(dev, "Failed to add attribute to buffer%u (%d)\n", idx,
						err);
				return err;
			}
		} else if (!strcmp((const char *)n->name, "channel")) {
			err = add_scan_element_to_buffer(dev, buf, n);
			if (err < 0) {
				dev_err(dev, "Failed to add channel to buffer%u (%d)\n", idx, err);
				return err;
			}
		} else {
			dev_dbg(dev, "Unknown children \'%s\' in <buffer>\n", n->name);
		}
	}

	return 0;
}

static int add_attr_to_channel(struct iio_channel *chn, xmlNode *n)
{
	const char *name = NULL, *filename = NULL;
	xmlAttr *attr;

	for (attr = n->properties; attr; attr = attr->next) {
		if (!strcmp((const char *)attr->name, "name")) {
			name = (const char *)attr->children->content;
		} else if (!strcmp((const char *)attr->name, "filename")) {
			filename = (const char *)attr->children->content;
		} else {
			chn_dbg(chn, "Unknown field \'%s\'\n", attr->name);
		}
	}

	if (!name) {
		chn_err(chn, "Incomplete attribute\n");
		return -EINVAL;
	}

	return iio_channel_add_attr(chn, name, IIO_ATTR_TYPE_CHANNEL, filename);
}

static int add_event_attr_to_channel(struct iio_channel *chn, xmlNode *n)
{
	const char *name = NULL, *filename = NULL;
	xmlAttr *attr;

	for (attr = n->properties; attr; attr = attr->next) {
		if (!strcmp((const char *)attr->name, "name")) {
			name = (const char *)attr->children->content;
		} else if (!strcmp((const char *)attr->name, "filename")) {
			filename = (const char *)attr->children->content;
		} else {
			chn_dbg(chn, "Unknown field \'%s\'\n", attr->name);
		}
	}

	if (!name) {
		chn_err(chn, "Incomplete event attribute\n");
		return -EINVAL;
	}

	return iio_channel_add_attr(chn, name, IIO_ATTR_TYPE_CHANNEL_EVENT, filename);
}

static int setup_scan_element(
		const struct iio_device *dev, xmlNode *n, long *index, struct iio_data_format *fmt)
{
	xmlAttr *attr;
	int err;

	for (attr = n->properties; attr; attr = attr->next) {
		const char *name = (const char *)attr->name,
			   *content = (const char *)attr->children->content;
		if (!strcmp(name, "index")) {
			char *end;
			long long value;

			errno = 0;
			value = strtoll(content, &end, 0);
			if (end == content || value < 0 || errno == ERANGE)
				return -EINVAL;
			*index = (long)value;
		} else if (!strcmp(name, "format")) {
			err = iio_parse_format_string(content, fmt);
			if (err)
				return err;
		} else if (!strcmp(name, "scale")) {
			char *end;
			float value;

			errno = 0;
			value = strtof(content, &end);
			if (end == content || errno == ERANGE) {
				fmt->with_scale = false;
				return -EINVAL;
			}

			fmt->with_scale = true;
			fmt->scale = value;
		} else {
			dev_dbg(dev, "Unknown attribute \'%s\' in <scan-element>\n", name);
		}
	}

	return 0;
}

static int create_channel(struct iio_device *dev, xmlNode *node)
{
	xmlAttr *attr;
	struct iio_channel *chn;
	int err = -ENOMEM;
	char *name_ptr = NULL, *label_ptr = NULL, *id_ptr = NULL;
	bool output = false;
	bool scan_element = false;
	long index = -ENOENT;
	struct iio_data_format format = { 0 };
	xmlNode *n;

	for (attr = node->properties; attr; attr = attr->next) {
		const char *name = (const char *)attr->name,
			   *content = (const char *)attr->children->content;
		if (!strcmp(name, "name")) {
			name_ptr = iio_strdup(content);
			if (!name_ptr)
				goto err_free_name_id;
		} else if (!strcmp(name, "label")) {
			label_ptr = iio_strdup(content);
			if (!label_ptr)
				goto err_free_name_id;
		} else if (!strcmp(name, "parent") || !strcmp(name, "parent-type")) {
			/* Handled by set_channel_parents() */
		} else if (!strcmp(name, "id")) {
			id_ptr = iio_strdup(content);
			if (!id_ptr)
				goto err_free_name_id;
		} else if (!strcmp(name, "type")) {
			if (!strcmp(content, "output"))
				output = true;
			else if (strcmp(content, "input"))
				dev_dbg(dev, "Unknown channel type %s\n", content);
		} else {
			dev_dbg(dev, "Unknown attribute \'%s\' in <channel>\n", name);
		}
	}

	if (!id_ptr) {
		dev_err(dev, "Incomplete <channel>\n");
		err = -EINVAL;
		goto err_free_name_id;
	}

	for (n = node->children; n; n = n->next) {
		if (!strcmp((char *)n->name, "scan-element")) {
			scan_element = true;
			err = setup_scan_element(dev, n, &index, &format);
			if (err < 0)
				goto err_free_name_id;
			break;
		}
	}

	chn = iio_device_add_channel(
			dev, index, id_ptr, name_ptr, label_ptr, output, scan_element, &format);
	if (!chn) {
		err = -ENOMEM;
		goto err_free_name_id;
	}

	free(name_ptr);
	free(label_ptr);
	free(id_ptr);

	for (n = node->children; n; n = n->next) {
		if (!strcmp((char *)n->name, "attribute")) {
			err = add_attr_to_channel(chn, n);
			if (err < 0)
				return err;
		} else if (!strcmp((char *)n->name, "event-attribute")) {
			err = add_event_attr_to_channel(chn, n);
			if (err < 0)
				return err;
		} else if (strcmp((char *)n->name, "scan-element") &&
				strcmp((char *)n->name, "text")) {
			chn_dbg(chn, "Unknown children \'%s\' in <channel>\n", n->name);
			continue;
		}
	}

	return 0;

err_free_name_id:
	free(name_ptr);
	free(label_ptr);
	free(id_ptr);
	return err;
}

static struct iio_channel *find_channel_by_id(
		const struct iio_device *dev, const char *id, bool output)
{
	struct iio_channel *chn;
	unsigned int i;

	for (i = 0; i < iio_device_get_channels_count(dev); i++) {
		chn = iio_device_get_channel(dev, i);
		if (iio_channel_is_output(chn) == output && !strcmp(iio_channel_get_id(chn), id))
			return chn;
	}

	return NULL;
}

/* Parents can be described after their subchannels: set them once all the
 * channels of the device have been created. */
static void set_channel_parents(struct iio_device *dev, xmlNode *node)
{
	const char *id, *type, *parent_id, *parent_type;
	struct iio_channel *chn, *parent;
	bool output, parent_output;
	xmlAttr *attr;
	xmlNode *n;

	for (n = node->children; n; n = n->next) {
		if (strcmp((char *)n->name, "channel"))
			continue;

		id = type = parent_id = parent_type = NULL;

		for (attr = n->properties; attr; attr = attr->next) {
			const char *name = (const char *)attr->name,
				   *content = (const char *)attr->children->content;

			if (!strcmp(name, "id"))
				id = content;
			else if (!strcmp(name, "type"))
				type = content;
			else if (!strcmp(name, "parent"))
				parent_id = content;
			else if (!strcmp(name, "parent-type"))
				parent_type = content;
		}

		if (!id || !parent_id)
			continue;

		output = type && !strcmp(type, "output");
		chn = find_channel_by_id(dev, id, output);
		if (!chn)
			continue;

		/* The parent has the same direction, unless specified */
		parent_output = parent_type ? !strcmp(parent_type, "output") : output;
		parent = find_channel_by_id(dev, parent_id, parent_output);

		if (!parent || iio_channel_set_parent(chn, parent))
			chn_warn(chn, "Invalid parent channel \'%s\' (%s)\n", parent_id,
					parent_output ? "output" : "input");
	}
}

static int create_device(struct iio_context *ctx, xmlNode *n)
{
	xmlNode *dev_node = n;
	xmlAttr *attr;
	struct iio_device *dev;
	int err = -ENOMEM;
	char *name = NULL, *label = NULL, *id = NULL;
	bool buf_legacy = true;

	for (attr = n->properties; attr; attr = attr->next) {
		if (!strcmp((char *)attr->name, "name")) {
			name = iio_strdup((char *)attr->children->content);
			if (!name)
				goto err_free_name_label_id;
		} else if (!strcmp((char *)attr->name, "label")) {
			label = iio_strdup((char *)attr->children->content);
			if (!label)
				goto err_free_name_label_id;
		} else if (!strcmp((char *)attr->name, "id")) {
			id = iio_strdup((char *)attr->children->content);
			if (!id)
				goto err_free_name_label_id;
		} else {
			ctx_dbg(ctx, "Unknown attribute \'%s\' in <device>\n", attr->name);
		}
	}

	if (!id) {
		ctx_err(ctx, "Unable to read device ID\n");
		err = -EINVAL;
		goto err_free_name_label_id;
	}

	dev = iio_context_add_device(ctx, id, name, label);
	if (!dev)
		goto err_free_name_label_id;

	struct iio_device_pdata *pdata = zalloc(sizeof(*pdata));
	if (!pdata) {
		err = -ENOMEM;
		goto err_free_name_label_id;
	}
	iio_device_set_pdata(dev, pdata);

	free(name);
	free(label);
	free(id);

	for (n = n->children; n; n = n->next) {
		if (!strcmp((char *)n->name, "channel")) {
			err = create_channel(dev, n);
			if (err) {
				dev_perror(dev, err, "Unable to create channel");
				return err;
			}
		} else if (!strcmp((char *)n->name, "buffer")) {
			buf_legacy = false;
			err = create_buffers(dev, n);
			if (err < 0)
				return err;
		} else if (!strcmp((char *)n->name, "attribute")) {
			err = add_attr_to_device(dev, n, IIO_ATTR_TYPE_DEVICE);
			if (err < 0)
				return err;
		} else if (!strcmp((char *)n->name, "debug-attribute")) {
			err = add_attr_to_device(dev, n, IIO_ATTR_TYPE_DEBUG);
			if (err < 0)
				return err;
		} else if (!strcmp((char *)n->name, "event-attribute")) {
			err = add_attr_to_device(dev, n, IIO_ATTR_TYPE_DEVICE_EVENT);
			if (err < 0)
				return err;
		} else if (!strcmp((char *)n->name, "firmware-upload")) {
			err = add_fwu_to_device(dev, n);
			if (err < 0)
				return err;
		} else if (!strcmp((char *)n->name, "buffer-attribute") && buf_legacy) {
			struct iio_buffer *buf = iio_device_get_buffer(dev, 0);

			if (!buf) {
				buf = iio_device_add_buffer(dev, 0);
				if (!buf)
					return -ENOMEM;
			}

			err = add_attr_to_buffer(buf, n);
			if (err < 0)
				return err;
		} else if (strcmp((char *)n->name, "text") &&
				strcmp((char *)n->name, "buffer-attribute")) {
			dev_dbg(dev, "Unknown children \'%s\' in <device>\n", n->name);
			continue;
		}
	}

	set_channel_parents(dev, dev_node);

	/* Handle legacy XML formats that have scan-elements but no explicit
	 * <buffer> tags. Check if any channels have scan-elements and create
	 * a buffer if needed.
	 */
	if (buf_legacy) {
		struct iio_buffer *buf = iio_device_get_buffer(dev, 0);
		unsigned int c;
		bool has_scan_elements = false;

		/* Check if any channels have scan-elements */
		for (c = 0; c < iio_device_get_channels_count(dev); c++) {
			struct iio_channel *chn = iio_device_get_channel(dev, c);

			if (iio_channel_is_scan_element(chn)) {
				has_scan_elements = true;
				break;
			}
		}

		/* Create buffer if we have scan-elements but no explicit buffer */
		if (has_scan_elements && !buf) {
			buf = iio_device_add_buffer(dev, 0);
			if (!buf)
				return -ENOMEM;
		}

		/* Add all scan-elements to the buffer */
		if (buf) {
			for (c = 0; c < iio_device_get_channels_count(dev); c++) {
				struct iio_channel *chn = iio_device_get_channel(dev, c);

				if (!iio_channel_is_scan_element(chn))
					continue;

				err = iio_buffer_add_scan_element(buf, chn, NULL);
				if (err < 0) {
					dev_perror(dev, err,
							"Unable to add scan element to legacy buffer");
					return err;
				}
			}
		}
	}

	return 0;

err_free_name_label_id:
	free(name);
	free(label);
	free(id);
	return err;
}

static struct iio_context *emu_create_context(
		const struct iio_context_params *params, const char *args)
{
	struct iio_context *ctx;
	struct iio_context_pdata *pdata;
	xmlDoc *doc;
	xmlNode *root, *node;
	xmlAttr *attr;
	const char *description = NULL, *git_tag = NULL, *content;
	char *end;
	long major = 0, minor = 0, patch = 0;
	int ret;

	if (!args || !*args) {
		prm_err(params, "EMU backend requires XML file path\n");
		prm_err(params, "Usage: emu:/path/to/device.xml\n");
		return iio_ptr(-EINVAL);
	}

	LIBXML_TEST_VERSION;
	doc = xmlReadFile(args, NULL, XML_PARSE_DTDVALID);
	if (!doc) {
		prm_err(params, "Unable to parse XML file: %s\n", args);
		return iio_ptr(-EINVAL);
	}

	root = xmlDocGetRootElement(doc);
	if (!root || strcmp((char *)root->name, "context")) {
		prm_err(params, "Invalid XML: root must be context\n");
		xmlFreeDoc(doc);
		return iio_ptr(-EINVAL);
	}

	for (attr = root->properties; attr; attr = attr->next) {
		content = (const char *)attr->children->content;

		if (!strcmp((char *)attr->name, "description")) {
			description = content;
		} else if (!strcmp((char *)attr->name, "version-major")) {
			errno = 0;
			major = strtol(content, &end, 10);
			if (*end != '\0' || errno == ERANGE)
				prm_warn(params, "invalid format for major version\n");
		} else if (!strcmp((char *)attr->name, "version-minor")) {
			errno = 0;
			minor = strtol(content, &end, 10);
			if (*end != '\0' || errno == ERANGE)
				prm_warn(params, "invalid format for minor version\n");
		} else if (!strcmp((char *)attr->name, "version-patch")) {
			errno = 0;
			patch = strtol(content, &end, 10);
			if (*end != '\0' || errno == ERANGE)
				prm_warn(params, "invalid format for patch version\n");
		} else if (!strcmp((char *)attr->name, "version-git")) {
			git_tag = content;
		} else if (strcmp((char *)attr->name, "name")) {
			prm_dbg(params, "Unknown parameter \'%s\' in <context>\n", content);
		}
	}

	if (!description)
		description = "Emulated IIO Context";
	if (!git_tag)
		git_tag = "emu-v1";

	ctx = iio_context_create_from_backend(
			params, &iio_emu_backend, description, major, minor, patch, git_tag);

	ret = iio_err(ctx);
	if (ret) {
		prm_err(params, "Failed to create context\n");
		xmlFreeDoc(doc);
		return iio_ptr(ret);
	}

	for (node = root->children; node; node = node->next) {
		if (!strcmp((char *)node->name, "device")) {
			ret = create_device(ctx, node);
			if (ret) {
				ctx_perror(ctx, ret, "Unable to create device");
				iio_context_destroy(ctx);
				xmlFreeDoc(doc);
				return iio_ptr(ret);
			}
		} else if (!strcmp((char *)node->name, "context-attribute")) {
			ret = add_attr_to_context(ctx, node);
			if (ret) {
				ctx_perror(ctx, ret, "Unable to create context attribute");
				iio_context_destroy(ctx);
				xmlFreeDoc(doc);
				return iio_ptr(ret);
			}
		} else if (strcmp((char *)node->name, "text")) {
			ctx_dbg(ctx, "Unknown children \'%s\' in <context>\n", node->name);
			continue;
		}
	}
	pdata = zalloc(sizeof(*pdata));
	if (!pdata) {
		iio_context_destroy(ctx);
		xmlFreeDoc(doc);
		return iio_ptr(-ENOMEM);
	}

	pdata->lock = iio_mutex_create();
	ret = iio_err(pdata->lock);
	if (ret) {
		free(pdata);
		iio_context_destroy(ctx);
		xmlFreeDoc(doc);
		return iio_ptr(ret);
	}

	pdata->doc = doc;
	pdata->xml_path = iio_strdup(args);

	iio_context_set_pdata(ctx, pdata);

	ctx_dbg(ctx, "Emulated context created from %s\n", args);

	return ctx;
}

/* Caller must hold pdata->lock. */
static ssize_t emu_read_attr_locked(struct iio_context_pdata *pdata, const struct iio_attr *attr,
		const char *device_id, const char *attr_name, char *dst, size_t len)
{
	if (attr->type == IIO_ATTR_TYPE_BUFFER) {
		return read_buffer_attr(
				pdata->doc, device_id, attr->iio.buf->idx, attr_name, dst, len);
	}

	if (attr->type == IIO_ATTR_TYPE_CHANNEL) {
		const struct iio_channel *chn = attr->iio.chn;
		if (!chn)
			return -EINVAL;
		return read_channel_attr(pdata->doc, device_id, iio_channel_get_id(chn),
				iio_channel_is_output(chn), attr_name, dst, len);
	}

	if (attr->type == IIO_ATTR_TYPE_CHANNEL_EVENT) {
		const struct iio_channel *chn = attr->iio.chn;
		if (!chn)
			return -EINVAL;

		return read_channel_event_attr(pdata->doc, device_id, iio_channel_get_id(chn),
				iio_channel_is_output(chn), attr_name, dst, len);
	}

	if (attr->type == IIO_ATTR_TYPE_DEVICE_FWU)
		return read_fwu_attr(pdata->doc, device_id, iio_attr_get_filename(attr), dst, len);

	return read_device_attr(pdata->doc, device_id, attr->type, attr_name, dst, len);
}

static ssize_t emu_read_attr(const struct iio_attr *attr, char *dst, size_t len)
{
	const struct iio_device *dev;
	const struct iio_context *ctx;
	struct iio_context_pdata *pdata;
	const char *device_id, *attr_name;
	ssize_t ret;

	dev = iio_attr_get_device(attr);
	if (!dev)
		return -EINVAL;
	ctx = dev->ctx;
	pdata = iio_context_get_pdata(ctx);
	if (!pdata)
		return -EINVAL;
	device_id = iio_device_get_id(dev);
	attr_name = iio_attr_get_name(attr);

	iio_mutex_lock(pdata->lock);
	ret = emu_read_attr_locked(pdata, attr, device_id, attr_name, dst, len);
	iio_mutex_unlock(pdata->lock);

	return ret;
}

/*
 * Parse the "[min step max]" form of an *_available attribute. <min>, <step>
 * and <max> are only meaningful when this returns true.
 */
static bool parse_range(const char *buf, double *min, double *step, double *max)
{
	char extra;
	int n;

#if defined(_MSC_VER)
	n = iio_sscanf(buf, " [ %lf %lf %lf %c", min, step, max, &extra,
			(unsigned int)sizeof(extra));
#else
	n = iio_sscanf(buf, " [ %lf %lf %lf %c", min, step, max, &extra);
#endif

	return n == 4 && extra == ']';
}

/* Is <value> one of the space- or newline-separated tokens of <list>? */
static bool value_in_list(const char *list, const char *value)
{
	size_t vlen = strlen(value), n;
	const char *p = list;

	for (;;) {
		p += strspn(p, " \n");
		if (!*p)
			return false;

		n = strcspn(p, " \n");
		if (n == vlen && !memcmp(p, value, n))
			return true;

		p += n;
	}
}

/*
 * Reject <src> if the attribute has a sibling *_available attribute that does
 * not allow it. The list is read straight from the document, so that a write
 * and its validation happen inside one critical section.
 *
 * Caller must hold pdata->lock.
 */
static int check_available_locked(struct iio_context_pdata *pdata, const struct iio_attr *attr,
		const char *device_id, const char *src)
{
	char avail_name[MAX_ATTR_NAME + sizeof("_available")];
	double min, step, max, value, steps_from_min;
	const struct iio_attr *avail_attr;
	char *buf;
	int err = 0;

	snprintf(avail_name, sizeof(avail_name), "%s_available", iio_attr_get_name(attr));

	switch (attr->type) {
	case IIO_ATTR_TYPE_CHANNEL:
		avail_attr = iio_channel_find_attr(attr->iio.chn, avail_name);
		break;
	case IIO_ATTR_TYPE_CHANNEL_EVENT:
		avail_attr = iio_channel_find_event_attr(attr->iio.chn, avail_name);
		break;
	case IIO_ATTR_TYPE_DEVICE:
		avail_attr = iio_device_find_attr(attr->iio.dev, avail_name);
		break;
	case IIO_ATTR_TYPE_DEBUG:
		avail_attr = iio_device_find_debug_attr(attr->iio.dev, avail_name);
		break;
	case IIO_ATTR_TYPE_DEVICE_EVENT:
		avail_attr = iio_device_find_event_attr(attr->iio.dev, avail_name);
		break;
	default:
		return 0;
	}

	if (!avail_attr)
		return 0;

	buf = malloc(MAX_ATTR_VALUE);
	if (!buf)
		return -ENOMEM;

	/* An unreadable list is as good as no list: there is nothing to check against. */
	if (emu_read_attr_locked(pdata, avail_attr, device_id, avail_name, buf, MAX_ATTR_VALUE) <
			0) {
		free(buf);
		return 0;
	}

	if (parse_range(buf, &min, &step, &max)) {
		if (step == 0 || iio_sscanf(src, "%lf", &value) != 1 || value < min ||
				value > max) {
			err = -EINVAL;
		} else {
			steps_from_min = (value - min) / step;
			if (fabs(steps_from_min - round(steps_from_min)) > 1e-9)
				err = -EINVAL;
		}
	} else if (!value_in_list(buf, src)) {
		err = -EINVAL;
	}

	free(buf);

	return err;
}

/* Caller must hold pdata->lock. */
static ssize_t emu_write_attr_locked(struct iio_context_pdata *pdata, const struct iio_attr *attr,
		const char *device_id, const char *attr_name, const char *src, size_t len)
{
	if (attr->type == IIO_ATTR_TYPE_BUFFER) {
		return write_buffer_attr(
				pdata->doc, device_id, attr->iio.buf->idx, attr_name, src, len);
	}

	if (attr->type == IIO_ATTR_TYPE_CHANNEL) {
		const struct iio_channel *chn = attr->iio.chn;
		if (!chn)
			return -EINVAL;
		return write_channel_attr(pdata->doc, device_id, iio_channel_get_id(chn),
				iio_channel_is_output(chn), attr_name, src, len);
	}

	if (attr->type == IIO_ATTR_TYPE_CHANNEL_EVENT) {
		const struct iio_channel *chn = attr->iio.chn;
		if (!chn)
			return -EINVAL;

		return write_channel_event_attr(pdata->doc, device_id, iio_channel_get_id(chn),
				iio_channel_is_output(chn), attr_name, src, len);
	}

	if (attr->type == IIO_ATTR_TYPE_DEVICE_FWU)
		return write_fwu_attr(pdata->doc, device_id, iio_attr_get_filename(attr), len);

	return write_device_attr(pdata->doc, device_id, attr_name, src, len, attr->type);
}

/*
 * Same as string_ends_with(), which this cannot call: the emulation backend
 * may be built as a module, and that symbol is private to the library.
 */
static bool emu_attr_is_available(const char *name)
{
	size_t len = strlen(name);

	return len >= 10 && !strcmp(name + len - 10, "_available");
}

static ssize_t emu_write_attr(const struct iio_attr *attr, const char *src, size_t len)
{
	const struct iio_device *dev;
	const struct iio_context *ctx;
	struct iio_context_pdata *pdata;
	const char *device_id, *attr_name;
	char *val;
	ssize_t ret;

	dev = iio_attr_get_device(attr);
	if (!dev)
		return -EINVAL;
	ctx = dev->ctx;
	pdata = iio_context_get_pdata(ctx);
	if (!pdata)
		return -EINVAL;
	device_id = iio_device_get_id(dev);
	attr_name = iio_attr_get_name(attr);

	if (emu_attr_is_available(attr_name))
		return -EACCES;

	val = iio_strndup(src, len);
	if (!val)
		return -ENOMEM;

	iio_mutex_lock(pdata->lock);
	ret = check_available_locked(pdata, attr, device_id, val);
	if (!ret)
		ret = emu_write_attr_locked(pdata, attr, device_id, attr_name, val, len);
	iio_mutex_unlock(pdata->lock);

	free(val);
	return ret;
}

static struct iio_register_entry *emu_find_registers(
		const struct iio_device_pdata *pdata, uint32_t addr)
{
	ssize_t i;
	for (i = 0; i < (ssize_t)pdata->nb_registers; i++) {
		if (pdata->registers[i].addr == addr)
			return &pdata->registers[i];
	}
	return NULL;
}

static int emu_reg_read(const struct iio_device *dev, uint32_t addr, uint32_t *val)
{
	const struct iio_device_pdata *pdata = iio_device_get_pdata(dev);
	struct iio_context_pdata *ctx_pdata = iio_context_get_pdata(dev->ctx);
	struct iio_register_entry *regs;
	int ret = 0;

	if (!pdata || !ctx_pdata)
		return -ENOENT;

	iio_mutex_lock(ctx_pdata->lock);

	regs = emu_find_registers(pdata, addr);
	if (!regs)
		ret = -ENOENT;
	else
		*val = regs->val;

	iio_mutex_unlock(ctx_pdata->lock);

	return ret;
}

static int emu_reg_write(const struct iio_device *dev, uint32_t addr, uint32_t val)
{
	struct iio_device_pdata *pdata = iio_device_get_pdata(dev);
	struct iio_context_pdata *ctx_pdata = iio_context_get_pdata(dev->ctx);
	struct iio_register_entry *regs, *new_regs;
	int ret = 0;

	if (!pdata || !ctx_pdata)
		return -ENOENT;

	iio_mutex_lock(ctx_pdata->lock);

	regs = emu_find_registers(pdata, addr);
	if (regs) {
		regs->val = val;
	} else {
		new_regs = realloc(pdata->registers,
				(pdata->nb_registers + 1) * sizeof(struct iio_register_entry));
		if (!new_regs) {
			ret = -ENOMEM;
		} else {
			pdata->registers = new_regs;
			pdata->registers[pdata->nb_registers].addr = addr;
			pdata->registers[pdata->nb_registers].val = val;
			pdata->nb_registers++;
		}
	}

	iio_mutex_unlock(ctx_pdata->lock);

	return ret;
}

static void emu_shutdown(struct iio_context *ctx)
{
	unsigned int i, nb_devs;
	struct iio_context_pdata *pdata = iio_context_get_pdata(ctx);

	nb_devs = iio_context_get_devices_count(ctx);
	for (i = 0; i < nb_devs; i++) {
		const struct iio_device *dev = iio_context_get_device(ctx, i);
		struct iio_device_pdata *dev_pdata = iio_device_get_pdata(dev);
		if (dev_pdata) {
			free(dev_pdata->registers);
			free(dev_pdata);
		}
	}

	if (!pdata)
		return;

	if (pdata->doc) {
		xmlFreeDoc(pdata->doc);
		pdata->doc = NULL;
	}

	if (pdata->xml_path) {
		free(pdata->xml_path);
		pdata->xml_path = NULL;
	}

	iio_mutex_destroy(pdata->lock);
	pdata->lock = NULL;
}

/* Returns a heap-allocated path string; caller must free().
 * Returns NULL on allocation failure.
 * Cross-platform: handles both '/' and '\\' directory separators. */
static char *emu_make_data_path(
		const char *xml_path, const struct iio_device *dev, unsigned int idx)
{
	const char *sep = strrchr(xml_path, '/');
#ifdef _WIN32
	const char *sep_win = strrchr(xml_path, '\\');
	if (sep_win && (!sep || sep_win > sep))
		sep = sep_win;
#endif
	size_t dir_len = sep ? (size_t)(sep - xml_path + 1) : 0;

	/* Use device name if available, fallback to device ID */
	const char *name = iio_device_get_name(dev);
	const char *identifier = name ? name : iio_device_get_id(dev);

	size_t identifier_len = strnlen(identifier, MAX_DEV_ID);
	size_t path_len = dir_len + identifier_len + 32; /* _buf{idx}.bin + margin */
	char *path = malloc(path_len);

	if (!path)
		return NULL;

	if (dir_len)
		iio_snprintf(path, path_len, "%.*s%s_buf%u.bin", (int)dir_len, xml_path, identifier,
				idx);
	else
		iio_snprintf(path, path_len, "%s_buf%u.bin", identifier, idx);

	/* Colons are invalid in filenames on Windows */
	for (char *p = path + dir_len; *p; p++) {
		if (*p == ':')
			*p = '_';
	}

	return path;
}

static struct iio_buffer_pdata *emu_open_buffer(
		const struct iio_device *dev, unsigned int idx, struct iio_channels_mask *mask)
{
	struct iio_buffer_pdata *pdata = zalloc(sizeof(*pdata));

	if (!pdata)
		return iio_ptr(-ENOMEM);

	pdata->dev = dev;
	pdata->idx = idx;
	pdata->file = NULL;
	pdata->file_is_ready = false;

	pdata->file_lock = iio_mutex_create();
	if (iio_err(pdata->file_lock)) {
		free(pdata);
		return iio_ptr(-ENOMEM);
	}

	pdata->file_ready = iio_cond_create();
	if (iio_err(pdata->file_ready)) {
		iio_mutex_destroy(pdata->file_lock);
		free(pdata);
		return iio_ptr(-ENOMEM);
	}

	return pdata;
}

static void emu_close_buffer(struct iio_buffer_pdata *pdata)
{
	if (pdata->file)
		fclose(pdata->file);

	if (pdata->file_ready)
		iio_cond_destroy(pdata->file_ready);
	if (pdata->file_lock)
		iio_mutex_destroy(pdata->file_lock);

	free(pdata);
}

static int emu_enable_buffer(
		struct iio_buffer_pdata *pdata, size_t nb_samples, bool enable, bool cyclic)
{
	struct iio_context_pdata *ctx_pdata;
	const struct iio_buffer *buf;
	char *path;
	bool is_output;

	iio_mutex_lock(pdata->file_lock);

	if (pdata->file) {
		fclose(pdata->file);
		pdata->file = NULL;
		pdata->file_is_ready = false;
	}

	if (!enable) {
		iio_mutex_unlock(pdata->file_lock);
		return 0;
	}

	buf = iio_device_get_buffer(pdata->dev, pdata->idx);
	is_output = iio_buffer_is_output(buf);

	ctx_pdata = iio_context_get_pdata(pdata->dev->ctx);
	path = emu_make_data_path(ctx_pdata->xml_path, pdata->dev, pdata->idx);
	if (!path) {
		iio_mutex_unlock(pdata->file_lock);
		return -ENOMEM;
	}

	pdata->file = iio_fopen(path, is_output ? "wb" : "rb");
	if (!pdata->file) {
		if (!is_output)
			dev_err(pdata->dev, "Rx data file not found, expected at %s\n", path);
		free(path);
		iio_mutex_unlock(pdata->file_lock);
		return is_output ? -EBADF : -ENOENT;
	}
	free(path);

	pdata->file_is_ready = true;
	iio_cond_signal(pdata->file_ready);
	iio_mutex_unlock(pdata->file_lock);

	return 0;
}

static void emu_cancel_buffer(struct iio_buffer_pdata *pdata)
{
}

static struct iio_block_pdata *emu_create_block(
		struct iio_buffer_pdata *pdata, size_t size, void **data)
{
	struct iio_block_pdata *block = zalloc(sizeof(*block));

	if (!block)
		return iio_ptr(-ENOMEM);

	block->data = malloc(size);
	if (!block->data) {
		free(block);
		return iio_ptr(-ENOMEM);
	}

	block->buf = pdata;
	block->size = size;
	*data = block->data;
	return block;
}

static void emu_free_block(struct iio_block_pdata *pdata)
{
	free(pdata->data);
	free(pdata);
}

static int emu_enqueue_block(struct iio_block_pdata *pdata, size_t bytes_used, bool cyclic)
{
	if (pdata->queued)
		return -EBUSY;

	pdata->queued = true;
	pdata->bytes_to_process = bytes_used;
	return 0;
}

static int emu_dequeue_block(struct iio_block_pdata *pdata, bool nonblock)
{
	FILE *file;
	const struct iio_buffer *buf;
	bool is_output;
	size_t n, n2;
	size_t bytes_used;

	if (!pdata->queued)
		return -EINVAL;

	iio_mutex_lock(pdata->buf->file_lock);
	while (!pdata->buf->file_is_ready) {
		int ret = iio_cond_wait(pdata->buf->file_ready, pdata->buf->file_lock, 5000);
		if (ret) {
			iio_mutex_unlock(pdata->buf->file_lock);
			return -EBADF;
		}
	}
	file = pdata->buf->file;
	iio_mutex_unlock(pdata->buf->file_lock);

	bytes_used = pdata->bytes_to_process ? pdata->bytes_to_process : pdata->size;

	buf = iio_device_get_buffer(pdata->buf->dev, pdata->buf->idx);
	is_output = iio_buffer_is_output(buf);

	if (is_output) {
		/* TX: always overwrite from the start */
		fseek(file, 0, SEEK_SET);
		n = fwrite(pdata->data, 1, bytes_used, file);
		fflush(file);
		if (n < bytes_used)
			return -EIO;

			/* Truncate to remove any stale bytes from a previous larger write */
#ifdef _WIN32
		if (_chsize(_fileno(file), (long)ftell(file)) != 0)
			return -EIO;
#else
		if (ftruncate(fileno(file), ftell(file)) != 0)
			return -EIO;
#endif
	} else {
		/* RX: read from current file position, naturally advances */
		n = fread(pdata->data, 1, bytes_used, file);

		if (n < bytes_used) {
			fseek(file, 0, SEEK_SET);
			n2 = fread((char *)pdata->data + n, 1, bytes_used - n, file);
			if (n2 == 0)
				return -EIO;
		}
	}

	pdata->queued = false;
	return 0;
}

static int emu_ping(struct iio_context *ctx)
{
	return 0;
}

static const struct iio_backend_ops emu_ops = {
	.create = emu_create_context,
	.read_attr = emu_read_attr,
	.write_attr = emu_write_attr,
	.shutdown = emu_shutdown,

	.open_buffer = emu_open_buffer,
	.close_buffer = emu_close_buffer,
	.enable_buffer = emu_enable_buffer,
	.cancel_buffer = emu_cancel_buffer,

	.create_block = emu_create_block,
	.free_block = emu_free_block,
	.enqueue_block = emu_enqueue_block,
	.dequeue_block = emu_dequeue_block,

	.reg_read = emu_reg_read,
	.reg_write = emu_reg_write,
	.ping = emu_ping,
};

__api_export_if(WITH_EMU_BACKEND_DYNAMIC) const struct iio_backend iio_emu_backend = {
	.api_version = IIO_BACKEND_API_V1,
	.name = "emu",
	.uri_prefix = "emu:",
	.ops = &emu_ops,
	.default_timeout_ms = 1000,
};

void libiio_cleanup_emu_backend(void)
{
	/*
	 * This function is called only when the libiio library is
	 * unloaded (e.g. when the program exits).
	 *
	 * Cleanup libxml2 so that memory analyzer tools like Valgrind won't
	 * detect a memory leak.
	 */
	xmlCleanupParser();
#if LIBXML_VERSION < 21200 /* Version 2.12.0 */
	xmlMemoryDump();
#endif
}
