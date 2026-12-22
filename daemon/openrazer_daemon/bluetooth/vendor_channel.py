# SPDX-License-Identifier: GPL-2.0-or-later

"""
Exchange vendor protocol requests with a mouse that BlueZ has connected.
"""

import itertools
import os
import select
import threading
import time

import dbus

from openrazer_daemon.bluetooth.vendor_protocol import MouseBusy, Reply, request_frames

BLUEZ = 'org.bluez'
GATT_CHARACTERISTIC = 'org.bluez.GattCharacteristic1'
VENDOR_SERVICE_UUID = '52401523-f97c-7f90-0e7f-6c6f4e36db1c'
REQUEST_CHARACTERISTIC_UUID = '52401524-f97c-7f90-0e7f-6c6f4e36db1c'
REPLY_CHARACTERISTIC_UUID = '52401525-f97c-7f90-0e7f-6c6f4e36db1c'


class VendorChannel:
    """
    One request at a time, each answered before the next is sent.

    Request ids skip 0 and 1 because the firmware sends unsolicited
    notifications with those ids. A late reply to a timed-out request carries
    an old id, so the next request ignores it.

    A busy mouse drops the request, so it is sent again once the mouse stops
    sending. Frames of one reply arrive at most 17 ms apart.
    """

    REPLY_TIMEOUT_SECONDS = 5.0
    QUIET_SECONDS = 0.1
    REQUEST_IDS = range(0x02, 0x100)

    def __init__(self, system_bus, characteristic_paths):
        self._request_characteristic = dbus.Interface(
            system_bus.get_object(BLUEZ, characteristic_paths[REQUEST_CHARACTERISTIC_UUID]), GATT_CHARACTERISTIC)
        reply_characteristic = dbus.Interface(
            system_bus.get_object(BLUEZ, characteristic_paths[REPLY_CHARACTERISTIC_UUID]), GATT_CHARACTERISTIC)
        reply_socket, self._maximum_reply_length = reply_characteristic.AcquireNotify({})
        self._reply_socket = reply_socket.take()
        self._request_ids = itertools.cycle(self.REQUEST_IDS)
        self._lock = threading.Lock()

    def read(self, setting):
        return self._exchange(setting.read_key)

    def write(self, setting, payload):
        self._exchange(setting.write_key, payload)

    def close(self):
        os.close(self._reply_socket)

    def _exchange(self, key, payload=b''):
        with self._lock:
            deadline = time.monotonic() + self.REPLY_TIMEOUT_SECONDS
            self._discard_unread_replies()
            while True:
                request_id = next(self._request_ids)
                self._send(request_id, key, payload)
                try:
                    return self._receive_reply(request_id, deadline)
                except MouseBusy:
                    self._wait_until_quiet(deadline)

    def _send(self, request_id, key, payload):
        for frame in request_frames(request_id, key, payload):
            self._request_characteristic.WriteValue(dbus.ByteArray(frame), {'type': 'request'}, timeout=self.REPLY_TIMEOUT_SECONDS)

    def _discard_unread_replies(self):
        while self._reply_ready(timeout=0):
            self._read_frame()

    def _wait_until_quiet(self, deadline):
        while time.monotonic() < deadline:
            if not self._reply_ready(timeout=self.QUIET_SECONDS):
                return
            self._read_frame()
        raise TimeoutError('The mouse stayed busy')

    def _receive_reply(self, request_id, deadline):
        reply = Reply(request_id)
        while not reply.complete:
            if not self._reply_ready(timeout=deadline - time.monotonic()):
                raise TimeoutError('The mouse did not answer in time')
            reply.add(self._read_frame())
        return reply.payload

    def _reply_ready(self, timeout):
        readable, _, _ = select.select([self._reply_socket], [], [], max(timeout, 0))
        return bool(readable)

    def _read_frame(self):
        frame = os.read(self._reply_socket, self._maximum_reply_length)
        if not frame:
            raise ConnectionError('The mouse disconnected')
        return frame
