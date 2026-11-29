# SPDX-License-Identifier: GPL-3.0-or-later
#
# RemoteInterface session management shared by the rible and riusb transports
#
# Copyright (c) 2026, Marek Koza (qyx@krtko.org)
# All rights reserved.

"""The link independent part of the transports talking to a firmware RemoteInterface exporter.

The firmware ``services/remote-interface-ble`` and ``services/remote-interface-usb`` services share the same
control protocol. Control requests are CBOR maps carrying the command in ``"c"`` (``walk``, ``desc``, ``open``,
``close``, ``reset`` on USB), responses carry only the result fields or ``"err"``. An opened session is bound to
a data channel (1..N), messages are exchanged per channel. An empty message from the device means the session
was closed by the interface.

A link (BLE, USB) subclasses :class:`RiTransport`, connects the device in ``_connect``, implements
``_send_control`` and ``send_message`` and hands the received control responses to ``_on_control_response``
and the reassembled channel messages to ``_on_message``. When the link is gone, it calls ``_link_lost``: the
waiting and all later requests raise :class:`LinkLostError` instead of timing out.

The URI path is the interface name, the path components are joined with spaces into the name the interface was
advertised with in the firmware service locator. Without a path the interfaces are walked and logged, the root
interface ``""`` becomes the default destination if the device has one.
"""

import logging
import queue
import threading
from urllib.parse import urlencode

from .base import Transport, SocketBackend, connection_key
from ..errors import NbusError, LinkLostError

logger = logging.getLogger(__name__)

_CONTROL_TIMEOUT = 2.0

# Queued to wake up the requests waiting for a response when the link is lost.
_LOST = object()


def import_cbor(scheme, extra):
	try:
		import cbor2
	except ImportError as e:
		raise ImportError('the %s transport requires cbor2; install it with "pip install cbor2" '
		                  'or "pip install pynbus2[%s]"' % (scheme, extra)) from e
	return cbor2


