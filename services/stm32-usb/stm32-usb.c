/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * STM32 USB OTG FS device controller driver
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <main.h>

#include <interfaces/usb-device.h>
#include <interfaces/notify.h>

#if defined(STM32U5)
	#include <stm32u5xx.h>
#else
	#error "stm32-usb service is not compatible with this MCU family"
#endif

#include "stm32-usb.h"

#define MODULE_NAME "stm32-usb"

#if defined(CONFIG_SERVICE_STM32_USB_DEBUG)
	#define STM32_USB_DEBUG(...) u_log(system_log, LOG_TYPE_DEBUG, __VA_ARGS__)
#else
	#define STM32_USB_DEBUG(...) ((void)0)
#endif

#define STM32_USB_EP0_MPS 64
#define STM32_USB_FIFO_WORDS 320
#define STM32_USB_RX_FIFO_WORDS 128
#define STM32_USB_TX_FIFO_MIN_WORDS 16
#define STM32_USB_WAIT_LOOPS 100000
#define STM32_USB_STACK_SIZE (configMINIMAL_STACK_SIZE + 256)

/* Longest string descriptor (the bLength field is 8 bit, 2 header bytes + UTF-16 characters). */
#define STM32_USB_STRING_MAX_CHARS 126

/* Fixed string descriptor indices, the interface names follow. */
#define STM32_USB_STR_MANUFACTURER 1
#define STM32_USB_STR_PRODUCT 2
#define STM32_USB_STR_SERIAL 3
#define STM32_USB_STR_IFACE 4

/* Task notification bits. */
#define STM32_USB_EV_SETUP 0x01
#define STM32_USB_EV_RESET 0x02
#define STM32_USB_EV_SUSPEND 0x04
#define STM32_USB_EV_RESUME 0x08
#define STM32_USB_EV_EP 0x10
#define STM32_USB_EV_STOPPED 0x20

/* Receive status packet types (GRXSTSP PKTSTS). */
#define STM32_USB_PKTSTS_OUT_DATA 2
#define STM32_USB_PKTSTS_OUT_DONE 3
#define STM32_USB_PKTSTS_SETUP_DONE 4
#define STM32_USB_PKTSTS_SETUP_DATA 6

/* Standard requests. */
#define USB_REQ_GET_STATUS 0
#define USB_REQ_CLEAR_FEATURE 1
#define USB_REQ_SET_FEATURE 3
#define USB_REQ_SET_ADDRESS 5
#define USB_REQ_GET_DESCRIPTOR 6
#define USB_REQ_GET_CONFIGURATION 8
#define USB_REQ_SET_CONFIGURATION 9
#define USB_REQ_GET_INTERFACE 10
#define USB_REQ_SET_INTERFACE 11

#define USB_REQ_TYPE_MASK 0x60
#define USB_REQ_RECIPIENT_MASK 0x1f
#define USB_REQ_RECIPIENT_DEVICE 0
#define USB_REQ_RECIPIENT_INTERFACE 1
#define USB_REQ_RECIPIENT_ENDPOINT 2

#define USB_FEATURE_ENDPOINT_HALT 0
#define USB_FEATURE_DEVICE_REMOTE_WAKEUP 1

#define USB_DESC_DEVICE 1
#define USB_DESC_CONFIGURATION 2
#define USB_DESC_STRING 3
#define USB_DESC_INTERFACE 4
#define USB_DESC_ENDPOINT 5

#define USB_DESC_DEVICE_LEN 18
#define USB_DESC_CONFIGURATION_LEN 9
#define USB_DESC_INTERFACE_LEN 9
#define USB_DESC_ENDPOINT_LEN 7

/* Register blocks of the core. */
#define GLB(s) ((USB_OTG_GlobalTypeDef *)(s)->conf.mmio_base)
#define DEV(s) ((USB_OTG_DeviceTypeDef *)((uintptr_t)(s)->conf.mmio_base + USB_OTG_DEVICE_BASE))
#define IN_EP(s, n) ((USB_OTG_INEndpointTypeDef *)((uintptr_t)(s)->conf.mmio_base + USB_OTG_IN_ENDPOINT_BASE + \
                     (n) * USB_OTG_EP_REG_SIZE))
#define OUT_EP(s, n) ((USB_OTG_OUTEndpointTypeDef *)((uintptr_t)(s)->conf.mmio_base + USB_OTG_OUT_ENDPOINT_BASE + \
                      (n) * USB_OTG_EP_REG_SIZE))
#define FIFO(s, n) (*(volatile uint32_t *)((uintptr_t)(s)->conf.mmio_base + USB_OTG_FIFO_BASE + \
                                           (n) * USB_OTG_FIFO_SIZE))
#define PCGCCTL(s) (*(volatile uint32_t *)((uintptr_t)(s)->conf.mmio_base + USB_OTG_PCGCCTL_BASE))

/* EP0 OUT transfer size: SETUP packet count (DOEPTSIZ0 bits 29..30), one packet of the full size. */
#define STM32_USB_DOEPTSIZ0 ((3UL << USB_OTG_DOEPTSIZ_RXDPID_Pos) | (1UL << USB_OTG_DOEPTSIZ_PKTCNT_Pos) | \
                             STM32_USB_EP0_MPS)


/**********************************************************************************************************************
 * Low level helpers
 **********************************************************************************************************************/

/* Busy wait until the masked register value matches. Bounded, returns false on a timeout (eg. the core is not
 * clocked). */
static bool wait_reg(volatile uint32_t *reg, uint32_t mask, uint32_t value) {
	for (uint32_t i = 0; i < STM32_USB_WAIT_LOOPS; i++) {
		if ((*reg & mask) == value) {
			return true;
		}
	}
	return false;
}


/* USB turnaround time for the current AHB clock (RM0456, OTG_GUSBCFG TRDT table). */
static uint32_t turnaround_time(uint32_t hclk) {
	static const uint32_t min_hclk[] = {
		32000000, 27500000, 24000000, 21800000, 20000000, 18500000, 17200000, 16000000, 15000000,
	};
	for (uint32_t i = 0; i < sizeof(min_hclk) / sizeof(min_hclk[0]); i++) {
		if (hclk >= min_hclk[i]) {
			return 6 + i;
		}
	}
	return 0xf;
}


/* Pop @p len bytes from the shared receive FIFO, NULL @p dst discards them. */
static void fifo_read(Stm32Usb *self, uint8_t *dst, size_t len) {
	for (size_t pos = 0; pos < len; pos += 4) {
		uint32_t w = FIFO(self, 0);
		if (dst != NULL) {
			size_t n = len - pos;
			if (n > 4) {
				n = 4;
			}
			memcpy(&dst[pos], &w, n);
		}
	}
}


