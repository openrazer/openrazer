# SPDX-License-Identifier: GPL-2.0-or-later

import tempfile
import unittest
from contextlib import ExitStack
from pathlib import Path
from unittest.mock import Mock, patch

from openrazer_daemon.hardware import device_base


class TestDevice(device_base.RazerDevice):
    USB_VID = 0x1532
    USB_PID = 0x020D

    def __init__(self, device_path):
        self._device_path = device_path
        self._serial = None
        self._unknown_serial_counter = {}
        self._is_closed = True
        self.logger = Mock()


class DeviceSerialTest(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        directory = stack.enter_context(tempfile.TemporaryDirectory())
        self.serial_path = Path(directory) / 'device_serial'
        self.device = TestDevice(directory)
        self.read_serial = stack.enter_context(patch.object(device_base, 'open', wraps=open, create=True))
        self.sleep = stack.enter_context(patch.object(device_base.time, 'sleep'))

    def set_serial_reads(self, first, *following):
        self.serial_path.write_text(first, encoding='ascii')
        pending = iter(following)

        def update_serial(_delay):
            value = next(pending, None)
            if value is not None:
                self.serial_path.write_text(value, encoding='ascii')

        self.sleep.side_effect = update_serial

    def test_truncated_prefix_then_full_serial(self):
        self.set_serial_reads('PM19\n', 'PM1912345678901\n')

        self.assertEqual(self.device.get_serial(), 'PM1912345678901')
        self.assertEqual(self.read_serial.call_count, 3)

    def test_whitespace_then_full_serial(self):
        self.set_serial_reads(' \t\n', 'IO2012345678901\n')

        self.assertEqual(self.device.get_serial(), 'IO2012345678901')

    def test_stable_short_serial_is_cached(self):
        self.set_serial_reads('XX0000000001\n')

        self.assertEqual(self.device.get_serial(), 'XX0000000001')
        self.assertEqual(self.device.get_serial(), 'XX0000000001')
        self.assertEqual(self.read_serial.call_count, 2)

    def test_whitespace_interrupts_confirmation_of_prefix(self):
        self.set_serial_reads('IO20', '\n', 'IO20', 'IO2012345678901')

        self.assertEqual(self.device.get_serial(), 'IO2012345678901')
        self.assertEqual(self.read_serial.call_count, 5)

    def test_unstable_serial_uses_fallback(self):
        self.set_serial_reads('PM19', 'PM191', 'PM1912', 'PM19123', 'PM191234')

        self.assertEqual(self.device.get_serial(), 'UNKNOWN_1532020D_0000')
        self.assertEqual(self.read_serial.call_count, 5)

    def test_missing_serial_uses_cached_fallback(self):
        self.assertEqual(self.device.get_serial(), 'UNKNOWN_1532020D_0000')
        self.assertEqual(self.device.get_serial(), 'UNKNOWN_1532020D_0000')
        self.assertEqual(self.read_serial.call_count, 5)

    def test_invalid_serial_uses_fallback(self):
        self.set_serial_reads('Default string\n')

        self.assertEqual(self.device.get_serial(), 'UNKNOWN_1532020D_0000')
