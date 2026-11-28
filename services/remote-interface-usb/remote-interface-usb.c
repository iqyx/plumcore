/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * USB transport for RemoteInterface services
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <main.h>

#include <cbor.h>

#include <interfaces/usb-device.h>
#include <interfaces/notify.h>
#include <interfaces/remote-interface.h>
#include <interfaces/servicelocator.h>

#include "remote-interface-usb.h"

#define MODULE_NAME "remote-interface-usb"

#if defined(CONFIG_SERVICE_REMOTE_INTERFACE_USB_DEBUG)
	#define REMOTE_INTERFACE_USB_DEBUG(...) u_log(system_log, LOG_TYPE_DEBUG, __VA_ARGS__)
#else
	#define REMOTE_INTERFACE_USB_DEBUG(...) ((void)0)
#endif

#define REMOTE_INTERFACE_USB_CLASS 0xff
#define REMOTE_INTERFACE_USB_SUBCLASS 0x52
#define REMOTE_INTERFACE_USB_PROTOCOL 0x49
#define REMOTE_INTERFACE_USB_MPS 64

#define REMOTE_INTERFACE_USB_CONTROL_CH 0

/* Task notification bits. */
#define REMOTE_INTERFACE_USB_EV_RX 0x01
#define REMOTE_INTERFACE_USB_EV_TX 0x02
#define REMOTE_INTERFACE_USB_EV_RESET 0x04

#define REMOTE_INTERFACE_USB_WRITE_TIMEOUT_MS 100
#define REMOTE_INTERFACE_USB_TX_TIMEOUT_MS 100
#define REMOTE_INTERFACE_USB_STACK_SIZE (configMINIMAL_STACK_SIZE + 512)


/**********************************************************************************************************************
 * Helpers
 **********************************************************************************************************************/

/* Find an advertised RemoteInterface by the name in the CBOR text string @p n. Interfaces advertised without
 * a name are not addressable. */
static RemoteInterface *find_interface(CborValue *n) {
	Interface *iface = NULL;
	for (size_t i = 0; iservicelocator_query_type_id(locator, ISERVICELOCATOR_TYPE_REMOTE_INTERFACE, i, &iface) == ISERVICELOCATOR_RET_OK; i++) {
		const char *name = NULL;
		if (iservicelocator_get_name(locator, iface, &name) != ISERVICELOCATOR_RET_OK || name == NULL) {
			continue;
		}
		bool eq = false;
		if (cbor_value_text_string_equals(n, name, &eq) == CborNoError && eq) {
			return (RemoteInterface *)iface;
		}
	}
	return NULL;
}


/**********************************************************************************************************************
 * Sending to the host
 **********************************************************************************************************************/

/* Send the message prepared in tx_msg (channel byte included). A message not read by the host in time is dropped. */
static void send_message(RemoteInterfaceUsb *self, size_t len) {
	REMOTE_INTERFACE_USB_DEBUG(U_LOG_MODULE_PREFIX("ch %u tx, len %u"), (unsigned)self->tx_msg[0], (unsigned)len - 1);

	usb_device_ret_t ret = self->ep_in.vmt->write(&self->ep_in, self->tx_msg, len, REMOTE_INTERFACE_USB_TX_TIMEOUT_MS);
	if (ret != USB_DEVICE_RET_OK) {
		REMOTE_INTERFACE_USB_DEBUG(U_LOG_MODULE_PREFIX("ch %u tx failed (%d)"), (unsigned)self->tx_msg[0], ret);
	}
}


/* The interface closed the session: tell the host with an empty message and free the interface's session slot
 * right away. The channel stays reserved until the host closes it. */
static void channel_closed(RemoteInterfaceUsb *self, uint8_t ch) {
	struct remote_interface_usb_channel *c = &self->channels[ch - 1];

	u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("ch %u closed by the interface"), (unsigned)ch);
	self->tx_msg[0] = ch;
	send_message(self, 1);
	c->ri->vmt->close(c->ri, c->session);
	c->session = NULL;
}


/* Free a channel, closing its session if still open. */
static void channel_free(RemoteInterfaceUsb *self, uint8_t ch) {
	struct remote_interface_usb_channel *c = &self->channels[ch - 1];

	if (c->session != NULL) {
		c->ri->vmt->close(c->ri, c->session);
	}
	memset(c, 0, sizeof(struct remote_interface_usb_channel));
}