static void fifo_write(Stm32Usb *self, uint8_t n, const uint8_t *src, size_t len) {
	for (size_t pos = 0; pos < len; pos += 4) {
		uint32_t w = 0;
		size_t c = len - pos;
		if (c > 4) {
			c = 4;
		}
		memcpy(&w, &src[pos], c);
		FIFO(self, n) = w;
	}
}


static void flush_tx_fifo(Stm32Usb *self, uint32_t fifo) {
	wait_reg(&GLB(self)->GRSTCTL, USB_OTG_GRSTCTL_AHBIDL, USB_OTG_GRSTCTL_AHBIDL);
	GLB(self)->GRSTCTL = (fifo << USB_OTG_GRSTCTL_TXFNUM_Pos) | USB_OTG_GRSTCTL_TXFFLSH;
	wait_reg(&GLB(self)->GRSTCTL, USB_OTG_GRSTCTL_TXFFLSH, 0);
}


static void flush_fifos(Stm32Usb *self) {
	/* TX FIFO number 0x10 flushes all of them. */
	flush_tx_fifo(self, 0x10);
	GLB(self)->GRSTCTL = USB_OTG_GRSTCTL_RXFFLSH;
	wait_reg(&GLB(self)->GRSTCTL, USB_OTG_GRSTCTL_RXFFLSH, 0);
}


static void give(SemaphoreHandle_t sem, BaseType_t *woken) {
	if (woken != NULL) {
		xSemaphoreGiveFromISR(sem, woken);
	} else {
		xSemaphoreGive(sem);
	}
}


/**********************************************************************************************************************
 * Endpoint transfers
 **********************************************************************************************************************/

/* Arm an OUT endpoint for a single packet. */
static void out_arm(Stm32Usb *self, uint8_t n) {
	if (n == 0) {
		OUT_EP(self, 0)->DOEPTSIZ = STM32_USB_DOEPTSIZ0;
	} else {
		OUT_EP(self, n)->DOEPTSIZ = (1UL << USB_OTG_DOEPTSIZ_PKTCNT_Pos) | self->out[n].desc.mps;
	}
	OUT_EP(self, n)->DOEPCTL |= USB_OTG_DOEPCTL_EPENA | USB_OTG_DOEPCTL_CNAK;
}


/* Load the next packet of the IN transfer to the endpoint FIFO. A packet is loaded only after the previous one
 * was sent, so the FIFO always has room for it. */
static void tx_load(Stm32Usb *self, uint8_t n) {
	struct stm32_usb_ep *e = &self->in[n];

	size_t chunk = e->tx_len - e->tx_pos;
	if (chunk > e->desc.mps) {
		chunk = e->desc.mps;
	}
	if (chunk == 0) {
		/* The terminating zero length packet. */
		e->tx_zlp = false;
	}
	e->tx_chunk = chunk;

	uint32_t tsiz = (1UL << USB_OTG_DIEPTSIZ_PKTCNT_Pos) | chunk;
	if (n > 0) {
		tsiz |= 1UL << USB_OTG_DIEPTSIZ_MCNT_Pos;
	}
	IN_EP(self, n)->DIEPTSIZ = tsiz;
	IN_EP(self, n)->DIEPCTL |= USB_OTG_DIEPCTL_EPENA | USB_OTG_DIEPCTL_CNAK;
	fifo_write(self, n, &e->tx_buf[e->tx_pos], chunk);
}


/* Start an IN transfer. Called with the interrupt masked. */
static void tx_start(Stm32Usb *self, uint8_t n, const uint8_t *buf, size_t len, bool zlp) {
	struct stm32_usb_ep *e = &self->in[n];

	e->tx_buf = buf;
	e->tx_len = len;
	e->tx_pos = 0;
	e->tx_zlp = zlp && len > 0;
	e->tx_ret = USB_DEVICE_RET_OK;
	e->tx_busy = true;
	tx_load(self, n);
}


/* Abort an IN transfer in progress: stop the endpoint, drop the FIFO content. Called with the interrupt masked
 * or from the interrupt handler. */
static void tx_abort(Stm32Usb *self, uint8_t n) {
	if (IN_EP(self, n)->DIEPCTL & USB_OTG_DIEPCTL_EPENA) {
		IN_EP(self, n)->DIEPCTL |= USB_OTG_DIEPCTL_SNAK;
		wait_reg(&IN_EP(self, n)->DIEPINT, USB_OTG_DIEPINT_INEPNE, USB_OTG_DIEPINT_INEPNE);
		IN_EP(self, n)->DIEPCTL |= USB_OTG_DIEPCTL_EPDIS;
		wait_reg(&IN_EP(self, n)->DIEPINT, USB_OTG_DIEPINT_EPDISD, USB_OTG_DIEPINT_EPDISD);
	}
	flush_tx_fifo(self, n);
	IN_EP(self, n)->DIEPTSIZ = 0;
	IN_EP(self, n)->DIEPINT = UINT32_MAX;
	self->in[n].tx_busy = false;
}


/* The packet in flight was sent: load the next one or finish the transfer. */
static void tx_next(Stm32Usb *self, uint8_t n, BaseType_t *woken) {
	struct stm32_usb_ep *e = &self->in[n];

	if (!e->tx_busy) {
		return;
	}
	e->tx_pos += e->tx_chunk;
	if (e->tx_pos < e->tx_len || e->tx_zlp) {
		tx_load(self, n);
		return;
	}
	e->tx_busy = false;
	if (n > 0) {
		self->pending |= 1UL << (16 + n);
		give(e->done, woken);
	}
}


/* A data packet was received on an OUT endpoint. Packets of a transfer not fitting the buffer are dropped. */
static void rx_packet(Stm32Usb *self, uint8_t n, size_t bcnt) {
	struct stm32_usb_ep *e = &self->out[n];

	if (n == 0 || e->ep == NULL) {
		/* The control endpoint data stage is not supported, only the status stage is expected. */
		fifo_read(self, NULL, bcnt);
		return;
	}
	if (e->overflow || e->len + bcnt > e->desc.buf_size) {
		fifo_read(self, NULL, bcnt);
		e->overflow = true;
	} else {
		fifo_read(self, &e->buf[e->len], bcnt);
		e->len += bcnt;
	}
	e->short_rx = bcnt < e->desc.mps;
}


/* The single packet transfer of an OUT endpoint finished. A short packet ends the USB transfer, which is then
 * handed to the function and the endpoint NAKs until it is read. Otherwise the next packet is received. */
