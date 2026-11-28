/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * STM32 USB OTG FS device controller driver
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

/**
 * @file
 *
 * Device mode driver of the Synopsys DWC2 OTG FS core found in the STM32U5 family, implementing the generic
 * UsbDevice interface. The conceptual documentation is in doc/services/stm32-usb.md.
 *
 * The driver handles the default control endpoint (enumeration, standard requests, descriptors generated from the
 * interfaces and endpoints added by the functions) in its own task. Data endpoints move whole transfers one packet
 * at a time from the interrupt handler, OUT endpoints receive into a driver owned buffer and NAK while it holds an
 * unread transfer.
 *
 * The port is responsible for the clocks and the supply: the 48 MHz kernel clock (HSI48 synchronised by the CRS to
 * the USB SOF), the VDDUSB valid indication, the bus clock enable, the D+/D- pins and the interrupt priority. VBUS is
 * not sensed, the B-session valid signal is overridden.
 *
 * Lifecycle
 * =========
 *   1. stm32_usb_init()       copy the configuration (called by the port)
 *   2. add_interface(), add_endpoint() through the UsbDevice interface (the functions)
 *   3. start()                initialise the core and connect to the bus
 *   4. stop()                 disconnect, eg. before the 48 MHz clock is gated
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

#include <main.h>

#include <interfaces/usb-device.h>
#include <interfaces/notify.h>


/* Number of bidirectional endpoints of the OTG FS core, including the control endpoint. */
#define STM32_USB_EP_COUNT 6


typedef enum {
	STM32_USB_RET_OK = 0,
	STM32_USB_RET_FAILED,
	STM32_USB_RET_NULL,
} stm32_usb_ret_t;


struct stm32_usb_conf {
	/** Base address of the OTG FS peripheral registers. */
	void *mmio_base;

	/** Device descriptor identification. */
	uint16_t vid;
	uint16_t pid;
	uint16_t bcd_device;

	/** String descriptors, NULL if not used. Must stay valid for the whole lifetime of the driver. */
	const char *manufacturer;
	const char *product;
	const char *serial;

	/** The device has its own power source, it draws at most @p max_power_ma from the bus. */
	bool self_powered;
	uint16_t max_power_ma;
};


typedef struct stm32_usb Stm32Usb;

/* Interface added by a function, kept in the order of the interface numbers. */
struct stm32_usb_iface {
	struct usb_iface_desc desc;
	uint8_t num;
	struct stm32_usb_iface *next;
};

struct stm32_usb_ep {
	Stm32Usb *owner;

	/** Endpoint instance populated by add_endpoint, NULL if the endpoint is not used. */
	UsbEp *ep;
	struct usb_ep_desc desc;
	uint8_t num;
	uint8_t iface;

	/** Given on a completed transfer (OUT) or a finished or aborted transfer (IN). */
	SemaphoreHandle_t done;

	/** OUT: receive buffer, length of the transfer being received, the transfer is complete and not read yet,
	 *  the transfer does not fit the buffer and is dropped, the last packet was short (ends the transfer). */
	uint8_t *buf;
	volatile size_t len;
	volatile bool ready;
	volatile bool overflow;
	volatile bool short_rx;

	/** IN: transfer being sent, position of the packet in flight and its length, a terminating zero length
	 *  packet is still to be sent, a transfer is in progress and its result. */
	const uint8_t *tx_buf;
	size_t tx_len;
	size_t tx_pos;
	size_t tx_chunk;
	volatile bool tx_zlp;
	volatile bool tx_busy;
	volatile usb_device_ret_t tx_ret;
};

struct stm32_usb {
	struct stm32_usb_conf conf;

	/** Generic USB device interface implemented by the driver. */
	UsbDevice device;

	/** Interfaces in the order of their numbers, and their count. */
	struct stm32_usb_iface *ifaces;
	uint8_t iface_count;

	/** Endpoints indexed by their number, index 0 is the control endpoint. */
	struct stm32_usb_ep in[STM32_USB_EP_COUNT];
	struct stm32_usb_ep out[STM32_USB_EP_COUNT];

	/** Last SETUP packet received and the buffer of the control data stage, sized at start. */
	uint32_t setup[2];
	uint8_t *ep0_buf;

	/** Selected configuration value, 0 if not configured. */
	volatile uint8_t config;

	/** Endpoints with a completed transfer to notify, OUT in bits 0..15, IN in bits 16..31. */
	volatile uint32_t pending;

	usb_device_event_cb event_cb;
	void *event_cb_ctx;

	bool started;
	TaskHandle_t task;
};


/**
 * @brief Initialize the driver
 *
 * @param self Preallocated instance
 * @param conf Driver configuration, the structure is copied
 */
stm32_usb_ret_t stm32_usb_init(Stm32Usb *self, const struct stm32_usb_conf *conf);

/**
 * @brief Disconnect from the bus and power the transceiver down
 *
 * The same as the UsbDevice stop method, available to the port for the power transitions.
 */
stm32_usb_ret_t stm32_usb_stop(Stm32Usb *self);

/**
 * @brief OTG FS interrupt handler, called by the port from the peripheral interrupt vector
 */
void stm32_usb_irq_handler(Stm32Usb *self);