static void channels_free(RemoteInterfaceUsb *self) {
	for (uint16_t ch = 1; ch <= CONFIG_SERVICE_REMOTE_INTERFACE_USB_CHANNELS; ch++) {
		if (self->channels[ch - 1].used) {
			channel_free(self, ch);
		}
	}
}


/* Pull messages from all open sessions and send them to the host. One message per channel is taken in each round
 * so a busy channel does not starve the others. */
static void process_tx(RemoteInterfaceUsb *self) {
	bool progress = true;
	while (progress) {
		progress = false;
		for (uint16_t ch = 1; ch <= CONFIG_SERVICE_REMOTE_INTERFACE_USB_CHANNELS; ch++) {
			struct remote_interface_usb_channel *c = &self->channels[ch - 1];
			if (c->session == NULL) {
				continue;
			}
			size_t len = 0;
			remote_interface_ret_t ret = c->ri->vmt->read(c->ri, c->session, &self->tx_msg[1], self->msg_size - 1,
			                                              &len, 0);
			if (ret == REMOTE_INTERFACE_RET_OK) {
				self->tx_msg[0] = ch;
				send_message(self, len + 1);
				progress = true;
			} else if (ret == REMOTE_INTERFACE_RET_CLOSED) {
				channel_closed(self, ch);
			}
		}
	}
}


/**********************************************************************************************************************
 * Control commands
 **********************************************************************************************************************/

static void encode_err(CborEncoder *omap, const char *err) {
	cbor_encode_text_stringz(omap, "err");
	cbor_encode_text_stringz(omap, err);
}


static void encode_ok(CborEncoder *omap) {
	cbor_encode_text_stringz(omap, "ret");
	cbor_encode_text_stringz(omap, "ok");
}


static void process_cc_walk(CborValue *imap, CborEncoder *omap) {
	CborValue n;
	cbor_value_map_find_value(imap, "n", &n);
	bool found = !cbor_value_is_valid(&n) || cbor_value_is_null(&n);
	if (!found && !cbor_value_is_text_string(&n)) {
		encode_err(omap, "missing name");
		return;
	}

	/* Single pass: once the requested interface is found, the next named one is returned. */
	Interface *iface = NULL;
	for (size_t i = 0; iservicelocator_query_type_id(locator, ISERVICELOCATOR_TYPE_REMOTE_INTERFACE, i, &iface) == ISERVICELOCATOR_RET_OK; i++) {
		const char *name = NULL;
		if (iservicelocator_get_name(locator, iface, &name) != ISERVICELOCATOR_RET_OK || name == NULL) {
			continue;
		}
		if (found) {
			cbor_encode_text_stringz(omap, "n");
			cbor_encode_text_stringz(omap, name);
			return;
		}
		bool eq = false;
		if (cbor_value_text_string_equals(&n, name, &eq) == CborNoError && eq) {
			found = true;
		}
	}

	if (!found) {
		encode_err(omap, "not found");
		return;
	}
	cbor_encode_text_stringz(omap, "n");
	cbor_encode_null(omap);
}


static void process_cc_desc(CborValue *imap, CborEncoder *omap) {
	CborValue n;
	cbor_value_map_find_value(imap, "n", &n);
	if (!cbor_value_is_valid(&n) || !cbor_value_is_text_string(&n)) {
		encode_err(omap, "missing name");
		return;
	}
	RemoteInterface *ri = find_interface(&n);
	if (ri == NULL) {
		encode_err(omap, "not found");
		return;
	}

	cbor_encode_text_stringz(omap, "p");
	cbor_encode_text_stringz(omap, ri->desc->protocol);
	if (ri->desc->protocol_version != NULL) {
		cbor_encode_text_stringz(omap, "pv");
		cbor_encode_text_stringz(omap, ri->desc->protocol_version);
	}
	cbor_encode_text_stringz(omap, "mtu");
	cbor_encode_uint(omap, ri->desc->mtu);
	cbor_encode_text_stringz(omap, "ms");
	cbor_encode_uint(omap, ri->desc->max_sessions);
}