static void rx_done(Stm32Usb *self, uint8_t n, BaseType_t *woken) {
	struct stm32_usb_ep *e = &self->out[n];

	if (n == 0) {
		out_arm(self, 0);
		return;
	}
	if (e->ep == NULL || self->config == 0) {
		return;
	}
	if (e->short_rx) {
		if (e->overflow) {
			e->len = 0;
			e->overflow = false;
		} else {
			e->ready = true;
			self->pending |= 1UL << n;
			give(e->done, woken);
			return;
		}
	}
	out_arm(self, n);
}


/**********************************************************************************************************************
 * Endpoint activation
 **********************************************************************************************************************/

static uint32_t ep_type_bits(enum usb_ep_type type) {
	return (type == USB_EP_TYPE_INTERRUPT) ? 3 : 2;
}


/* Activate the data endpoints after the configuration is selected. Called with the interrupt masked. */
static void eps_activate(Stm32Usb *self) {
	for (uint8_t n = 1; n < STM32_USB_EP_COUNT; n++) {
		if (self->in[n].ep != NULL) {
			IN_EP(self, n)->DIEPINT = UINT32_MAX;
			IN_EP(self, n)->DIEPCTL = USB_OTG_DIEPCTL_USBAEP | USB_OTG_DIEPCTL_SD0PID_SEVNFRM | USB_OTG_DIEPCTL_SNAK |
			                          (ep_type_bits(self->in[n].desc.type) << USB_OTG_DIEPCTL_EPTYP_Pos) |
			                          ((uint32_t)n << USB_OTG_DIEPCTL_TXFNUM_Pos) | self->in[n].desc.mps;
		}
		if (self->out[n].ep != NULL) {
			self->out[n].len = 0;
			self->out[n].ready = false;
			self->out[n].overflow = false;
			OUT_EP(self, n)->DOEPINT = UINT32_MAX;
			OUT_EP(self, n)->DOEPCTL = USB_OTG_DOEPCTL_USBAEP | USB_OTG_DOEPCTL_SD0PID_SEVNFRM | USB_OTG_DOEPCTL_SNAK |
			                           (ep_type_bits(self->out[n].desc.type) << USB_OTG_DOEPCTL_EPTYP_Pos) |
			                           self->out[n].desc.mps;
			out_arm(self, n);
		}
	}
}


/* Deactivate the data endpoints, abort the IN transfers and wake up all blocked callers. Called with the
 * interrupt masked (@p woken NULL) or from the interrupt handler. */
static void eps_deactivate(Stm32Usb *self, BaseType_t *woken) {
	for (uint8_t n = 1; n < STM32_USB_EP_COUNT; n++) {
		if (self->in[n].ep != NULL) {
			if (self->in[n].tx_busy) {
				tx_abort(self, n);
				self->in[n].tx_ret = USB_DEVICE_RET_NOT_CONFIGURED;
				give(self->in[n].done, woken);
			}
			IN_EP(self, n)->DIEPCTL &= ~USB_OTG_DIEPCTL_USBAEP;
		}
		if (self->out[n].ep != NULL) {
			if (OUT_EP(self, n)->DOEPCTL & USB_OTG_DOEPCTL_EPENA) {
				OUT_EP(self, n)->DOEPCTL |= USB_OTG_DOEPCTL_SNAK | USB_OTG_DOEPCTL_EPDIS;
			}
			OUT_EP(self, n)->DOEPCTL &= ~USB_OTG_DOEPCTL_USBAEP;
			self->out[n].len = 0;
			self->out[n].ready = false;
			self->out[n].overflow = false;
			give(self->out[n].done, woken);
		}
	}
	flush_fifos(self);
	self->config = 0;
}


/* Bus reset: back to the default address with only the control endpoint active. */
static void bus_reset(Stm32Usb *self, BaseType_t *woken) {
	eps_deactivate(self, woken);
	if (self->in[0].tx_busy) {
		tx_abort(self, 0);
	}
	DEV(self)->DCFG &= ~USB_OTG_DCFG_DAD;
	DEV(self)->DAINTMSK = ((1UL << STM32_USB_EP_COUNT) - 1) | (1UL << 16);

	/* Full speed control endpoint, 64 byte packets (MPSIZ 0). */
	IN_EP(self, 0)->DIEPCTL = USB_OTG_DIEPCTL_SNAK;
	OUT_EP(self, 0)->DOEPCTL = 0;
	out_arm(self, 0);
}


/**********************************************************************************************************************
 * Interrupt handler
 **********************************************************************************************************************/

static void rx_pop(Stm32Usb *self, BaseType_t *woken) {
	uint32_t st = GLB(self)->GRXSTSP;
	uint8_t n = st & USB_OTG_GRXSTSP_EPNUM_CHNUM;
	size_t bcnt = (st & USB_OTG_GRXSTSP_BCNT) >> USB_OTG_GRXSTSP_BCNT_Pos;

	switch ((st & USB_OTG_GRXSTSP_PKTSTS) >> USB_OTG_GRXSTSP_PKTSTS_Pos) {
		case STM32_USB_PKTSTS_OUT_DATA:
			rx_packet(self, n, bcnt);
			break;
		case STM32_USB_PKTSTS_OUT_DONE:
			rx_done(self, n, woken);
			break;
		case STM32_USB_PKTSTS_SETUP_DATA:
			/* A new control transfer overrides the one in progress. */
			if (self->in[0].tx_busy) {
				tx_abort(self, 0);
			}
			fifo_read(self, (uint8_t *)self->setup, (bcnt < sizeof(self->setup)) ? bcnt : sizeof(self->setup));
			if (bcnt > sizeof(self->setup)) {
				fifo_read(self, NULL, bcnt - sizeof(self->setup));
			}
			break;
		case STM32_USB_PKTSTS_SETUP_DONE:
			/* The setup stage is finished by the STUP interrupt, which follows this entry. */
			break;
		default:
			fifo_read(self, NULL, bcnt);
			break;
	}
}


