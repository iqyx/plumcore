# Remote interface USB transport

The `remote-interface-usb` service exports all [RemoteInterface](../interfaces/remote-interface.md) instances
advertised in the service locator (`ISERVICELOCATOR_TYPE_REMOTE_INTERFACE`) over a single vendor specific USB
interface, built on any [UsbDevice](../interfaces/usb-device.md). It is the USB counterpart of the
[BLE transport](remote-interface-ble.md) and speaks the same control protocol, the pynbus2 `riusb://` transport is
the host side.


## USB layout

One interface, class `0xff` (vendor specific), subclass `0x52`, protocol `0x49` (`'R'`, `'I'`), with one bulk OUT
and one bulk IN endpoint of 64 byte packets. No driver is needed on Linux, the host accesses the interface through
libusb.

The interface string descriptor carries the optional `name` from the configuration, so the host can recognise the
device without opening it. The hh1 application publishes its device name `<hostname> (<sn>)` there, the same name it
advertises over BLE, the `riusb://` transport of pynbus2 matches the device by the hostname or the serial number.


## Framing

Every USB transfer carries a single message: a channel byte followed by the payload. The transfer boundaries (a
short packet, or a zero length packet after a message filling the last packet) delimit the messages, so unlike BLE
there is no fragmentation header. Channel 0 is the control channel, channels 1..N carry the sessions.

The OUT endpoint buffer holds one message of the largest MTU of the interfaces advertised at start plus the channel
byte. While a message waits to be processed, the endpoint NAKs, nothing is lost. A message sent to the host and not
read within 100 ms is dropped.


## Control protocol

Requests and responses are CBOR maps, carried on channel 0, the same as on the BLE control characteristic:

| Command | Request | Response |
|---------|---------|----------|
| `walk`  | `n` previous interface name or null | `n` next interface name, null after the last one |
| `desc`  | `n` interface name | `p` protocol, `pv` version, `mtu`, `ms` maximum sessions |
| `open`  | `n` interface name | `ret: "ok"`, `ch` channel |
| `close` | `ch` channel | `ret: "ok"` |
| `reset` | | `ret: "ok"`, all channels closed |

On error the response contains an `"err"` text string. A host sends `reset` when it connects, the channels a
previous host left open (eg. a crashed process) are closed.

A message with an empty payload sent by the device means the session was closed by the interface. The channel stays
reserved until the host sends an explicit `close`. All channels are closed on a bus reset or deconfiguration.


## Usage

```c
remote_interface_usb_init(&ri_usb, &(const struct remote_interface_usb_conf) {
	.usb = usb,
	.event_cb = app_usb_event_handler,
	.event_cb_ctx = app,
});
remote_interface_usb_start(&ri_usb);
usb->vmt->start(usb);
```

The RemoteInterfaces must be advertised before `remote_interface_usb_start()`, their largest MTU sizes the message
buffers. The service owns the device's event callback and forwards every event to the configured one.