static void process_cc_open(RemoteInterfaceUsb *self, CborValue *imap, CborEncoder *omap) {
	CborValue n;
	cbor_value_map_find_value(imap, "n", &n);
	if (!cbor_value_is_valid(&n) || !cbor_value_is_text_string(&n)) {
		encode_err(omap, "missing name");
		return;
	}
	RemoteInterface *ri = find_interface(&n);
	if (ri == NULL) {
		encode_err(omap, "not found");
		return;
	}

	uint16_t ch = 0;
	for (uint16_t i = 1; i <= CONFIG_SERVICE_REMOTE_INTERFACE_USB_CHANNELS; i++) {
		if (!self->channels[i - 1].used) {
			ch = i;
			break;
		}
	}
	if (ch == 0) {
		encode_err(omap, "no channel");
		return;
	}

	/* The message buffers were sized at start, an interface advertised later may not fit. */
	if (ri->desc->mtu > self->msg_size - 1) {
		encode_err(omap, "open failed");
		return;
	}

	void *session = NULL;
	remote_interface_ret_t ret = ri->vmt->open(ri, &self->session_notify, &session, 0);
	if (ret == REMOTE_INTERFACE_RET_TIMEOUT) {
		encode_err(omap, "busy");
		return;
	}
	if (ret != REMOTE_INTERFACE_RET_OK) {
		encode_err(omap, "open failed");
		return;
	}

	self->channels[ch - 1].used = true;
	self->channels[ch - 1].ri = ri;
	self->channels[ch - 1].session = session;
	u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("ch %u opened, protocol '%s'"), (unsigned)ch,
	      ri->desc->protocol);

	encode_ok(omap);
	cbor_encode_text_stringz(omap, "ch");
	cbor_encode_uint(omap, ch);
}


static void process_cc_close(RemoteInterfaceUsb *self, CborValue *imap, CborEncoder *omap) {
	CborValue v;
	cbor_value_map_find_value(imap, "ch", &v);
	if (!cbor_value_is_valid(&v) || !cbor_value_is_unsigned_integer(&v)) {
		encode_err(omap, "missing channel");
		return;
	}
	uint64_t ch = 0;
	cbor_value_get_uint64(&v, &ch);
	if (ch < 1 || ch > CONFIG_SERVICE_REMOTE_INTERFACE_USB_CHANNELS || !self->channels[ch - 1].used) {
		encode_err(omap, "not found");
		return;
	}

	channel_free(self, (uint8_t)ch);
	u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("ch %u closed"), (unsigned)ch);

	encode_ok(omap);
}


static void process_cc_reset(RemoteInterfaceUsb *self, CborEncoder *omap) {
	channels_free(self);
	u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("reset by the host, all channels closed"));

	encode_ok(omap);
}


/* Process a single control request and send the response on the control channel. Malformed requests (not a map,
 * no command) are dropped. */
static void process_control(RemoteInterfaceUsb *self, const uint8_t *buf, size_t len) {
	CborParser parser;
	CborValue imap;
	cbor_parser_init(buf, len, 0, &parser, &imap);
	if (!cbor_value_is_map(&imap)) {
		return;
	}

	CborValue cmd_v;
	cbor_value_map_find_value(&imap, "c", &cmd_v);
	if (!cbor_value_is_valid(&cmd_v) || !cbor_value_is_text_string(&cmd_v)) {
		return;
	}

	char cmd[8];
	size_t cmd_len = sizeof(cmd);
	if (cbor_value_copy_text_string(&cmd_v, cmd, &cmd_len, NULL) != CborNoError) {
		cmd[0] = '\0';
	}
	REMOTE_INTERFACE_USB_DEBUG(U_LOG_MODULE_PREFIX("control '%s'"), cmd);

	/* The response is built directly in the transmit buffer after the channel byte. */
	CborEncoder encoder;
	CborEncoder omap;
	cbor_encoder_init(&encoder, &self->tx_msg[1], self->msg_size - 1, 0);
	cbor_encoder_create_map(&encoder, &omap, CborIndefiniteLength);

	if (!strcmp(cmd, "walk")) {
		process_cc_walk(&imap, &omap);
	} else if (!strcmp(cmd, "desc")) {
		process_cc_desc(&imap, &omap);
	} else if (!strcmp(cmd, "open")) {
		process_cc_open(self, &imap, &omap);
	} else if (!strcmp(cmd, "close")) {
		process_cc_close(self, &imap, &omap);
	} else if (!strcmp(cmd, "reset")) {
		process_cc_reset(self, &omap);
	} else {
		encode_err(&omap, "not supported");
	}

	if (cbor_encoder_close_container(&encoder, &omap) != CborNoError) {
		u_log(system_log, LOG_TYPE_WARN, U_LOG_MODULE_PREFIX("control response does not fit the buffer"));
		return;
	}
	self->tx_msg[0] = REMOTE_INTERFACE_USB_CONTROL_CH;
	send_message(self, cbor_encoder_get_buffer_size(&encoder, &self->tx_msg[1]) + 1);
}


