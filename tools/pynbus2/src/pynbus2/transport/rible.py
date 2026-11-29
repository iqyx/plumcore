# SPDX-License-Identifier: GPL-3.0-or-later
#
# RemoteInterface sessions over a BLE GATT service (remote-interface-ble)
#
# Copyright (c) 2026, Marek Koza (qyx@krtko.org)
# All rights reserved.

"""The ``rible`` transport: a session on a RemoteInterface exported over BLE.

This talks to the firmware ``services/remote-interface-ble`` service. It exposes a single primary GATT
service with two readable/writable/notifiable characteristics. All UUIDs are the first 15 bytes of
``sha256("RemoteInterfaceBle")`` followed by an attribute selector::

	service		e146becd-ab61-d423-6586-22a4b435e700
	control		e146becd-ab61-d423-6586-22a4b435e701	one CBOR request per write, one response per notification
	data		e146becd-ab61-d423-6586-22a4b435e702	1 byte header + message fragment

Control requests are CBOR maps carrying the command in ``"c"`` (``walk``, ``desc``, ``open``, ``close``),
responses carry only the result fields or ``"err"``. An opened session is bound to a data channel. Every data
value starts with a header byte (bit 7 START, bit 6 END, bits 5..0 channel), a message is split into
consecutive fragments of one channel. An empty message from the device means the session was closed by the
interface.

URI form::

	rible://<device-name-or-mac>[/<path>/<to>/<interface>][?adapter=<name-or-mac>]

	rible://nwdaq-hh1/conf			interface advertised as "conf"
	rible://nwdaq-hh1/card1/flash	interface advertised as "card1 flash"
	rible://nwdaq-hh1				discover the interfaces

The path components are joined with spaces into the name the interface was advertised with in the
firmware service locator. Without a path the interfaces are walked and logged, the root interface ``""``
becomes the default destination if the device has one. Only **bonded** peripherals are used, the same as the ``dgble`` transport.

The session management and the control protocol are shared with the ``riusb`` transport (:mod:`.ri`).
"""

import logging
import threading

from .ri import RiTransport, import_cbor
from . import ble
from ..errors import NbusError

logger = logging.getLogger(__name__)

_UUID_PREFIX = 'e146becd-ab61-d423-6586-22a4b435e7'
_SERVICE_UUID = _UUID_PREFIX + '00'
_CONTROL_UUID = _UUID_PREFIX + '01'
_DATA_UUID = _UUID_PREFIX + '02'

_HDR_START = 0x80
_HDR_END = 0x40
_HDR_CH_MASK = 0x3f

# Largest characteristic value carried by a single write or notification (ATT MTU 247 minus 3).
_VALUE_MAX = 244


class RibleTransport(RiTransport):

	scheme = 'rible'

	# The same reasoning as for dgble applies: recv() returns as soon as the reply arrives, the timeout
	# only has to exceed the device's worst-case turnaround so a retransmit fires on a genuine loss.
	request_timeout = 1.00

	def __init__(self, peripheral):
		super().__init__()
		self._peripheral = peripheral

		# BlueZ refuses a GATT write while another one is in progress, and the fragments of a message must
		# not interleave with those of another one, so the writes from all the sockets are serialized.
		self._write_lock = threading.Lock()

		# Reassembly of the inbound message in progress.
		self._rx_ch = None
		self._rx_buf = bytearray()

	@classmethod
	def _connect(cls, uri):
		"""Connect the device the URI names and set up the control and data channels."""
		cbor = import_cbor(cls.scheme, 'ble')
		transport = cls(ble.connect_bonded(uri))
		transport._cbor = cbor
		try:
			transport._setup()
		except Exception:
			transport.close()
			raise
		return transport

	@classmethod
	def probe(cls, uri):
		"""Enumerate the bonded devices, then the interfaces one exports.

		Probed with just the scheme it lists the bonded devices as ``rible://<mac>``. Probed with a
		device it walks the interfaces and returns one ``rible://<device>/<path>/<to>/<interface>`` URI
		per interface, carrying its protocol name and version as ``p``/``pv``. The root interface
		``""``, if present, is the device URI itself.
		"""
		if not uri.host:
			return ble.device_uris(uri)
		return cls.probe_interfaces(uri)

	def _setup(self):
		try:
			mtu = self._peripheral.mtu()
			logger.info('negotiated ATT MTU: %d bytes (fragment payload up to %d)', mtu, self._fragment_max())
		except Exception as e:
			logger.warning('could not read the negotiated ATT MTU: %s', e)

		service_uuids = {service.uuid().lower() for service in self._peripheral.services()}
		if _SERVICE_UUID not in service_uuids:
			raise NbusError('the device does not expose the remote-interface-ble service %s' % _SERVICE_UUID)

		logger.info('subscribing to the control and data characteristics')
		self._peripheral.notify(_SERVICE_UUID, _CONTROL_UUID, self._on_control_response)
		self._peripheral.notify(_SERVICE_UUID, _DATA_UUID, self._on_data)

	def _fragment_max(self):
		try:
			mtu = self._peripheral.mtu()
		except Exception:
			mtu = 23
		return min(mtu - 3, _VALUE_MAX) - 1

	def _send_control(self, data):
		with self._write_lock:
			self._peripheral.write_request(_SERVICE_UUID, _CONTROL_UUID, data)

	def _on_data(self, data):
		data = bytes(data)
		if not data:
			return
		ch = data[0] & _HDR_CH_MASK
		if data[0] & _HDR_START:
			self._rx_ch = ch
			self._rx_buf = bytearray()
		elif self._rx_ch != ch:
			logger.debug('ch %d: dropping a fragment not continuing a message', ch)
			return
		self._rx_buf += data[1:]
		if not data[0] & _HDR_END:
			return
		self._rx_ch = None
		self._on_message(ch, self._rx_buf)

	def send_message(self, ch, data):
		"""Send a message on a data channel, split into fragments."""
		with self._write_lock:
			self._send_fragments(ch, data)

	def _send_fragments(self, ch, data):
		frag_max = self._fragment_max()
		pos = 0
		while True:
			chunk = data[pos:pos + frag_max]
			hdr = ch
			if pos == 0:
				hdr |= _HDR_START
			if pos + len(chunk) >= len(data):
				hdr |= _HDR_END
			# The data characteristic is write-with-response (matching the firmware profile).
			self._peripheral.write_request(_SERVICE_UUID, _DATA_UUID, bytes([hdr]) + chunk)
			pos += len(chunk)
			if pos >= len(data):
				break

	def close(self):
		ble.disconnect(self._peripheral)
