# SPDX-License-Identifier: GPL-2.0-or-later

import socket
import unittest
import unittest.mock

from openrazer_daemon.bluetooth import vendor_protocol
from openrazer_daemon.bluetooth.vendor_channel import REPLY_CHARACTERISTIC_UUID, REQUEST_CHARACTERISTIC_UUID, VendorChannel
from openrazer_daemon.bluetooth.vendor_protocol import ReplyStatus


def header(request_id, payload_length, status):
    return bytes([request_id, payload_length, 0, 0, 0, 0, 0, status])


class FakeNotifySocket:
    def __init__(self, file_descriptor):
        self._file_descriptor = file_descriptor

    def take(self):
        return self._file_descriptor


class FakeMouse:
    def __init__(self, answer):
        self._answer = answer
        self._mouse_end, self._daemon_end = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.requests = []

    def AcquireNotify(self, _options):
        return FakeNotifySocket(self._daemon_end.detach()), 20

    def WriteValue(self, frame, _options, **_dbus_keywords):
        self.requests.append(bytes(frame))
        for reply_frame in self._answer(frame[0], len(self.requests)):
            self._mouse_end.send(reply_frame)

    def get_object(self, _bus_name, _path):
        return self

    def close(self):
        self._mouse_end.close()


def open_channel(mouse):
    paths = {REQUEST_CHARACTERISTIC_UUID: '/request', REPLY_CHARACTERISTIC_UUID: '/reply'}
    with unittest.mock.patch('dbus.Interface', lambda proxy, interface: proxy):
        channel = VendorChannel(mouse, paths)
    channel.REPLY_TIMEOUT_SECONDS = 0.5
    return channel


class VendorChannelTest(unittest.TestCase):
    def test_request_dropped_by_a_busy_mouse_is_sent_again(self):
        def busy_once(request_id, request_count):
            if request_count == 1:
                return [header(request_id, 0, ReplyStatus.BUSY), bytes(20)]
            return [header(request_id, 2, ReplyStatus.SUCCESS), bytes.fromhex('2c01')]
        mouse = FakeMouse(busy_once)
        self.addCleanup(mouse.close)
        channel = open_channel(mouse)

        self.assertEqual(channel.read(vendor_protocol.IDLE_TIME), bytes.fromhex('2c01'))
        self.assertEqual(len(mouse.requests), 2)
        channel.close()

    def test_mouse_that_stays_busy_times_out(self):
        mouse = FakeMouse(lambda request_id, request_count: [header(request_id, 0, ReplyStatus.BUSY)])
        self.addCleanup(mouse.close)
        channel = open_channel(mouse)

        with self.assertRaises(TimeoutError):
            channel.read(vendor_protocol.IDLE_TIME)
        channel.close()
