/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Generic USB device controller interface
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

/**
 * A UsbDevice is a USB device controller (the peripheral side of a USB link). It is implemented by a controller
 * driver which handles the default control endpoint, the enumeration and all standard requests on its own. A USB
 * function (a RemoteInterface transport, a CDC serial port, ...) builds its interfaces and endpoints on top of it,
 * the controller generates the descriptors from them. The functions move data through their endpoints only.
 *
 * The object tree is built before the device is started:
 *
 *   UsbDevice        add_interface() for each interface of each function
 *     UsbIface       add_endpoint() for each endpoint of the interface
 *       UsbEp        read()/write() whole transfers
 *
 * A transfer is a sequence of packets terminated by a short packet or a zero length packet, the endpoints always
 * carry whole transfers. An OUT endpoint receives into a buffer owned by the controller, while the buffer holds an
 * unread transfer, the endpoint NAKs further packets (the host retries). The conceptual documentation is in
 * doc/interfaces/usb-device.md.
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <interfaces/notify.h>


typedef enum {
	USB_DEVICE_RET_OK = 0,

	/** A generic failure not covered by a more specific code. */
	USB_DEVICE_RET_FAILED,

	/** A NULL pointer was given as an instance or a required argument. */
	USB_DEVICE_RET_NULL,

	/** A wrong argument value was used (an unsupported endpoint type or packet size, a transfer bigger than the
	 *  endpoint buffer, an operation on an endpoint of the wrong direction). */
	USB_DEVICE_RET_BAD_ARG,

	/** The controller has no resources left (endpoints, FIFO memory, RAM). */
	USB_DEVICE_RET_NOMEM,

	/** The device is not configured by the host, or the transfer was aborted by a bus reset or a
	 *  deconfiguration. */
	USB_DEVICE_RET_NOT_CONFIGURED,

	/** The transfer did not complete within the given timeout. */
	USB_DEVICE_RET_TIMEOUT,
} usb_device_ret_t;


enum usb_device_event_type {
	/** The host reset the bus. The device is not configured afterwards, any transfer in progress was aborted. */
	USB_DEVICE_EVENT_RESET = 0,

	/** The host selected the configuration, the endpoints are active. */
	USB_DEVICE_EVENT_CONFIGURED,

	/** The host deselected the configuration. */
	USB_DEVICE_EVENT_DECONFIGURED,

	/** The bus is idle (the host suspended the device, or the cable was unplugged). */
	USB_DEVICE_EVENT_SUSPEND,

	/** The bus activity resumed after a suspend. */
	USB_DEVICE_EVENT_RESUME,
};

struct usb_device_event {
	enum usb_device_event_type type;
};

/**
 * Bus event callback. Called from the controller's task, the callback must not block and must not call back into
 * the controller.
 */
typedef void (*usb_device_event_cb)(void *cb_ctx, const struct usb_device_event *event);

struct usb_iface_desc {
	/** Interface class, subclass and protocol codes (eg. 0xff for a vendor specific interface). */
	uint8_t class;
	uint8_t subclass;
	uint8_t protocol;

	/** Interface name exposed as a string descriptor. NULL if the interface has no name. Must stay valid for the
	 *  whole lifetime of the device. */
	const char *name;
};

enum usb_ep_type {
	USB_EP_TYPE_BULK = 0,
	USB_EP_TYPE_INTERRUPT,
};

enum usb_ep_dir {
	/** Host to device. */
	USB_EP_DIR_OUT = 0,

	/** Device to host. */
	USB_EP_DIR_IN,
};

struct usb_ep_desc {
	enum usb_ep_type type;
	enum usb_ep_dir dir;

	/** Maximum packet size in bytes (at most 64 on a full speed device). */
	uint16_t mps;

	/** Polling interval of an interrupt endpoint in frames (ms), ignored for bulk endpoints. */
	uint8_t interval;

	/** Size of the receive buffer of an OUT endpoint, the largest transfer accepted. Bigger transfers are
	 *  dropped. Ignored for IN endpoints. */
	size_t buf_size;

	/** Called when a transfer completes (an OUT transfer is ready to be read, an IN transfer was sent). The
	 *  value is the length of the transfer. NULL if the function only uses blocking calls. */
	Notify *notify;
};


typedef struct usb_device UsbDevice;
typedef struct usb_iface UsbIface;
typedef struct usb_ep UsbEp;


struct usb_ep_vmt {
	/**
	 * @brief Send a transfer to the host
	 *
	 * The data is sent as a sequence of packets, terminated by a zero length packet if @p len is a multiple of
	 * the endpoint packet size. Blocks until the host has read the whole transfer. A transfer not read within
	 * the timeout is aborted, the host may have received its beginning.
	 *
	 * @param self Endpoint instance (IN)
	 * @param buf Data to send
	 * @param len Data length, 0 sends a single zero length packet
	 * @param timeout_ms Time to wait for the host to read the transfer
	 *
	 * @return USB_DEVICE_RET_OK if the transfer was sent,
	 *         USB_DEVICE_RET_TIMEOUT if it was not read in time and was aborted,
	 *         USB_DEVICE_RET_NOT_CONFIGURED if the device is not configured or the transfer was aborted by the
	 *         host,
	 *         USB_DEVICE_RET_BAD_ARG if the endpoint is not an IN endpoint.
	 */
	usb_device_ret_t (*write)(UsbEp *self, const void *buf, size_t len, uint32_t timeout_ms);

