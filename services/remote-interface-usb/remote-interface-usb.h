/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * USB transport for RemoteInterface services
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

/**
 * @file
 *
 * Exports all RemoteInterface instances advertised in the service locator (ISERVICELOCATOR_TYPE_REMOTE_INTERFACE)
 * over a single vendor specific USB interface. The conceptual documentation is in
 * doc/services/remote-interface-usb.md.
 *
 * USB layout
 * ==========
 * One interface, class 0xff (vendor specific), subclass 0x52, protocol 0x49 ('R', 'I'), named "RemoteInterface",
 * with one bulk OUT and one bulk IN endpoint of 64 byte packets.
 *
 * Framing
 * =======
 * Every USB transfer carries a single message: a channel byte followed by the payload. The transfer boundaries
 * (a short or a zero length packet) delimit the messages, there is no fragmentation header. Channel 0 is the
 * control channel, channels 1..N carry the sessions.
 *
 * Control protocol
 * ================
 * Requests are CBOR maps with a "c" key (command string), responses are CBOR maps holding only the result fields.
 * On error the response contains an "err" text string. The commands are the same as of remote-interface-ble:
 *
 *  walk    n → {n}          next interface after n in the service locator order. n null (or absent) returns the
 *                           first one, the response after the last one is n null.
 *  desc    n → {p, pv, mtu, ms}
 *  open    n → {ret:"ok", ch}
 *  close   ch → {ret:"ok"}
 *  reset   → {ret:"ok"}     close all channels (sent by a host when it connects, cleaning up after a previous host
 *                           which did not close its channels)
 *
 * A message with an empty payload (the channel byte only) sent by the device means the session was closed by the
 * interface. The channel stays reserved until the host sends an explicit close command. All channels are closed on
 * a bus reset or a deconfiguration.
 *
 * Lifecycle
 * =========
 *   1. remote_interface_usb_init()     copy the configuration
 *   2. remote_interface_usb_start()    add the USB interface, take over the UsbDevice event callback, start the task.
 *                                      The RemoteInterface instances must be advertised before, their largest MTU
 *                                      sizes the message buffers.
 *   3. usb->vmt->start()               connect the device to the bus (owned by the caller)
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

#include <main.h>

#include <interfaces/usb-device.h>
#include <interfaces/notify.h>
#include <interfaces/remote-interface.h>


typedef enum {
	REMOTE_INTERFACE_USB_RET_OK = 0,
	REMOTE_INTERFACE_USB_RET_FAILED,
	REMOTE_INTERFACE_USB_RET_NULL,
	REMOTE_INTERFACE_USB_RET_NOMEM,
} remote_interface_usb_ret_t;


struct remote_interface_usb_conf {
	/** USB device controller the interface is added to. */
	UsbDevice *usb;

	/** Optional name published as the interface string descriptor, the host uses it to recognise the device.
	 *  Must stay valid for the whole lifetime of the service. NULL publishes no interface string. */
	const char *name;

	/** Optional USB event callback. The service owns the device's single event callback, every event is
	 *  forwarded here. NULL disables forwarding. */
	usb_device_event_cb event_cb;
	void *event_cb_ctx;
};


typedef struct remote_interface_usb RemoteInterfaceUsb;

struct remote_interface_usb_channel {
	/** The channel is allocated by an open command. */
	bool used;

	/** Interface and its session, the session is NULL after it was closed by the interface (the channel is
	 *  reserved until the host closes it). */
	RemoteInterface *ri;
	void *session;
};

struct remote_interface_usb {
	struct remote_interface_usb_conf conf;

	/** USB interface and its endpoints. */
	UsbIface iface;
	UsbEp ep_out;
	UsbEp ep_in;

	/** Notify interface passed to every opened session, and the one of the OUT endpoint, both wake up the
	 *  task. */
	Notify session_notify;
	Notify rx_notify;

	/** Size of the message buffers below: the channel byte and the largest MTU of the interfaces advertised at
	 *  start. */
	size_t msg_size;

	/** Message received from the host, and the message being sent to it. */
	uint8_t *rx_msg;
	uint8_t *tx_msg;

	struct remote_interface_usb_channel channels[CONFIG_SERVICE_REMOTE_INTERFACE_USB_CHANNELS];

	TaskHandle_t task;
};


/**
 * @brief Initialize the service
 *
 * @param self Preallocated instance
 * @param conf Service configuration, the structure is copied
 */
remote_interface_usb_ret_t remote_interface_usb_init(RemoteInterfaceUsb *self, const struct remote_interface_usb_conf *conf);

/**
 * @brief Add the USB interface and start serving
 *
 * Must be called after the RemoteInterface instances are advertised and before the caller starts the USB device.
 * Interfaces advertised later are served too, unless their MTU is bigger than the largest one seen here.
 */
remote_interface_usb_ret_t remote_interface_usb_start(RemoteInterfaceUsb *self);