void stm32_usb_irq_handler(Stm32Usb *self) {
	BaseType_t woken = pdFALSE;
	uint32_t ev = 0;
	uint32_t st = GLB(self)->GINTSTS & GLB(self)->GINTMSK;

	if (st & USB_OTG_GINTSTS_USBRST) {
		GLB(self)->GINTSTS = USB_OTG_GINTSTS_USBRST;
		bus_reset(self, &woken);
		ev |= STM32_USB_EV_RESET;
	}
	if (st & USB_OTG_GINTSTS_ENUMDNE) {
		GLB(self)->GINTSTS = USB_OTG_GINTSTS_ENUMDNE;
	}
	while (GLB(self)->GINTSTS & USB_OTG_GINTSTS_RXFLVL) {
		rx_pop(self, &woken);
	}
	if (st & USB_OTG_GINTSTS_OEPINT) {
		uint32_t epint = OUT_EP(self, 0)->DOEPINT;
		OUT_EP(self, 0)->DOEPINT = epint;
		if (epint & USB_OTG_DOEPINT_STUP) {
			/* The core NAKs both directions of the control endpoint once the setup stage is done, the endpoint
			 * must be armed (and the NAK cleared) only now, otherwise the status stage OUT packet is NAKed. */
			out_arm(self, 0);
			ev |= STM32_USB_EV_SETUP;
		}
	}
	if (st & USB_OTG_GINTSTS_IEPINT) {
		uint32_t daint = DEV(self)->DAINT & DEV(self)->DAINTMSK & 0xffff;
		for (uint8_t n = 0; n < STM32_USB_EP_COUNT; n++) {
			if (!(daint & (1UL << n))) {
				continue;
			}
			uint32_t epint = IN_EP(self, n)->DIEPINT;
			IN_EP(self, n)->DIEPINT = epint;
			if (epint & USB_OTG_DIEPINT_XFRC) {
				tx_next(self, n, &woken);
			}
		}
	}
	if (st & USB_OTG_GINTSTS_USBSUSP) {
		GLB(self)->GINTSTS = USB_OTG_GINTSTS_USBSUSP;
		ev |= STM32_USB_EV_SUSPEND;
	}
	if (st & USB_OTG_GINTSTS_WKUPINT) {
		GLB(self)->GINTSTS = USB_OTG_GINTSTS_WKUPINT;
		ev |= STM32_USB_EV_RESUME;
	}
	if (self->pending != 0) {
		ev |= STM32_USB_EV_EP;
	}

	if (ev != 0 && self->task != NULL) {
		xTaskNotifyFromISR(self->task, ev, eSetBits, &woken);
	}
	portYIELD_FROM_ISR(woken);
}


/**********************************************************************************************************************
 * Descriptors
 **********************************************************************************************************************/

static void put16(uint8_t *b, uint16_t v) {
	b[0] = v & 0xff;
	b[1] = v >> 8;
}


static size_t desc_device(Stm32Usb *self, uint8_t *b) {
	b[0] = USB_DESC_DEVICE_LEN;
	b[1] = USB_DESC_DEVICE;
	put16(&b[2], 0x0200);
	/* Class defined per interface. */
	b[4] = 0;
	b[5] = 0;
	b[6] = 0;
	b[7] = STM32_USB_EP0_MPS;
	put16(&b[8], self->conf.vid);
	put16(&b[10], self->conf.pid);
	put16(&b[12], self->conf.bcd_device);
	b[14] = (self->conf.manufacturer != NULL) ? STM32_USB_STR_MANUFACTURER : 0;
	b[15] = (self->conf.product != NULL) ? STM32_USB_STR_PRODUCT : 0;
	b[16] = (self->conf.serial != NULL) ? STM32_USB_STR_SERIAL : 0;
	b[17] = 1;
	return USB_DESC_DEVICE_LEN;
}


static size_t desc_endpoint(struct stm32_usb_ep *e, uint8_t *b) {
	if (b != NULL) {
		b[0] = USB_DESC_ENDPOINT_LEN;
		b[1] = USB_DESC_ENDPOINT;
		b[2] = e->num | ((e->desc.dir == USB_EP_DIR_IN) ? 0x80 : 0x00);
		b[3] = (e->desc.type == USB_EP_TYPE_INTERRUPT) ? 3 : 2;
		put16(&b[4], e->desc.mps);
		b[6] = (e->desc.type == USB_EP_TYPE_INTERRUPT) ? e->desc.interval : 0;
	}
	return USB_DESC_ENDPOINT_LEN;
}


/* Build the configuration descriptor with all interfaces and endpoints. NULL @p b only computes the length. */
static size_t desc_config(Stm32Usb *self, uint8_t *b) {
	size_t pos = USB_DESC_CONFIGURATION_LEN;

	for (struct stm32_usb_iface *i = self->ifaces; i != NULL; i = i->next) {
		uint8_t *ib = (b != NULL) ? &b[pos] : NULL;
		pos += USB_DESC_INTERFACE_LEN;
		uint8_t eps = 0;
		for (uint8_t n = 1; n < STM32_USB_EP_COUNT; n++) {
			if (self->out[n].ep != NULL && self->out[n].iface == i->num) {
				pos += desc_endpoint(&self->out[n], (b != NULL) ? &b[pos] : NULL);
				eps++;
			}
			if (self->in[n].ep != NULL && self->in[n].iface == i->num) {
				pos += desc_endpoint(&self->in[n], (b != NULL) ? &b[pos] : NULL);
				eps++;
			}
		}
		if (ib != NULL) {
			ib[0] = USB_DESC_INTERFACE_LEN;
			ib[1] = USB_DESC_INTERFACE;
			ib[2] = i->num;
			ib[3] = 0;
			ib[4] = eps;
			ib[5] = i->desc.class;
			ib[6] = i->desc.subclass;
			ib[7] = i->desc.protocol;
			ib[8] = (i->desc.name != NULL) ? STM32_USB_STR_IFACE + i->num : 0;
		}
	}

	if (b != NULL) {
		b[0] = USB_DESC_CONFIGURATION_LEN;
		b[1] = USB_DESC_CONFIGURATION;
		put16(&b[2], pos);
		b[4] = self->iface_count;
		b[5] = 1;
		b[6] = 0;
		b[7] = 0x80 | (self->conf.self_powered ? 0x40 : 0x00);
		b[8] = self->conf.max_power_ma / 2;
	}
	return pos;
}


/* String of the given descriptor index, NULL if there is none. */
static const char *string_get(Stm32Usb *self, uint8_t index) {
	switch (index) {
		case STM32_USB_STR_MANUFACTURER:
			return self->conf.manufacturer;
		case STM32_USB_STR_PRODUCT:
			return self->conf.product;
		case STM32_USB_STR_SERIAL:
			return self->conf.serial;
		default:
			break;
	}
	for (struct stm32_usb_iface *i = self->ifaces; i != NULL; i = i->next) {
		if (STM32_USB_STR_IFACE + i->num == index) {
			return i->desc.name;
		}
	}
	return NULL;
}


static size_t string_chars(const char *s) {
	size_t len = strlen(s);
	if (len > STM32_USB_STRING_MAX_CHARS) {
		len = STM32_USB_STRING_MAX_CHARS;
	}
	return len;
}


