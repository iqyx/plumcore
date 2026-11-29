# STM32 USB device controller

The `stm32-usb` service is a device mode driver of the Synopsys DWC2 OTG FS core of the STM32U5 family, implementing
the [UsbDevice](../interfaces/usb-device.md) interface. It is written directly against the CMSIS register
definitions. The libopencm3 DWC2 driver (LGPL-3.0-or-later) served as a reference for the core quirks, no code is
shared with it.


## Port responsibilities

The driver only programs the OTG core. The port provides:

- the 48 MHz kernel clock: HSI48 selected as ICLK, trimmed by the CRS synchronised to the USB SOF
- the VDDUSB valid indication (`PWR->SVMCR` USV)
- the OTG bus clock, the D+/D- pins (AF10) and the interrupt priority and enable
- the device identification (`struct stm32_usb_conf`): vendor and product ID, strings, power attributes
- `stm32_usb_stop()` before gating any of the clocks (eg. on a low-power transition, the core needs HCLK of at least
  14.2 MHz)

VBUS is not sensed, the B-session valid signal is overridden. A cable unplug is seen as a bus suspend.


## Operation

- **Interrupt handler** does only the register and FIFO work: bus reset, popping the receive FIFO, loading the next
  IN packet when one is sent, suspend and resume detection. It wakes up the driver task.
- **Driver task** runs the control endpoint: standard requests, descriptors generated on every request from the
  interfaces and endpoints added by the functions (the configuration is re-walked, nothing is cached), endpoint
  activation on `SET_CONFIGURATION`. It also calls the bus event callback and the endpoint Notify interfaces, so
  none of them runs in the interrupt context.
- **Data endpoints** move one packet at a time. An OUT endpoint is armed for a single packet, the packets are copied
  straight from the FIFO to the endpoint buffer until a short packet ends the transfer. The endpoint is then left
  NAKing until the transfer is read. An IN transfer is sent from the caller's buffer, the next packet is loaded when
  the previous one is acknowledged.

The FIFO memory (1.25 kB) is split at start: 512 bytes of the shared receive FIFO, 64 bytes for the control endpoint
and one packet (at least 64 bytes) for each IN endpoint. The core has 6 endpoints in each direction including the
control endpoint.

The device descriptor uses USB 2.0, full speed, class codes defined per interface, a single configuration. The serial
number string is set by the port (the MCU unique ID on nwdaq-main-hh1). Requests with an OUT data stage and class or
vendor requests are stalled.