class RiTransport(Transport):
	"""Sessions on the RemoteInterfaces exported by a single device."""

	#: URI scheme of the link, used to build the probed URIs.
	scheme = None

	#: Per-attempt reply timeout of the sockets, see :attr:`SocketBackend.request_timeout`.
	request_timeout = 1.00

	def __init__(self):
		self._cbor = None
		self._control_lock = threading.Lock()
		self._control_queue = queue.Queue()
		# Inbound messages per open data channel.
		self._channels = {}
		# Why the link was lost, None while it is up.
		self._lost = None

	@classmethod
	def _connect(cls, uri):
		"""Connect the device the URI names and return the transport ready to exchange control requests."""
		raise NotImplementedError

	def _send_control(self, data):
		"""Send an encoded control request."""
		raise NotImplementedError

	def send_message(self, ch, data):
		"""Send a message on a data channel."""
		raise NotImplementedError

	@classmethod
	def from_uri(cls, uri):
		transport = cls._connect(uri)
		try:
			# The interface name is carried as the default destination, the endpoint is not used.
			if uri.path_segments:
				name = ' '.join(uri.path_segments)
				transport._log_desc(name, transport.control({'c': 'desc', 'n': name}))
				transport.default_dst = (name, 0)
			else:
				interfaces = transport.walk()
				logger.info('%d interface(s) found', len(interfaces))
				for name, desc in interfaces:
					transport._log_desc(name, desc)
					if name == '':
						transport.default_dst = (name, 0)
		except Exception:
			transport.close()
			raise
		return transport

	@classmethod
	def split_uri(cls, uri):
		# The path is the interface name, it is the destination.
		dst = (' '.join(uri.path_segments), 0) if uri.path_segments else None
		return connection_key(uri), dst

	@classmethod
	def probe_interfaces(cls, uri):
		"""Walk the interfaces of the device the URI names and return one
		``<scheme>://<device>/<path>/<to>/<interface>`` URI per interface, carrying its protocol name and version as
		``p``/``pv``. The root interface ``""``, if present, is the device URI itself."""
		transport = cls._connect(uri)
		try:
			interfaces = transport.walk()
		finally:
			transport.close()

		params = [(k, v) for k, values in uri.query.items() if k not in ('p', 'pv') for v in values]
		uris = []
		for name, desc in interfaces:
			query = params + [(k, desc[k]) for k in ('p', 'pv') if desc.get(k) is not None]
			path = ''.join('/' + part for part in name.split(' ') if part)
			uris.append('%s://%s%s%s' % (cls.scheme, uri.host or '', path, '?' + urlencode(query) if query else ''))
		return uris

	@staticmethod
	def _log_desc(name, desc):
		logger.info('interface %r: protocol %s, version %s, mtu %s, max sessions %s', name, desc.get('p'),
		            desc.get('pv', '(none)'), desc.get('mtu'), desc.get('ms'))

	def walk(self):
		"""Walk all interfaces exported by the device and return a list of (name, desc) tuples. The desc is the
		response map of the desc command (p, pv, mtu, ms)."""
		interfaces = []
		name = None
		while True:
			name = self.control({'c': 'walk', 'n': name}).get('n')
			if name is None:
				return interfaces
			interfaces.append((name, self.control({'c': 'desc', 'n': name})))

	def _link_lost(self, reason):
		"""The link to the device is gone, called by the link. The waiting and all later requests raise
		:class:`LinkLostError`."""
		self._lost = reason
		self._control_queue.put(_LOST)
		for q in list(self._channels.values()):
			q.put(_LOST)

	def check_link(self):
		"""Raise :class:`LinkLostError` if the link to the device is gone."""
		if self._lost is not None:
			raise LinkLostError('the link to the device was lost: %s' % self._lost)

	def control(self, req):
		"""Send a control request and return the response map. Raises NbusError on a timeout or an error
		response, LinkLostError when the link is gone. Requests are not retransmitted, open and close are not
		idempotent."""
		with self._control_lock:
			try:
				while True:
					self._control_queue.get_nowait()
			except queue.Empty:
				pass
			# After draining, a link lost from now on is queued.
			self.check_link()
			logger.debug('control request: %s', req)
			self._send_control(self._cbor.dumps(req))
			try:
				resp = self._control_queue.get(timeout=_CONTROL_TIMEOUT)
			except queue.Empty:
				raise NbusError('no response to the control request %s' % req)
			if resp is _LOST:
				self.check_link()
			resp = self._cbor.loads(resp)
			logger.debug('control response: %s', resp)
		if not isinstance(resp, dict):
			raise NbusError('malformed control response %r' % resp)
		if 'err' in resp:
			raise NbusError('control request %s failed: %s' % (req, resp['err']))
		return resp

	def _on_control_response(self, data):
		self._control_queue.put(bytes(data))

	def _on_message(self, ch, data):
		q = self._channels.get(ch)
		if q is None:
			logger.debug('ch %d: dropping a message for a channel not open', ch)
			return
		# An empty message is the closing indication, it is queued as None.
		q.put(bytes(data) if data else None)

	def open_channel(self, name):
		resp = self.control({'c': 'open', 'n': name})
		ch = resp['ch']
		self._channels[ch] = queue.Queue()
		logger.info('opened interface %r on channel %d', name, ch)
		return ch, self._channels[ch]

	def close_channel(self, ch):
		self._channels.pop(ch, None)
		# Nothing to close on a device which is gone.
		if self._lost is None:
			self.control({'c': 'close', 'ch': ch})
		logger.info('closed channel %d', ch)

	def open_socket(self):
		return RiSocket(self)


class RiSocket(SocketBackend):
	"""A session on a single RemoteInterface, bound to a data channel."""

	def __init__(self, transport):
		self._transport = transport
		self._ch = None
		self._queue = None
		self._closed = False
		self.request_timeout = transport.request_timeout

	def bind(self, id, ep):
		pass

	def connect(self, id, ep):
		# The destination is the interface name, the endpoint is not used.
		self._ch, self._queue = self._transport.open_channel(id)

	def flush(self):
		dropped = 0
		try:
			while True:
				msg = self._queue.get_nowait()
				if msg is _LOST:
					continue
				if msg is None:
					self._closed = True
				dropped += 1
		except queue.Empty:
			pass
		return dropped

	def send(self, data):
		if self._ch is None:
			raise OSError('socket is not connected to a destination')
		self._transport.check_link()
		if self._closed:
			raise NbusError('the session on channel %d was closed by the device' % self._ch)
		self._transport.send_message(self._ch, bytes(data))

	def recv(self, timeout):
		if self._ch is None:
			raise OSError('socket is not connected to a destination')
		self._transport.check_link()
		if self._closed:
			return None
		try:
			msg = self._queue.get(timeout=timeout) if timeout is not None else self._queue.get()
		except queue.Empty:
			return None
		if msg is _LOST:
			self._transport.check_link()
		if msg is None:
			logger.warning('the session on channel %d was closed by the device', self._ch)
			self._closed = True
		return msg

	def close(self):
		if self._ch is None:
			return
		# The channel stays reserved on the device until it is closed explicitly, even when the session
		# was closed by the device.
		try:
			self._transport.close_channel(self._ch)
		except Exception as e:
			logger.warning('closing channel %d failed: %s', self._ch, e)
		self._ch = None
