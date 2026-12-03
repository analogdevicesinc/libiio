// SPDX-License-Identifier: MIT
/*
 * libiio - Library for interfacing industrial I/O (IIO) devices
 *
 * Copyright (C) 2014-2026 Analog Devices, Inc.
 * Author: Paul Cercueil <paul.cercueil@analog.com>
 */

#include <errno.h>
#include <iio/iio-backend.h>
#include <iio/iio-debug.h>
#include <iio/iio.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <string.h>

#include "attr.h"
#include "iio-private.h"

#define XML_HEADER "<?xml version=\"1.0\""

static struct iio_context *xml_create_context(
		const struct iio_context_params *params, const char *xml_file);

static int add_attr_to_channel(struct iio_channel *chn, xmlNode *n, enum iio_attr_type type)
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

	return iio_channel_add_attr(chn, name, type, filename);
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

static int add_fwu_to_device(struct iio_device *dev, xmlNode *n)
{
	xmlAttr *attr;
	char *id = NULL;

	for (attr = n->properties; attr; attr = attr->next) {
		if (!strcmp((char *)attr->name, "id")) {
			id = (char *)attr->children->content;
		} else {
			dev_dbg(dev, "Unknown field \'%s\'\n", attr->name);
		}
	}

	if (!id) {
		dev_err(dev, "Incomplete firmware upload instance\n");
		return -EINVAL;
	}

	return iio_device_add_fwu(dev, id);
}

static int add_attr_to_buffer(struct iio_buffer *buf, xmlNode *n)
{
	xmlAttr *attr;
	char *name = NULL;

	for (attr = n->properties; attr; attr = attr->next) {
		if (!strcmp((char *)attr->name, "name")) {
			name = (char *)attr->children->content;
		}
	}

	if (!name)
		return -EINVAL;

	return iio_buffer_add_attr(buf, name);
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
		dev_err(dev, "Incomplete <attribute>\n");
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
			err = add_attr_to_channel(chn, n, IIO_ATTR_TYPE_CHANNEL);
			if (err < 0)
				return err;
		} else if (!strcmp((char *)n->name, "event-attribute")) {
			err = add_attr_to_channel(chn, n, IIO_ATTR_TYPE_CHANNEL_EVENT);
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
			dev_dbg(dev, "Unhandled attribute \'%s\' in <channel>\n", attr->name);
	}

	if (!chan_id || !type) {
		dev_dbg(dev, "Missing name or type property in <channel>\n");
		return -ENOENT;
	}

	if (!strcmp(type, "output"))
		output = true;

	chn = iio_device_find_channel(dev, chan_id, output);
	if (!chn)
		return -ENOENT;

	/* The en_path only matters for the local context */
	return iio_buffer_add_scan_element(buf, chn, NULL);
}

static int create_buffers(struct iio_device *dev, xmlNode *node)
{
	const char *direction = NULL;
	struct iio_buffer *buf;
	unsigned int idx = 0;
	xmlAttr *attr;
	xmlNode *n;
	int err;

	/* Parse buffer attributes */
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
	struct iio_buffer *buf = NULL;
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

	/* Those have been duplicated into the iio_device. */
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
			/* We need to account for two possibilities:
			 *
			 * 1) IIOD already uses the new <buffer> tag in which
			 *    case this needs to be ignored. Note that IIOD will
			 *    still send both tags to make sure older clients
			 *    continue to work.
			 *
			 * 2) IIOD uses the old <buffer-attribute> tag in which
			 *    case the buffer needs to be created and attributes
			 *    added to it.
			 */
			if (!buf) {
				buf = iio_device_add_buffer(dev, 0);
				if (!buf)
					return -ENOMEM;
			}

			err = add_attr_to_buffer(buf, n);
			if (err < 0)
				return err;
		} else if (strcmp((char *)n->name, "text")) {
			dev_dbg(dev, "Unknown children \'%s\' in <device>\n", n->name);
			continue;
		}
	}

	set_channel_parents(dev, dev_node);

	/* Handle IIOD versions that only send <buffer-attribute> or have
	 * scan-elements but no explicit <buffer> tags. At this point,
	 * we need to go all over the channels and add the ones that are scan elements
	 * to the buffer.
	 */
	if (buf_legacy) {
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
							"Unable to add scan element to legacy buffer\n");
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

static const struct iio_backend_ops xml_ops = {
	.create = xml_create_context,
};

const struct iio_backend iio_xml_backend = {
	.api_version = IIO_BACKEND_API_V1,
	.name = "xml",
	.uri_prefix = "xml:",
	.ops = &xml_ops,
};

static int parse_context_attr(struct iio_context *ctx, xmlNode *n)
{
	xmlAttr *attr;
	const char *name = NULL, *value = NULL;

	for (attr = n->properties; attr; attr = attr->next) {
		if (!strcmp((const char *)attr->name, "name")) {
			name = (const char *)attr->children->content;
		} else if (!strcmp((const char *)attr->name, "value")) {
			value = (const char *)attr->children->content;
		}
	}

	if (!name || !value)
		return -EINVAL;
	else
		return iio_context_add_attr(ctx, name, value);
}

static int iio_populate_xml_context_helper(struct iio_context *ctx, xmlNode *root)
{
	xmlNode *n;
	int err;

	for (n = root->children; n; n = n->next) {
		if (!strcmp((char *)n->name, "context-attribute")) {
			err = parse_context_attr(ctx, n);
			if (err)
				return err;

			continue;
		} else if (strcmp((char *)n->name, "device")) {
			if (strcmp((char *)n->name, "text"))
				ctx_dbg(ctx,
						"Unknown children \'%s\' in "
						"<context>\n",
						n->name);
			continue;
		}

		err = create_device(ctx, n);
		if (err) {
			ctx_perror(ctx, err, "Unable to create device");
			return err;
		}
	}

	return 0;
}

static struct iio_context *iio_create_xml_context_helper(
		const struct iio_context_params *params, xmlDoc *doc)
{
	const char *description = NULL, *git_tag = NULL, *content;
	struct iio_context *ctx;
	long major = 0, minor = 0, patch = 0;
	xmlNode *root;
	xmlAttr *attr;
	char *end;
	int err;

	root = xmlDocGetRootElement(doc);
	if (strcmp((char *)root->name, "context")) {
		prm_err(params, "Unrecognized XML file\n");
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

	ctx = iio_context_create_from_backend(
			params, &iio_xml_backend, description, major, minor, patch, git_tag);
	err = iio_err(ctx);
	if (err) {
		prm_err(params, "Unable to allocate memory for context\n");
		return iio_ptr(err);
	}

	err = iio_populate_xml_context_helper(ctx, root);
	if (err) {
		iio_context_destroy(ctx);
		return iio_ptr(err);
	}

	return ctx;
}

static struct iio_context *xml_create_context(
		const struct iio_context_params *params, const char *arg)
{
	struct iio_context *ctx;
	xmlDoc *doc;

	LIBXML_TEST_VERSION;

	if (!strncmp(arg, XML_HEADER, sizeof(XML_HEADER) - 1)) {
		doc = xmlReadMemory(arg, (int)strlen(arg), NULL, NULL, XML_PARSE_DTDVALID);
	} else {
		doc = xmlReadFile(arg, NULL, XML_PARSE_DTDVALID);
	}

	if (!doc) {
		prm_err(params, "Unable to parse XML file\n");
		return iio_ptr(-EINVAL);
	}

	ctx = iio_create_xml_context_helper(params, doc);
	xmlFreeDoc(doc);
	return ctx;
}

void libiio_cleanup_xml_backend(void)
{
	/*
	 * This function will be called only when the libiio library is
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
