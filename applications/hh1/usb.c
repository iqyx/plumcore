/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * nwdaq-main-hh1 application USB device
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

#include <stdint.h>

#include <main.h>

#include <interfaces/servicelocator.h>
#include "app.h"

#define MODULE_NAME "hh1-usb"


/* Log the bus state changes. Runs in the USB device task, must not block. */
static void app_usb_event_handler(void *ctx, const struct usb_device_event *event) {
	(void)ctx;

	switch (event->type) {
		case USB_DEVICE_EVENT_CONFIGURED:
			u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("configured by the host"));
			break;
		case USB_DEVICE_EVENT_DECONFIGURED:
			u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("deconfigured"));
			break;
		default:
			break;
	}
}


app_ret_t app_usb_conf_init(App *self) {
	self->usb_enabled = false;

	configlib_init_map(&self->usb_conf_tree.ufp0, "ufp0", NULL, CONF_SUBTREE);
	configlib_init_map_append(&self->usb_conf_tree.enabled, "enabled", &self->usb_enabled, CONF_B,
		&self->usb_conf_tree.ufp0, CONF_DIR_CHILD);
	self->usb_conf_tree.enabled.flags = CONF_READ | CONF_WRITE;
	configlib_set_default(&self->usb_conf_tree.enabled, (union conf_val){.b = false});
	configlib_set_description(&self->usb_conf_tree.enabled, "Enable the USB device",
		"When set, the USB device is started and connected to the bus after boot. A change takes effect after "
		"a reboot.");

	iservicelocator_add(locator, ISERVICELOCATOR_TYPE_CONF, (Interface *)&self->usb_conf_tree.ufp0.conf,
		"device usb ufp0");
	return APP_RET_OK;
}


app_ret_t app_usb_init(App *self) {
	if (!self->usb_enabled) {
		u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("USB device disabled"));
		return APP_RET_OK;
	}

	u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("--------------- starting USB services ----------------"));

	/* Discover the USB device advertised by the port. */
	self->usb = NULL;
	if (iservicelocator_query_name_type(locator, "usb", ISERVICELOCATOR_TYPE_USB_DEVICE, (Interface **)&self->usb) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("USB device not found"));
		return APP_RET_FAILED;
	}

	/* Export all advertised RemoteInterfaces over USB. The transport owns the device event callback, the
	 * application handler is forwarded to it. Its USB interface is added here, before the device is started.
	 * The interface string carries the device name, the host matches the device by it. */
	if (remote_interface_usb_init(&self->ri_usb, &(const struct remote_interface_usb_conf) {
		.usb = self->usb,
		.name = self->device_name,
		.event_cb = app_usb_event_handler,
		.event_cb_ctx = self,
	}) != REMOTE_INTERFACE_USB_RET_OK ||
	    remote_interface_usb_start(&self->ri_usb) != REMOTE_INTERFACE_USB_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start the RemoteInterface USB transport"));
		return APP_RET_FAILED;
	}

	/* Connect to the bus. */
	if (self->usb->vmt->start(self->usb) != USB_DEVICE_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start the USB device"));
		return APP_RET_FAILED;
	}

	u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("all USB services started successfully"));
	return APP_RET_OK;
}
