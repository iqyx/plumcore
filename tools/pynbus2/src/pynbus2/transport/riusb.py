# SPDX-License-Identifier: GPL-3.0-or-later
#
# RemoteInterface sessions over USB (remote-interface-usb)
#
# Copyright (c) 2026, Marek Koza (qyx@krtko.org)
# All rights reserved.

"""The ``riusb`` transport: a session on a RemoteInterface exported over USB.

This talks to the firmware ``services/remote-interface-usb`` service. The device exposes a vendor specific
interface (class ``0xff``, subclass ``0x52``, protocol ``0x49``) with one bulk OUT and one bulk IN endpoint.
Every USB transfer carries a single message: a channel byte followed by the payload, the transfer boundaries
(a short or a zero length packet) delimit the messages. Channel 0 carries the CBOR control requests and
responses (the same as on the ``rible`` transport, plus ``reset``), channels 1..N the sessions.

URI form::

	riusb://[<device>][/<path>/<to>/<interface>][?vid=<vid>&pid=<pid>]

	riusb:///conf					interface "conf" of the first device found
	riusb://merac2/conf				interface "conf" of the device with this hostname
	riusb://3a0042001851333233373438/flash	interface "flash" of the device with this USB serial number
	riusb://						discover the interfaces of the first device found

The device is matched by its hostname, its serial number or its whole name, published by the firmware as the
interface string ``<hostname> (<sn>)`` (the same name it advertises over BLE), or by the USB serial number (the MCU
unique ID in hex). The matching ignores the case.

The path components are joined with spaces into the name the interface was advertised with in the firmware
service locator. Without a path the interfaces are walked and logged. On connect, the transport sends the
``reset`` control command closing the channels a previous host left open.

On Linux the device must be accessible to the user, eg. with a udev rule::

	SUBSYSTEM=="usb", ATTR{idVendor}=="1209", ATTR{idProduct}=="0001", MODE="0660", TAG+="uaccess"
"""

import logging
import re
import threading
from urllib.parse import urlencode

from .ri import RiTransport, import_cbor
from ..errors import NbusError

logger = logging.getLogger(__name__)

_VID = 0x1209
_PID = 0x0001

_IFACE_CLASS = 0xff
_IFACE_SUBCLASS = 0x52
_IFACE_PROTOCOL = 0x49

_CONTROL_CH = 0

# Device name published as the interface string: "<hostname> (<sn>)", or just "<hostname>".
_NAME_RE = re.compile(r'(.*?)(?: \((.*)\))?')

# Size of a single bulk IN read, bigger than any message and a multiple of the packet size, so a read
# always ends with the short packet terminating a message.
_READ_SIZE = 4096

_READ_TIMEOUT_MS = 200
_WRITE_TIMEOUT_MS = 1000
_DRAIN_TIMEOUT_MS = 20


def _import_pyusb():
	try:
		import usb.core
		import usb.util
	except ImportError as e:
		raise ImportError('the riusb transport requires pyusb; install it with "pip install pyusb" '
		                  'or "pip install pynbus2[usb]"') from e
	return usb


def _ids(uri):
	return int(uri.get('vid', str(_VID)), 0), int(uri.get('pid', str(_PID)), 0)


def _serial(usb, dev):
	try:
		return usb.util.get_string(dev, dev.iSerialNumber) if dev.iSerialNumber else None
	except (usb.core.USBError, ValueError) as e:
		logger.debug('cannot read the serial number of %s: %s', dev, e)
		return None


def _name(usb, dev):
	"""The device name published as the RemoteInterface interface string, or None."""
	try:
		intf = _find_interface(dev)
		return usb.util.get_string(dev, intf.iInterface) if intf is not None and intf.iInterface else None
	except (usb.core.USBError, ValueError) as e:
		logger.debug('cannot read the name of %s: %s', dev, e)
		return None


def _identifiers(usb, dev):
	"""The lower case identifiers the device can be matched by: the whole name, the hostname and the serial number
	split from the ``<hostname> (<sn>)`` name, and the USB serial number."""
	ids = []
	name = _name(usb, dev)
	if name:
		ids.append(name)
		ids.extend(_NAME_RE.fullmatch(name).groups())
	serial = _serial(usb, dev)
	if serial:
		ids.append(serial)
	return [i.lower() for i in ids if i]


def _find_interface(dev):
	"""The RemoteInterface vendor interface of the device's active (or first) configuration, or None."""
	try:
		cfg = dev.get_active_configuration()
	except Exception:
		cfg = dev[0]
	for intf in cfg:
		if (intf.bInterfaceClass, intf.bInterfaceSubClass, intf.bInterfaceProtocol) == \
		   (_IFACE_CLASS, _IFACE_SUBCLASS, _IFACE_PROTOCOL):
			return intf
	return None