/**********************************************************************************************************************
 * Receiving from the host
 **********************************************************************************************************************/

/* Dispatch a message received from the host: a control request or a message for a channel's session. Messages for
 * a channel without an open session and empty messages are dropped. */
static void process_message(RemoteInterfaceUsb *self, size_t len) {
	if (len == 0) {
		return;
	}
	uint8_t ch = self->rx_msg[0];

	if (ch == REMOTE_INTERFACE_USB_CONTROL_CH) {
		process_control(self, &self->rx_msg[1], len - 1);
		return;
	}

	REMOTE_INTERFACE_USB_DEBUG(U_LOG_MODULE_PREFIX("ch %u rx, len %u"), (unsigned)ch, (unsigned)len - 1);

	if (ch > CONFIG_SERVICE_REMOTE_INTERFACE_USB_CHANNELS || len == 1) {
		return;
	}
	struct remote_interface_usb_channel *c = &self->channels[ch - 1];
	if (c->session == NULL) {
		return;
	}
	remote_interface_ret_t ret = c->ri->vmt->write(c->ri, c->session, &self->rx_msg[1], len - 1,
	                                               REMOTE_INTERFACE_USB_WRITE_TIMEOUT_MS);
	if (ret == REMOTE_INTERFACE_RET_CLOSED) {
		/* Send the messages still queued before the closing indication. */
		process_tx(self);
		if (c->session != NULL) {
			channel_closed(self, ch);
		}
	}
}


static void process_rx(RemoteInterfaceUsb *self) {
	size_t len = 0;
	while (self->ep_out.vmt->read(&self->ep_out, self->rx_msg, self->msg_size, &len, 0) == USB_DEVICE_RET_OK) {
		process_message(self, len);
	}
}


/* Close all channels when the host resets the bus or deselects the configuration, then forward every event to the
 * caller's callback. Runs in the USB device task, so it only notifies the service task. */
static void event_handler(void *ctx, const struct usb_device_event *event) {
	RemoteInterfaceUsb *self = ctx;

	if (event->type == USB_DEVICE_EVENT_RESET || event->type == USB_DEVICE_EVENT_DECONFIGURED) {
		xTaskNotify(self->task, REMOTE_INTERFACE_USB_EV_RESET, eSetBits);
	}

	if (self->conf.event_cb != NULL) {
		self->conf.event_cb(self->conf.event_cb_ctx, event);
	}
}


static notify_ret_t session_notify(Notify *notify, uint32_t value) {
	(void)value;
	RemoteInterfaceUsb *self = notify->parent;
	xTaskNotify(self->task, REMOTE_INTERFACE_USB_EV_TX, eSetBits);
	return NOTIFY_RET_OK;
}


static notify_ret_t rx_notify(Notify *notify, uint32_t value) {
	(void)value;
	RemoteInterfaceUsb *self = notify->parent;
	xTaskNotify(self->task, REMOTE_INTERFACE_USB_EV_RX, eSetBits);
	return NOTIFY_RET_OK;
}


static const struct notify_vmt remote_interface_usb_session_notify_vmt = {
	.notify = session_notify,
};


static const struct notify_vmt remote_interface_usb_rx_notify_vmt = {
	.notify = rx_notify,
};


static void remote_interface_usb_task(void *p) {
	RemoteInterfaceUsb *self = p;

	while (true) {
		uint32_t events = 0;
		xTaskNotifyWait(0, UINT32_MAX, &events, portMAX_DELAY);

		if (events & REMOTE_INTERFACE_USB_EV_RESET) {
			channels_free(self);
			u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("bus reset, all channels closed"));
		}

		process_rx(self);
		process_tx(self);
	}
}