/* Build a string descriptor, ASCII expanded to UTF-16LE. Index 0 is the list of languages (US English only). */
static size_t desc_string(Stm32Usb *self, uint8_t index, uint8_t *b) {
	if (index == 0) {
		b[0] = 4;
		b[1] = USB_DESC_STRING;
		put16(&b[2], 0x0409);
		return 4;
	}
	const char *s = string_get(self, index);
	if (s == NULL) {
		return 0;
	}
	size_t len = string_chars(s);
	b[0] = 2 + 2 * len;
	b[1] = USB_DESC_STRING;
	for (size_t i = 0; i < len; i++) {
		b[2 + 2 * i] = (uint8_t)s[i];
		b[3 + 2 * i] = 0;
	}
	return 2 + 2 * len;
}


/* Size of the control data stage buffer: the longest descriptor. */
static size_t ep0_buf_size(Stm32Usb *self) {
	size_t size = desc_config(self, NULL);
	if (size < USB_DESC_DEVICE_LEN) {
		size = USB_DESC_DEVICE_LEN;
	}
	for (uint8_t index = STM32_USB_STR_MANUFACTURER; index < STM32_USB_STR_IFACE + self->iface_count; index++) {
		const char *s = string_get(self, index);
		if (s != NULL && 2 + 2 * string_chars(s) > size) {
			size = 2 + 2 * string_chars(s);
		}
	}
	return size;
}


/**********************************************************************************************************************
 * Control endpoint
 **********************************************************************************************************************/

static void ep0_send(Stm32Usb *self, size_t len, uint16_t wlength) {
	if (len > wlength) {
		len = wlength;
	}
	/* A data stage shorter than requested ending with a full packet is terminated by a zero length packet. */
	bool zlp = len < wlength && (len % STM32_USB_EP0_MPS) == 0;
	taskENTER_CRITICAL();
	tx_start(self, 0, self->ep0_buf, len, zlp);
	taskEXIT_CRITICAL();
}


static void ep0_status(Stm32Usb *self) {
	taskENTER_CRITICAL();
	tx_start(self, 0, NULL, 0, false);
	taskEXIT_CRITICAL();
}


/* Refuse the request. The core clears the stall on the next SETUP packet. */
static void ep0_stall(Stm32Usb *self) {
	IN_EP(self, 0)->DIEPCTL |= USB_OTG_DIEPCTL_STALL;
	OUT_EP(self, 0)->DOEPCTL |= USB_OTG_DOEPCTL_STALL;
}


/* Data endpoint addressed by a request, NULL if there is no such endpoint. */
static struct stm32_usb_ep *ep_by_addr(Stm32Usb *self, uint16_t addr) {
	uint8_t n = addr & 0x0f;
	if (n == 0 || n >= STM32_USB_EP_COUNT) {
		return NULL;
	}
	struct stm32_usb_ep *e = (addr & 0x80) ? &self->in[n] : &self->out[n];
	return (e->ep != NULL) ? e : NULL;
}


static bool ep_halted(Stm32Usb *self, struct stm32_usb_ep *e) {
	if (e->desc.dir == USB_EP_DIR_IN) {
		return IN_EP(self, e->num)->DIEPCTL & USB_OTG_DIEPCTL_STALL;
	}
	return OUT_EP(self, e->num)->DOEPCTL & USB_OTG_DOEPCTL_STALL;
}


static void ep_halt(Stm32Usb *self, struct stm32_usb_ep *e, bool halt) {
	taskENTER_CRITICAL();
	if (e->desc.dir == USB_EP_DIR_IN) {
		if (halt) {
			IN_EP(self, e->num)->DIEPCTL |= USB_OTG_DIEPCTL_STALL;
		} else {
			IN_EP(self, e->num)->DIEPCTL &= ~USB_OTG_DIEPCTL_STALL;
			IN_EP(self, e->num)->DIEPCTL |= USB_OTG_DIEPCTL_SD0PID_SEVNFRM;
		}
	} else {
		if (halt) {
			OUT_EP(self, e->num)->DOEPCTL |= USB_OTG_DOEPCTL_STALL;
		} else {
			OUT_EP(self, e->num)->DOEPCTL &= ~USB_OTG_DOEPCTL_STALL;
			OUT_EP(self, e->num)->DOEPCTL |= USB_OTG_DOEPCTL_SD0PID_SEVNFRM;
		}
	}
	taskEXIT_CRITICAL();
}


static void emit(Stm32Usb *self, enum usb_device_event_type type) {
	if (self->event_cb != NULL) {
		const struct usb_device_event event = {.type = type};
		self->event_cb(self->event_cb_ctx, &event);
	}
}


static void set_configuration(Stm32Usb *self, uint8_t value) {
	bool was_configured = self->config != 0;

	taskENTER_CRITICAL();
	if (was_configured) {
		eps_deactivate(self, NULL);
	}
	if (value != 0) {
		eps_activate(self);
		self->config = value;
	}
	taskEXIT_CRITICAL();

	ep0_status(self);
	if (value != 0) {
		emit(self, USB_DEVICE_EVENT_CONFIGURED);
	} else if (was_configured) {
		emit(self, USB_DEVICE_EVENT_DECONFIGURED);
	}
}


static void get_descriptor(Stm32Usb *self, uint16_t wvalue, uint16_t wlength) {
	size_t len = 0;
	switch (wvalue >> 8) {
		case USB_DESC_DEVICE:
			len = desc_device(self, self->ep0_buf);
			break;
		case USB_DESC_CONFIGURATION:
			len = desc_config(self, self->ep0_buf);
			break;
		case USB_DESC_STRING:
			len = desc_string(self, wvalue & 0xff, self->ep0_buf);
			break;
		default:
			/* Including the device qualifier, a full speed only device must stall it. */
			break;
	}
	if (len == 0) {
		ep0_stall(self);
		return;
	}
	ep0_send(self, len, wlength);
}


