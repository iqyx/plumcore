# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests of the RemoteInterface transport losing its link
#
# Copyright (c) 2026, Marek Koza (qyx@krtko.org)
# All rights reserved.

import threading
import time

import cbor2
import pytest

from pynbus2 import LinkLostError
from pynbus2.transport.ri import RiTransport


class FakeLink(RiTransport):
	"""A link answering the control requests itself, the messages sent are collected."""

	scheme = 'fake'

	def __init__(self):
		super().__init__()
		self._cbor = cbor2
		self.sent = []
		self.controls = []

	def _send_control(self, data):
		req = cbor2.loads(data)
		self.controls.append(req)
		if req['c'] == 'open':
			self._on_control_response(cbor2.dumps({'ret': 'ok', 'ch': 1}))
		elif req['c'] == 'close':
			self._on_control_response(cbor2.dumps({'ret': 'ok'}))

	def send_message(self, ch, data):
		self.sent.append((ch, data))


def _open(link):
	sock = link.open_socket()
	sock.connect('conf', 0)
	return sock


def _lose_later(link, delay=0.1):
	threading.Timer(delay, link._link_lost, args=('unplugged',)).start()


def test_waiting_recv_raises_when_the_link_is_lost():
	link = FakeLink()
	sock = _open(link)
	_lose_later(link)
	start = time.monotonic()
	with pytest.raises(LinkLostError, match='unplugged'):
		sock.recv(5.0)
	assert time.monotonic() - start < 1.0


def test_waiting_control_request_raises_when_the_link_is_lost():
	link = FakeLink()
	_lose_later(link)
	start = time.monotonic()
	# Not answered by the fake link.
	with pytest.raises(LinkLostError):
		link.control({'c': 'walk', 'n': None})
	assert time.monotonic() - start < 1.0


def test_requests_raise_after_the_link_is_lost():
	link = FakeLink()
	sock = _open(link)
	link._link_lost('unplugged')
	# Flushing before a request must not swallow the indication.
	sock.flush()
	with pytest.raises(LinkLostError):
		sock.send(b'x')
	with pytest.raises(LinkLostError):
		sock.recv(0.01)
	with pytest.raises(LinkLostError):
		link.control({'c': 'walk', 'n': None})
	assert link.sent == []


def test_closing_skips_the_device_after_the_link_is_lost():
	link = FakeLink()
	sock = _open(link)
	link._link_lost('unplugged')
	sock.close()
	assert [req['c'] for req in link.controls] == ['open']


def test_closing_closes_the_channel_while_linked():
	link = FakeLink()
	sock = _open(link)
	sock.close()
	assert [req['c'] for req in link.controls] == ['open', 'close']