/**********************************************************************************************************************
 * Public API
 **********************************************************************************************************************/

remote_interface_usb_ret_t remote_interface_usb_init(RemoteInterfaceUsb *self, const struct remote_interface_usb_conf *conf) {
	if (u_assert(self != NULL) ||
	    u_assert(conf != NULL)) {
		return REMOTE_INTERFACE_USB_RET_NULL;
	}
	memset(self, 0, sizeof(RemoteInterfaceUsb));
	memcpy(&self->conf, conf, sizeof(struct remote_interface_usb_conf));

	return REMOTE_INTERFACE_USB_RET_OK;
}


remote_interface_usb_ret_t remote_interface_usb_start(RemoteInterfaceUsb *self) {
	if (u_assert(self != NULL) ||
	    u_assert(self->conf.usb != NULL)) {
		return REMOTE_INTERFACE_USB_RET_NULL;
	}

	/* Size the message buffers to the largest interface advertised so far. */
	Interface *iface = NULL;
	for (size_t i = 0; iservicelocator_query_type_id(locator, ISERVICELOCATOR_TYPE_REMOTE_INTERFACE, i, &iface) == ISERVICELOCATOR_RET_OK; i++) {
		RemoteInterface *ri = (RemoteInterface *)iface;
		if (ri->desc->mtu + 1 > self->msg_size) {
			self->msg_size = ri->desc->mtu + 1;
		}
	}
	if (self->msg_size == 0) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("no RemoteInterface advertised"));
		return REMOTE_INTERFACE_USB_RET_FAILED;
	}

	self->rx_msg = malloc(self->msg_size);
	self->tx_msg = malloc(self->msg_size);
	if (self->rx_msg == NULL || self->tx_msg == NULL) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot allocate resources"));
		goto err;
	}

	self->session_notify.vmt = &remote_interface_usb_session_notify_vmt;
	self->session_notify.parent = self;
	self->rx_notify.vmt = &remote_interface_usb_rx_notify_vmt;
	self->rx_notify.parent = self;

	if (self->conf.usb->vmt->add_interface(self->conf.usb, &(const struct usb_iface_desc) {
		.class = REMOTE_INTERFACE_USB_CLASS,
		.subclass = REMOTE_INTERFACE_USB_SUBCLASS,
		.protocol = REMOTE_INTERFACE_USB_PROTOCOL,
		.name = "RemoteInterface",
	}, &self->iface) != USB_DEVICE_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot add the USB interface"));
		goto err;
	}
	if (self->iface.vmt->add_endpoint(&self->iface, &(const struct usb_ep_desc) {
		.type = USB_EP_TYPE_BULK,
		.dir = USB_EP_DIR_OUT,
		.mps = REMOTE_INTERFACE_USB_MPS,
		.buf_size = self->msg_size,
		.notify = &self->rx_notify,
	}, &self->ep_out) != USB_DEVICE_RET_OK ||
	    self->iface.vmt->add_endpoint(&self->iface, &(const struct usb_ep_desc) {
		.type = USB_EP_TYPE_BULK,
		.dir = USB_EP_DIR_IN,
		.mps = REMOTE_INTERFACE_USB_MPS,
	}, &self->ep_in) != USB_DEVICE_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot add the USB endpoints"));
		goto err;
	}

	/* The task must exist before the event handler and the notifications start waking it up. */
	xTaskCreate(remote_interface_usb_task, "ri-usb", REMOTE_INTERFACE_USB_STACK_SIZE, (void *)self, 1, &self->task);
	if (self->task == NULL) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start the task"));
		goto err;
	}
	self->conf.usb->vmt->set_event_handler(self->conf.usb, event_handler, self);

	u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("service started, max message %u"),
	      (unsigned)self->msg_size - 1);
	return REMOTE_INTERFACE_USB_RET_OK;
err:
	free(self->rx_msg);
	self->rx_msg = NULL;
	free(self->tx_msg);
	self->tx_msg = NULL;
	return REMOTE_INTERFACE_USB_RET_FAILED;
}