/* Process a standard request. Class and vendor requests and requests with an OUT data stage are refused. */
static void process_setup(Stm32Usb *self) {
	uint8_t req[8];
	taskENTER_CRITICAL();
	memcpy(req, self->setup, sizeof(req));
	taskEXIT_CRITICAL();

	uint8_t type = req[0];
	uint8_t request = req[1];
	uint16_t wvalue = req[2] | (req[3] << 8);
	uint16_t windex = req[4] | (req[5] << 8);
	uint16_t wlength = req[6] | (req[7] << 8);
	uint8_t recipient = type & USB_REQ_RECIPIENT_MASK;

	STM32_USB_DEBUG(U_LOG_MODULE_PREFIX("setup %02x %02x %04x %04x %04x"), type, request, wvalue, windex, wlength);

	if ((type & USB_REQ_TYPE_MASK) != 0 || (!(type & 0x80) && wlength > 0)) {
		ep0_stall(self);
		return;
	}

	switch (request) {
		case USB_REQ_GET_STATUS: {
			self->ep0_buf[0] = 0;
			self->ep0_buf[1] = 0;
			if (recipient == USB_REQ_RECIPIENT_DEVICE) {
				self->ep0_buf[0] = self->conf.self_powered ? 1 : 0;
			} else if (recipient == USB_REQ_RECIPIENT_ENDPOINT) {
				struct stm32_usb_ep *e = ep_by_addr(self, windex);
				if (e != NULL) {
					self->ep0_buf[0] = ep_halted(self, e) ? 1 : 0;
				} else if ((windex & 0x0f) != 0) {
					ep0_stall(self);
					return;
				}
			}
			ep0_send(self, 2, wlength);
			return;
		}
		case USB_REQ_CLEAR_FEATURE:
		case USB_REQ_SET_FEATURE: {
			if (recipient == USB_REQ_RECIPIENT_ENDPOINT && wvalue == USB_FEATURE_ENDPOINT_HALT) {
				struct stm32_usb_ep *e = ep_by_addr(self, windex);
				if (e != NULL) {
					ep_halt(self, e, request == USB_REQ_SET_FEATURE);
				}
				ep0_status(self);
				return;
			}
			if (recipient == USB_REQ_RECIPIENT_DEVICE && wvalue == USB_FEATURE_DEVICE_REMOTE_WAKEUP) {
				ep0_status(self);
				return;
			}
			break;
		}
		case USB_REQ_SET_ADDRESS:
			/* The core needs the new address before the status stage. */
			DEV(self)->DCFG = (DEV(self)->DCFG & ~USB_OTG_DCFG_DAD) |
			                  (((uint32_t)wvalue << USB_OTG_DCFG_DAD_Pos) & USB_OTG_DCFG_DAD);
			ep0_status(self);
			return;
		case USB_REQ_GET_DESCRIPTOR:
			get_descriptor(self, wvalue, wlength);
			return;
		case USB_REQ_GET_CONFIGURATION:
			self->ep0_buf[0] = self->config;
			ep0_send(self, 1, wlength);
			return;
		case USB_REQ_SET_CONFIGURATION:
			if (wvalue <= 1) {
				set_configuration(self, wvalue);
				return;
			}
			break;
		case USB_REQ_GET_INTERFACE:
			if (self->config != 0 && windex < self->iface_count) {
				self->ep0_buf[0] = 0;
				ep0_send(self, 1, wlength);
				return;
			}
			break;
		case USB_REQ_SET_INTERFACE:
			if (self->config != 0 && windex < self->iface_count && wvalue == 0) {
				ep0_status(self);
				return;
			}
			break;
		default:
			break;
	}
	ep0_stall(self);
}


/* Call the notify interfaces of the endpoints with a completed transfer. */
static void process_pending(Stm32Usb *self) {
	taskENTER_CRITICAL();
	uint32_t pending = self->pending;
	self->pending = 0;
	taskEXIT_CRITICAL();

	for (uint8_t n = 1; n < STM32_USB_EP_COUNT; n++) {
		if ((pending & (1UL << n)) && self->out[n].desc.notify != NULL) {
			self->out[n].desc.notify->vmt->notify(self->out[n].desc.notify, self->out[n].len);
		}
		if ((pending & (1UL << (16 + n))) && self->in[n].desc.notify != NULL) {
			self->in[n].desc.notify->vmt->notify(self->in[n].desc.notify, self->in[n].tx_len);
		}
	}
}


static void stm32_usb_task(void *p) {
	Stm32Usb *self = p;

	while (true) {
		uint32_t events = 0;
		xTaskNotifyWait(0, UINT32_MAX, &events, portMAX_DELAY);

		if (events & STM32_USB_EV_RESET) {
			STM32_USB_DEBUG(U_LOG_MODULE_PREFIX("bus reset"));
			emit(self, USB_DEVICE_EVENT_RESET);
		}
		if (events & STM32_USB_EV_STOPPED) {
			emit(self, USB_DEVICE_EVENT_DECONFIGURED);
		}
		if (events & STM32_USB_EV_SETUP) {
			process_setup(self);
		}
		if (events & STM32_USB_EV_SUSPEND) {
			emit(self, USB_DEVICE_EVENT_SUSPEND);
		}
		if (events & STM32_USB_EV_RESUME) {
			emit(self, USB_DEVICE_EVENT_RESUME);
		}
		if (events & STM32_USB_EV_EP) {
			process_pending(self);
		}
	}
}


/**********************************************************************************************************************
 * UsbEp interface
 **********************************************************************************************************************/