	/**
	 * @brief Receive a transfer from the host
	 *
	 * Copy the oldest received transfer to @p buf and let the endpoint receive the next one.
	 *
	 * @param self Endpoint instance (OUT)
	 * @param buf Buffer the transfer is copied to
	 * @param size Size of @p buf, at least the endpoint buf_size
	 * @param len Length of the received transfer
	 * @param timeout_ms Time to wait for a transfer, 0 to return immediately
	 *
	 * @return USB_DEVICE_RET_OK if a transfer was returned,
	 *         USB_DEVICE_RET_TIMEOUT if no transfer was received within @p timeout_ms,
	 *         USB_DEVICE_RET_NOT_CONFIGURED if the device is not configured,
	 *         USB_DEVICE_RET_BAD_ARG if the endpoint is not an OUT endpoint or @p size is smaller than the
	 *         endpoint buf_size.
	 */
	usb_device_ret_t (*read)(UsbEp *self, void *buf, size_t size, size_t *len, uint32_t timeout_ms);
};

/**
 * A single endpoint. Preallocated by the function and populated by UsbIface add_endpoint.
 */
struct usb_ep {
	const struct usb_ep_vmt *vmt;

	/** Owning interface. */
	UsbIface *parent;

	/** Controller private per endpoint state. */
	void *priv;
};


struct usb_iface_vmt {
	/**
	 * @brief Add an endpoint to the interface
	 *
	 * The controller assigns the endpoint number. Must be called before the device is started.
	 *
	 * @param self Interface instance
	 * @param desc Endpoint description, the structure is copied
	 * @param ep Preallocated endpoint instance to populate
	 *
	 * @return USB_DEVICE_RET_OK on success,
	 *         USB_DEVICE_RET_BAD_ARG on an unsupported type or packet size,
	 *         USB_DEVICE_RET_NOMEM if no endpoint or memory is left,
	 *         USB_DEVICE_RET_FAILED if the device is already started.
	 */
	usb_device_ret_t (*add_endpoint)(UsbIface *self, const struct usb_ep_desc *desc, UsbEp *ep);
};

/**
 * A single interface. Preallocated by the function and populated by UsbDevice add_interface.
 */
struct usb_iface {
	const struct usb_iface_vmt *vmt;

	/** Owning device. */
	UsbDevice *parent;

	/** Controller private per interface state. */
	void *priv;
};


struct usb_device_vmt {
	/**
	 * @brief Add an interface to the device configuration
	 *
	 * The controller assigns the interface number in the order the interfaces are added. Must be called before
	 * the device is started.
	 *
	 * @param self Device instance
	 * @param desc Interface description, the structure is copied
	 * @param iface Preallocated interface instance to populate
	 *
	 * @return USB_DEVICE_RET_OK on success,
	 *         USB_DEVICE_RET_NOMEM if no memory is left,
	 *         USB_DEVICE_RET_FAILED if the device is already started.
	 */
	usb_device_ret_t (*add_interface)(UsbDevice *self, const struct usb_iface_desc *desc, UsbIface *iface);

	/**
	 * @brief Set the bus event callback
	 *
	 * The device has a single callback, owned by the function using it (which may forward the events further).
	 *
	 * @param self Device instance
	 * @param cb Callback, NULL to remove it
	 * @param cb_ctx Context passed to the callback
	 *
	 * @return USB_DEVICE_RET_OK.
	 */
	usb_device_ret_t (*set_event_handler)(UsbDevice *self, usb_device_event_cb cb, void *cb_ctx);

	/**
	 * @brief Connect the device to the bus
	 *
	 * Allocate the endpoint resources and signal the device presence to the host.
	 *
	 * @param self Device instance
	 *
	 * @return USB_DEVICE_RET_OK on success,
	 *         USB_DEVICE_RET_NOMEM if the endpoints do not fit the controller resources,
	 *         USB_DEVICE_RET_FAILED on a hardware failure.
	 */
	usb_device_ret_t (*start)(UsbDevice *self);

	/**
	 * @brief Disconnect the device from the bus
	 *
	 * Abort all transfers in progress. The device may be started again.
	 *
	 * @param self Device instance
	 *
	 * @return USB_DEVICE_RET_OK.
	 */
	usb_device_ret_t (*stop)(UsbDevice *self);
};

struct usb_device {
	const struct usb_device_vmt *vmt;
	void *parent;
};
