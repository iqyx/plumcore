# USB device

A UsbDevice is a USB device controller, the peripheral side of a USB link. It is implemented by a controller driver
(eg. [stm32-usb](../services/stm32-usb.md)), used by USB functions (eg. the
[RemoteInterface USB transport](../services/remote-interface-usb.md)). The interface is declared in
`services/interfaces/usb-device.h`, the methods, return codes and structures are documented there.


## Division of work

The controller owns everything the USB specification requires from every device: the default control endpoint,
the enumeration, the standard requests (addressing, configuration, endpoint halt, status) and all descriptors. The
device descriptor (vendor and product ID, strings) is part of the controller configuration set by the port, as it
identifies the product rather than a function.

A function never builds descriptors. It describes its interfaces and endpoints in a small object tree and the
controller generates the configuration descriptor from it whenever the host asks:

```
UsbDevice        add_interface()  interface class, subclass, protocol, name
  UsbIface       add_endpoint()   type, direction, packet size, OUT buffer size, completion Notify
    UsbEp        read() / write() whole transfers
```

The controller assigns the interface and endpoint numbers, so several functions can share a device without knowing
about each other. The tree is built before the device is started and stays fixed afterwards. There is a single
configuration with no alternate settings. Class and vendor control requests are refused (the controller stalls
them), a function needing them would extend the interface.


## Transfers

The data path carries USB *transfers*: a sequence of packets terminated by a packet shorter than the endpoint packet
size, or by a zero length packet if the transfer is a multiple of it. A transfer is the natural message boundary of
USB, functions use it to frame their messages without any additional header.

- `write()` sends a whole transfer and blocks until the host has read it. A transfer not read within the timeout is
  aborted, the host may have received its beginning.
- `read()` returns a whole received transfer. An OUT endpoint receives into a buffer owned by the controller,
  sized by the function (`buf_size`). While the buffer holds an unread transfer, the endpoint NAKs further packets
  and the host retries them, which gives a lossless flow control without any queue. A transfer bigger than the
  buffer is dropped.

An endpoint may be given a Notify interface. It is called from the controller's task when an OUT transfer is ready
or an IN transfer was sent, so a function can serve the endpoint from its own task without blocking on it.


## Bus events

The controller reports the bus state through a single event callback, owned by the function using the device (it
may forward the events further, eg. to the application):

| Event | Meaning |
|-------|---------|
| `RESET` | the host reset the bus, the device is not configured, transfers in progress were aborted |
| `CONFIGURED` | the host selected the configuration, the endpoints are active |
| `DECONFIGURED` | the host deselected the configuration, or the device was stopped |
| `SUSPEND` | the bus is idle: the host suspended the device or the cable was unplugged |
| `RESUME` | the bus activity resumed |

A device without VBUS sensing cannot tell a cable unplug from a suspend, a function considers its state lost only on
`RESET` or `DECONFIGURED` (the host always resets the bus after a new connection).

The callback runs in the controller's task and must not block. All endpoint methods return
`USB_DEVICE_RET_NOT_CONFIGURED` while the device is not configured.