static usb_device_ret_t ep_write(UsbEp *ep, const void *buf, size_t len, uint32_t timeout_ms) {
	if (u_assert(ep != NULL) ||
	    u_assert(buf != NULL || len == 0)) {
		return USB_DEVICE_RET_NULL;
	}
	struct stm32_usb_ep *e = ep->priv;
	Stm32Usb *self = e->owner;

	if (e->desc.dir != USB_EP_DIR_IN) {
		return USB_DEVICE_RET_BAD_ARG;
	}

	taskENTER_CRITICAL();
	if (self->config == 0) {
		taskEXIT_CRITICAL();
		return USB_DEVICE_RET_NOT_CONFIGURED;
	}
	xSemaphoreTake(e->done, 0);
	tx_start(self, e->num, buf, len, (len % e->desc.mps) == 0);
	taskEXIT_CRITICAL();

	if (xSemaphoreTake(e->done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
		taskENTER_CRITICAL();
		bool aborted = e->tx_busy;
		if (aborted) {
			tx_abort(self, e->num);
		}
		taskEXIT_CRITICAL();
		/* The transfer may have finished right before the abort. */
		xSemaphoreTake(e->done, 0);
		if (aborted) {
			return USB_DEVICE_RET_TIMEOUT;
		}
	}
	return e->tx_ret;
}


static usb_device_ret_t ep_read(UsbEp *ep, void *buf, size_t size, size_t *len, uint32_t timeout_ms) {
	if (u_assert(ep != NULL) ||
	    u_assert(buf != NULL) ||
	    u_assert(len != NULL)) {
		return USB_DEVICE_RET_NULL;
	}
	struct stm32_usb_ep *e = ep->priv;
	Stm32Usb *self = e->owner;

	if (e->desc.dir != USB_EP_DIR_OUT || size < e->desc.buf_size) {
		return USB_DEVICE_RET_BAD_ARG;
	}

	if (!e->ready) {
		if (self->config == 0) {
			return USB_DEVICE_RET_NOT_CONFIGURED;
		}
		xSemaphoreTake(e->done, pdMS_TO_TICKS(timeout_ms));
		if (!e->ready) {
			return (self->config == 0) ? USB_DEVICE_RET_NOT_CONFIGURED : USB_DEVICE_RET_TIMEOUT;
		}
	}

	memcpy(buf, e->buf, e->len);
	*len = e->len;

	/* Drop the completion of the transfer just read and receive the next one. */
	xSemaphoreTake(e->done, 0);
	taskENTER_CRITICAL();
	e->len = 0;
	e->ready = false;
	if (self->config != 0) {
		out_arm(self, e->num);
	}
	taskEXIT_CRITICAL();

	return USB_DEVICE_RET_OK;
}


static const struct usb_ep_vmt stm32_usb_ep_vmt = {
	.write = ep_write,
	.read = ep_read,
};


/**********************************************************************************************************************
 * UsbIface interface
 **********************************************************************************************************************/

static usb_device_ret_t iface_add_endpoint(UsbIface *iface, const struct usb_ep_desc *desc, UsbEp *ep) {
	if (u_assert(iface != NULL) ||
	    u_assert(desc != NULL) ||
	    u_assert(ep != NULL)) {
		return USB_DEVICE_RET_NULL;
	}
	Stm32Usb *self = iface->parent->parent;
	struct stm32_usb_iface *i = iface->priv;

	if (self->started) {
		return USB_DEVICE_RET_FAILED;
	}
	if (desc->mps == 0 || desc->mps > 64 || (desc->dir == USB_EP_DIR_OUT && desc->buf_size == 0)) {
		return USB_DEVICE_RET_BAD_ARG;
	}

	struct stm32_usb_ep *eps = (desc->dir == USB_EP_DIR_IN) ? self->in : self->out;
	uint8_t n = 1;
	while (n < STM32_USB_EP_COUNT && eps[n].ep != NULL) {
		n++;
	}
	if (n == STM32_USB_EP_COUNT) {
		return USB_DEVICE_RET_NOMEM;
	}
	struct stm32_usb_ep *e = &eps[n];

	memset(e, 0, sizeof(struct stm32_usb_ep));
	memcpy(&e->desc, desc, sizeof(struct usb_ep_desc));
	e->owner = self;
	e->num = n;
	e->iface = i->num;
	e->done = xSemaphoreCreateBinary();
	if (desc->dir == USB_EP_DIR_OUT) {
		e->buf = malloc(desc->buf_size);
	}
	if (e->done == NULL || (desc->dir == USB_EP_DIR_OUT && e->buf == NULL)) {
		if (e->done != NULL) {
			vSemaphoreDelete(e->done);
		}
		free(e->buf);
		memset(e, 0, sizeof(struct stm32_usb_ep));
		return USB_DEVICE_RET_NOMEM;
	}

	ep->vmt = &stm32_usb_ep_vmt;
	ep->parent = iface;
	ep->priv = e;
	e->ep = ep;

	return USB_DEVICE_RET_OK;
}


static const struct usb_iface_vmt stm32_usb_iface_vmt = {
	.add_endpoint = iface_add_endpoint,
};


/**********************************************************************************************************************
 * UsbDevice interface
 **********************************************************************************************************************/

static usb_device_ret_t device_add_interface(UsbDevice *device, const struct usb_iface_desc *desc, UsbIface *iface) {
	if (u_assert(device != NULL) ||
	    u_assert(desc != NULL) ||
	    u_assert(iface != NULL)) {
		return USB_DEVICE_RET_NULL;
	}
	Stm32Usb *self = device->parent;

	if (self->started) {
		return USB_DEVICE_RET_FAILED;
	}
	struct stm32_usb_iface *i = malloc(sizeof(struct stm32_usb_iface));
	if (i == NULL) {
		return USB_DEVICE_RET_NOMEM;
	}
	memcpy(&i->desc, desc, sizeof(struct usb_iface_desc));
	i->num = self->iface_count++;
	i->next = NULL;

	/* Append, the interfaces are kept in the order of their numbers. */
	struct stm32_usb_iface **last = &self->ifaces;
	while (*last != NULL) {
		last = &(*last)->next;
	}
	*last = i;

	iface->vmt = &stm32_usb_iface_vmt;
	iface->parent = device;
	iface->priv = i;

	return USB_DEVICE_RET_OK;
}


static usb_device_ret_t device_set_event_handler(UsbDevice *device, usb_device_event_cb cb, void *cb_ctx) {
	if (u_assert(device != NULL)) {
		return USB_DEVICE_RET_NULL;
	}
	Stm32Usb *self = device->parent;

	self->event_cb = cb;
	self->event_cb_ctx = cb_ctx;
	return USB_DEVICE_RET_OK;
}


/* Allocate the TX FIFOs after the shared receive FIFO and the control endpoint FIFO. Returns false if the
 * endpoints do not fit the FIFO memory. */
static bool fifo_setup(Stm32Usb *self) {
	GLB(self)->GRXFSIZ = STM32_USB_RX_FIFO_WORDS;
	GLB(self)->DIEPTXF0_HNPTXFSIZ = ((uint32_t)(STM32_USB_EP0_MPS / 4) << 16) | STM32_USB_RX_FIFO_WORDS;
	uint32_t addr = STM32_USB_RX_FIFO_WORDS + STM32_USB_EP0_MPS / 4;

	for (uint8_t n = 1; n < STM32_USB_EP_COUNT; n++) {
		uint32_t words = 0;
		if (self->in[n].ep != NULL) {
			words = self->in[n].desc.mps / 4;
			if (words < STM32_USB_TX_FIFO_MIN_WORDS) {
				words = STM32_USB_TX_FIFO_MIN_WORDS;
			}
		}
		GLB(self)->DIEPTXF[n - 1] = (words << 16) | addr;
		addr += words;
	}
	return addr <= STM32_USB_FIFO_WORDS;
}


static usb_device_ret_t device_start(UsbDevice *device) {
	if (u_assert(device != NULL)) {
		return USB_DEVICE_RET_NULL;
	}
	Stm32Usb *self = device->parent;

	if (self->started) {
		return USB_DEVICE_RET_OK;
	}

	if (self->ep0_buf == NULL) {
		self->ep0_buf = malloc(ep0_buf_size(self));
		if (self->ep0_buf == NULL) {
			u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot allocate the control buffer"));
			return USB_DEVICE_RET_NOMEM;
		}
	}
	if (self->task == NULL) {
		xTaskCreate(stm32_usb_task, "usb", STM32_USB_STACK_SIZE, (void *)self, 2, &self->task);
		if (self->task == NULL) {
			u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start the task"));
			return USB_DEVICE_RET_NOMEM;
		}
	}

	/* Power the transceiver up and reset the core. */
	GLB(self)->GAHBCFG = 0;
	GLB(self)->GCCFG |= USB_OTG_GCCFG_PWRDWN;
	if (!wait_reg(&GLB(self)->GRSTCTL, USB_OTG_GRSTCTL_AHBIDL, USB_OTG_GRSTCTL_AHBIDL)) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("core not responding, check the clocks"));
		return USB_DEVICE_RET_FAILED;
	}
	GLB(self)->GRSTCTL = USB_OTG_GRSTCTL_CSRST;
	if (!wait_reg(&GLB(self)->GRSTCTL, USB_OTG_GRSTCTL_CSRST, 0)) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("core reset failed"));
		return USB_DEVICE_RET_FAILED;
	}

	/* Force the device mode, it takes effect within 25 ms. */
	GLB(self)->GUSBCFG = (GLB(self)->GUSBCFG & ~(USB_OTG_GUSBCFG_FHMOD | USB_OTG_GUSBCFG_TRDT)) |
	                     USB_OTG_GUSBCFG_FDMOD | (turnaround_time(SystemCoreClock) << USB_OTG_GUSBCFG_TRDT_Pos);
	vTaskDelay(pdMS_TO_TICKS(50));
	if (GLB(self)->GINTSTS & USB_OTG_GINTSTS_CMOD) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot switch to the device mode"));
		return USB_DEVICE_RET_FAILED;
	}

	/* VBUS is not sensed, the B-session is always valid. */
	GLB(self)->GCCFG &= ~USB_OTG_GCCFG_VBDEN;
	GLB(self)->GOTGCTL |= USB_OTG_GOTGCTL_BVALOEN | USB_OTG_GOTGCTL_BVALOVAL;
	PCGCCTL(self) = 0;

	/* Stay disconnected until everything is set up. Full speed with the embedded PHY. */
	DEV(self)->DCTL |= USB_OTG_DCTL_SDIS;
	DEV(self)->DCFG = (DEV(self)->DCFG & ~(USB_OTG_DCFG_DAD | USB_OTG_DCFG_DSPD)) | USB_OTG_DCFG_DSPD;

	if (!fifo_setup(self)) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("endpoints do not fit the FIFO memory"));
		return USB_DEVICE_RET_NOMEM;
	}
	flush_fifos(self);

	for (uint8_t n = 0; n < STM32_USB_EP_COUNT; n++) {
		IN_EP(self, n)->DIEPINT = UINT32_MAX;
		OUT_EP(self, n)->DOEPINT = UINT32_MAX;
	}
	self->config = 0;
	self->pending = 0;

	/* OUT transfers are driven by the receive FIFO level, IN transfers by their completion. Only the setup stage
	 * done of the control endpoint is signalled by an OUT endpoint interrupt. */
	DEV(self)->DIEPMSK = USB_OTG_DIEPMSK_XFRCM;
	DEV(self)->DOEPMSK = USB_OTG_DOEPMSK_STUPM;
	DEV(self)->DAINTMSK = 0;
	GLB(self)->GINTSTS = UINT32_MAX;
	GLB(self)->GINTMSK = USB_OTG_GINTMSK_USBRST | USB_OTG_GINTMSK_ENUMDNEM | USB_OTG_GINTMSK_RXFLVLM |
	                     USB_OTG_GINTMSK_IEPINT | USB_OTG_GINTMSK_OEPINT | USB_OTG_GINTMSK_USBSUSPM |
	                     USB_OTG_GINTMSK_WUIM;
	GLB(self)->GAHBCFG = USB_OTG_GAHBCFG_GINTMSK;

	self->started = true;
	DEV(self)->DCTL &= ~USB_OTG_DCTL_SDIS;

	u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("started, %u interface(s), %04x:%04x"),
	      (unsigned)self->iface_count, self->conf.vid, self->conf.pid);
	return USB_DEVICE_RET_OK;
}