class RiusbTransport(RiTransport):

	scheme = 'riusb'

	# The USB turnaround is short, the timeout only has to cover the device's processing (eg. a flash erase).
	request_timeout = 0.50

	def __init__(self, usb, dev, intf):
		super().__init__()
		self._usb = usb
		self._dev = dev
		self._intf = intf
		self._ep_out = usb.util.find_descriptor(intf, custom_match=lambda e:
			usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_OUT)
		self._ep_in = usb.util.find_descriptor(intf, custom_match=lambda e:
			usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_IN)
		if self._ep_out is None or self._ep_in is None:
			raise NbusError('the RemoteInterface USB interface has no bulk endpoints')

		# The messages of different sockets must not interleave with each other's terminating zero length packet.
		self._write_lock = threading.Lock()
		self._running = False
		self._reader = None

	@classmethod
	def _devices(cls, uri):
		usb = _import_pyusb()
		vid, pid = _ids(uri)
		return usb, list(usb.core.find(find_all=True, idVendor=vid, idProduct=pid))

	@classmethod
	def _connect(cls, uri):
		cbor = import_cbor(cls.scheme, 'usb')
		usb, devices = cls._devices(uri)
		dev = None
		for d in devices:
			if not uri.host or uri.host.lower() in _identifiers(usb, d):
				dev = d
				break
		if dev is None:
			raise NbusError('no USB device %s found' % (uri.host or '(any)'))

		try:
			dev.get_active_configuration()
		except usb.core.USBError:
			dev.set_configuration()
		intf = _find_interface(dev)
		if intf is None:
			raise NbusError('the device does not expose the remote-interface-usb interface')
		usb.util.claim_interface(dev, intf.bInterfaceNumber)

		try:
			transport = cls(usb, dev, intf)
			transport._cbor = cbor
			transport._start()
		except Exception:
			usb.util.release_interface(dev, intf.bInterfaceNumber)
			usb.util.dispose_resources(dev)
			raise
		return transport

	@classmethod
	def probe(cls, uri):
		"""Enumerate the devices, then the interfaces one exports.

		Probed with just the scheme it lists the connected devices as ``riusb://<hostname>``, or as
		``riusb://<serial>`` (the USB serial number) when the device publishes no hostname or more devices share
		it. The device name and the USB serial number, when it has them, are added as the ``name`` and ``serial`` query
		parameters, for display only. Probed
		with a device it walks the interfaces and returns one ``riusb://<device>/<path>/<to>/<interface>``
		URI per interface, carrying its protocol name and version as ``p``/``pv``.
		"""
		if uri.host:
			return cls.probe_interfaces(uri)
		usb, devices = cls._devices(uri)
		found = [(_name(usb, dev), _serial(usb, dev)) for dev in devices]
		hostnames = [_NAME_RE.fullmatch(n).group(1).lower() for n, _s in found if n]
		params = [(k, v) for k, values in uri.query.items() if k not in ('name', 'serial') for v in values]
		uris = []
		for name, serial in found:
			hostname = _NAME_RE.fullmatch(name).group(1) if name else None
			if hostname and hostnames.count(hostname.lower()) == 1 and re.fullmatch(r'[A-Za-z0-9.-]+', hostname):
				host = hostname
			elif serial:
				host = serial
			else:
				continue
			query = params + ([('name', name)] if name else []) + ([('serial', serial)] if serial else [])
			uris.append('riusb://%s%s' % (host, '?' + urlencode(query) if query else ''))
		return uris

	def _start(self):
		# Drop whatever a previous host left unread, then close its channels.
		try:
			while True:
				self._ep_in.read(_READ_SIZE, timeout=_DRAIN_TIMEOUT_MS)
		except self._usb.core.USBTimeoutError:
			pass

		self._running = True
		self._reader = threading.Thread(target=self._read_loop, name='riusb-reader', daemon=True)
		self._reader.start()
		self.control({'c': 'reset'})

	def _read_loop(self):
		while self._running:
			try:
				data = bytes(self._ep_in.read(_READ_SIZE, timeout=_READ_TIMEOUT_MS))
			except self._usb.core.USBTimeoutError:
				continue
			except self._usb.core.USBError as e:
				if self._running:
					logger.error('USB read failed, stopping the reader: %s', e)
					self._link_lost(str(e))
				return
			if not data:
				continue
			if data[0] == _CONTROL_CH:
				self._on_control_response(data[1:])
			else:
				self._on_message(data[0], data[1:])

	def _write(self, data):
		with self._write_lock:
			try:
				self._ep_out.write(data, timeout=_WRITE_TIMEOUT_MS)
				# A message filling the last packet is terminated by a zero length packet.
				if len(data) % self._ep_out.wMaxPacketSize == 0:
					self._ep_out.write(b'', timeout=_WRITE_TIMEOUT_MS)
			except self._usb.core.USBTimeoutError:
				raise
			except self._usb.core.USBError as e:
				# The device is gone, not only busy.
				logger.error('USB write failed: %s', e)
				self._link_lost(str(e))
				self.check_link()

	def _send_control(self, data):
		self._write(bytes([_CONTROL_CH]) + data)

	def send_message(self, ch, data):
		self._write(bytes([ch]) + data)

	def close(self):
		self._running = False
		if self._reader is not None:
			self._reader.join()
			self._reader = None
		try:
			self._usb.util.release_interface(self._dev, self._intf.bInterfaceNumber)
		except self._usb.core.USBError:
			pass
		self._usb.util.dispose_resources(self._dev)
