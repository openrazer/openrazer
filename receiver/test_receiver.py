# SPDX-License-Identifier: GPL-2.0-or-later
"""Run with: python3 -m unittest discover receiver"""
import os
import struct
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(__file__))
import openrazer_receiver as r  # noqa: E402


class FakeReceiver(r.Receiver):
    """Answers as the hardware does; `script` overrides the first answers."""

    def __init__(self, script=()):  # pylint: disable=super-init-not-called
        self.product, self.sent, self.script = 0x0296, [], list(script)
        self.paired = bytes.fromhex('0201009c010296')

    def _set(self, report):
        self.sent.append(report)

    def _get(self):
        answer = bytearray(self.sent[-1])
        answer[0] = r.STATUS_OK
        if answer[6:8] == b'\x00\xbf':
            answer[8:8 + len(self.paired)] = self.paired
        if self.script:
            self.script.pop(0)(answer)
        return bytes(answer)


def kbd_answer(answer):
    answer[1] = 0x9F


def busy(answer):
    answer[0] = r.STATUS_BUSY


class Tests(unittest.TestCase):
    def setUp(self):
        patcher = mock.patch.object(r.time, 'sleep')
        patcher.start()
        self.addCleanup(patcher.stop)

    def test_paired(self):
        self.assertEqual(r.parse_paired(bytes.fromhex('0201009c010296') + bytes(42)), [(True, 0x9C), (True, 0x296)])
        self.assertEqual(r.parse_paired(bytes.fromhex('0201029600ffff') + bytes(42)), [(True, 0x296)])
        self.assertEqual(r.parse_paired(b'\xff' + bytes(48)), [])

    def test_mouse(self):
        rec = FakeReceiver()
        self.assertEqual(rec.mouse(), (True, 0x9C))
        rec.paired = bytes.fromhex('0200009c010296')
        self.assertEqual(rec.mouse(), (False, 0x9C))
        rec.paired = bytes.fromhex('02010296')
        self.assertIsNone(rec.mouse())

    def test_never_addresses_the_keyboard(self):
        for tid in (0xFF, 0x9F, 0x3F, 0x1F):
            rec = FakeReceiver()
            report = bytearray(r.make_report(4, 0x85, 7))
            report[1] = tid
            answer = rec.exchange(bytes(report))
            self.assertEqual({s[1] for s in rec.sent}, {r.MOUSE_TID})
            self.assertEqual(answer[1], tid)

    def test_keyboard_answer_is_dropped_and_request_repeated(self):
        rec = FakeReceiver([kbd_answer])
        rec.exchange(r.make_report(7, 0x80, 2))
        self.assertEqual(len(rec.sent), 2)

    def test_busy_is_read_again_without_resending(self):
        rec = FakeReceiver([busy, busy])
        self.assertEqual(rec.exchange(r.make_report(7, 0x80, 2))[0], r.STATUS_OK)
        self.assertEqual(len(rec.sent), 1)

    def test_gives_up(self):
        with self.assertRaises(r.NoAnswer), mock.patch.object(r.time, 'monotonic', side_effect=range(99)):
            FakeReceiver([kbd_answer] * 99).exchange(r.make_report(7, 0x80, 2))

    def test_find_receiver(self):
        with tempfile.TemporaryDirectory() as tmp:
            for i in range(3):
                os.makedirs(f'{tmp}/hidraw{i}/device')
                with open(f'{tmp}/hidraw{i}/device/uevent', 'w', encoding='utf-8') as file:
                    file.write(f'HID_ID=0003:00001532:00000296\nHID_PHYS=usb-x/input{i}\n')
            self.assertEqual(r.find_receiver(tmp), ('/dev/hidraw2', 0x296))

    def test_uhid_replies(self):
        mouse = r.VirtualMouse.__new__(r.VirtualMouse)
        mouse.fd, mouse.answer = 99, None
        written = []
        report = r.make_report(4, 0x85, 7)
        events = [struct.pack('<IIBBH', r.UHID_SET_REPORT, 5, 0, 0, 90) + report,
                  struct.pack('<IIBB', r.UHID_GET_REPORT, 6, 0, 0),
                  struct.pack('<IIBB', r.UHID_GET_REPORT, 7, 0, 0)]
        with mock.patch.object(r.os, 'read', side_effect=events), \
                mock.patch.object(r.os, 'write', side_effect=lambda _, data: written.append(data)):
            for _ in range(3):
                mouse.handle_event(FakeReceiver())
        self.assertEqual(struct.unpack('<IIH', written[0]), (r.UHID_SET_REPORT_REPLY, 5, 0))
        self.assertEqual(struct.unpack_from('<IIHH', written[1]), (r.UHID_GET_REPORT_REPLY, 6, 0, 90))
        self.assertEqual(written[1][12], r.STATUS_OK)
        self.assertEqual(struct.unpack('<IIHH', written[2])[2], 5)  # EIO: nothing to read


if __name__ == '__main__':
    unittest.main()