static usb_device_ret_t device_stop(UsbDevice *device) {
	if (u_assert(device != NULL)) {
		return USB_DEVICE_RET_NULL;
	}
	Stm32Usb *self = device->parent;

	if (!self->started) {
		return USB_DEVICE_RET_OK;
	}

	DEV(self)->DCTL |= USB_OTG_DCTL_SDIS;
	GLB(self)->GAHBCFG = 0;

	taskENTER_CRITICAL();
	bool was_configured = self->config != 0;
	eps_deactivate(self, NULL);
	if (self->in[0].tx_busy) {
		tx_abort(self, 0);
	}
	taskEXIT_CRITICAL();

	GLB(self)->GCCFG &= ~USB_OTG_GCCFG_PWRDWN;
	self->started = false;

	if (was_configured) {
		xTaskNotify(self->task, STM32_USB_EV_STOPPED, eSetBits);
	}
	u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("stopped"));
	return USB_DEVICE_RET_OK;
}


static const struct usb_device_vmt stm32_usb_device_vmt = {
	.add_interface = device_add_interface,
	.set_event_handler = device_set_event_handler,
	.start = device_start,
	.stop = device_stop,
};


/**********************************************************************************************************************
 * Public API
 **********************************************************************************************************************/

stm32_usb_ret_t stm32_usb_init(Stm32Usb *self, const struct stm32_usb_conf *conf) {
	if (u_assert(self != NULL) ||
	    u_assert(conf != NULL)) {
		return STM32_USB_RET_NULL;
	}
	memset(self, 0, sizeof(Stm32Usb));
	memcpy(&self->conf, conf, sizeof(struct stm32_usb_conf));

	self->in[0].owner = self;
	self->in[0].desc.mps = STM32_USB_EP0_MPS;
	self->in[0].desc.dir = USB_EP_DIR_IN;
	self->out[0].owner = self;
	self->out[0].desc.mps = STM32_USB_EP0_MPS;

	self->device.vmt = &stm32_usb_device_vmt;
	self->device.parent = self;

	return STM32_USB_RET_OK;
}


stm32_usb_ret_t stm32_usb_stop(Stm32Usb *self) {
	if (u_assert(self != NULL)) {
		return STM32_USB_RET_NULL;
	}
	device_stop(&self->device);
	return STM32_USB_RET_OK;
}
