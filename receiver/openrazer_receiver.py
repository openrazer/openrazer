#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Show OpenRazer a mouse that is paired to a keyboard's wireless receiver.

Such a receiver has only the keyboard's USB id, so OpenRazer can't see the
mouse. This asks the receiver what is paired to it, presents the mouse as a
uhid device with its own product id, and passes razermouse's reports on. The
transaction id of a report selects the device: the top bit is set for the
keyboard and clear for the mouse.

Mouse movement and buttons don't pass through here.
"""
import errno
import fcntl
import glob
import logging
import os
import random
import select
import signal
import struct
import sys
import time

VENDOR = 0x1532
# Product id of the receiver: the USB interface that takes its control reports
RECEIVERS = {0x0296: 2}  # DeathStalker V2 Pro TKL (Wireless)

MOUSE_TID = 0x1F
REPORT_LEN = 90
STATUS_NEW, STATUS_BUSY, STATUS_OK = 0x00, 0x01, 0x02

# razermouse takes a virtual device only with exactly this prefix and descriptor
PHYS_PREFIX = 'openrazer-virtual/v1/'
DESCRIPTOR = bytes.fromhex('0600ff0901a101150026ff007508955ab102c0')
BUS_VIRTUAL = 0x06

UHID_DESTROY, UHID_GET_REPORT, UHID_GET_REPORT_REPLY = 1, 9, 10
UHID_CREATE2, UHID_SET_REPORT, UHID_SET_REPORT_REPLY = 11, 13, 14
UHID_EVENT_SIZE = 4380

EXCHANGE_SECONDS = 2
SEARCH_SECONDS = 3
CHECK_SECONDS = 30

log = logging.getLogger('openrazer-receiver')


class NoAnswer(Exception):
    """The receiver didn't answer this request."""


def make_report(command_class, command_id, size):
    report = bytearray(REPORT_LEN)
    report[5], report[6], report[7] = size, command_class, command_id
    for byte in report[2:88]:
        report[88] ^= byte
    return bytes(report)


def parse_paired(args):
    """List of (connected, product id) from the answer to command 00:bf."""
    count = min(args[0], (len(args) - 1) // 3)
    entries = [struct.unpack_from('>BH', args, 1 + 3 * i) for i in range(count)]
    return [(bool(on), pid) for on, pid in entries if pid not in (0x0000, 0xFFFF)]


class Receiver:
    def __init__(self, node, product):
        self.product = product
        self.fd = os.open(node, os.O_RDWR | os.O_CLOEXEC)

    def close(self):
        os.close(self.fd)

    def _set(self, report):
        fcntl.ioctl(self.fd, 0xC0004806 | (REPORT_LEN + 1) << 16, bytearray(b'\0' + report))

    def _get(self):
        buf = bytearray(REPORT_LEN + 1)
        fcntl.ioctl(self.fd, 0xC0004807 | (REPORT_LEN + 1) << 16, buf)
        return bytes(buf[1:])

    def exchange(self, report):
        """
        Send a report to the mouse and return its answer.

        razerkbd uses the same receiver, so the answer read may be to one of
        its requests, or ours may have been replaced. Then send it again.
        """
        request = bytearray(report)
        request[1] = MOUSE_TID
        # razermouse waits 5 seconds at most for each report
        deadline = time.monotonic() + EXCHANGE_SECONDS
        while time.monotonic() < deadline:
            self._set(bytes(request))
            for _ in range(40):
                # Read early and often, before another request gets in between
                time.sleep(0.004)
                answer = self._get()
                if answer[1] != MOUSE_TID or answer[6:8] != request[6:8]:
                    break
                if answer[0] not in (STATUS_NEW, STATUS_BUSY):
                    # The driver expects the transaction id it sent
                    return answer[:1] + report[1:2] + answer[2:]
            # Don't stay in step with a program that polls the keyboard
            time.sleep(random.uniform(0.001, 0.015))
        raise NoAnswer

    def mouse(self):
        """(connected, product id) of the paired mouse, or None."""
        answer = self.exchange(make_report(0x00, 0xBF, 0x31))
        if answer[0] != STATUS_OK:
            raise NoAnswer
        for connected, product in parse_paired(answer[8:8 + 0x31]):
            if product != self.product:
                return connected, product
        return None

    def mouse_has_serial(self):
        answer = self.exchange(make_report(0x00, 0x82, 0x16))
        return answer[0] == STATUS_OK and any(answer[8:8 + 0x16])


class VirtualMouse:
    def __init__(self, product, label):
        self.product = product
        self.answer = None
        self.fd = os.open('/dev/uhid', os.O_RDWR | os.O_CLOEXEC)
        try:
            os.write(self.fd, struct.pack(
                '<I128s64s64sHHIIII', UHID_CREATE2, b'Razer mouse on shared receiver',
                (PHYS_PREFIX + label).encode(), b'', len(DESCRIPTOR), BUS_VIRTUAL,
                VENDOR, product, 0, 0) + DESCRIPTOR)
        except OSError:
            os.close(self.fd)
            raise

    def close(self):
        # Closing the file removes the device
        os.close(self.fd)

    def handle_event(self, receiver):
        event = os.read(self.fd, UHID_EVENT_SIZE)
        kind = struct.unpack_from('<I', event)[0]
        if kind == UHID_SET_REPORT:
            number, _, _, size = struct.unpack_from('<IBBH', event, 4)
            self.answer = None
            error = errno.EIO
            if size == REPORT_LEN:
                error = 0
                try:
                    self.answer = receiver.exchange(event[12:12 + REPORT_LEN])
                except NoAnswer:
                    log.debug('no answer to command %02x:%02x', event[18], event[19])
            os.write(self.fd, struct.pack('<IIH', UHID_SET_REPORT_REPLY, number, error))
        elif kind == UHID_GET_REPORT:
            number = struct.unpack_from('<I', event, 4)[0]
            answer, self.answer = self.answer, None
            os.write(self.fd, struct.pack('<IIHH', UHID_GET_REPORT_REPLY, number,
                                          0 if answer else errno.EIO, len(answer or b'')) + (answer or b''))


def find_receiver(sysfs='/sys/class/hidraw'):
    """(device node, product id) of the first known receiver, or None."""
    for path in sorted(glob.glob(sysfs + '/hidraw*')):
        try:
            with open(path + '/device/uevent', encoding='utf-8') as file:
                info = dict(line.rstrip('\n').split('=', 1) for line in file if '=' in line)
            bus, vendor, product = (int(x, 16) for x in info['HID_ID'].split(':'))
        except (OSError, KeyError, ValueError):
            continue
        if bus == 0x03 and vendor == VENDOR and product in RECEIVERS and \
                info.get('HID_PHYS', '').endswith('/input%d' % RECEIVERS[product]):
            return '/dev/' + os.path.basename(path), product
    return None


def serve(receiver):
    """Keep the virtual mouse in step with the receiver until it's unplugged."""
    mouse = None
    next_check = 0
    poller = select.poll()
    poller.register(receiver.fd, 0)  # only errors, such as unplugging
    try:
        while True:
            now = time.monotonic()
            if now >= next_check:
                try:
                    paired = receiver.mouse()
                    # A mouse that sleeps or is off stays, as it would with its own receiver
                    if mouse and (paired is None or paired[1] != mouse.product):
                        log.info('Mouse %04x is no longer paired', mouse.product)
                        poller.unregister(mouse.fd)
                        mouse.close()
                        mouse = None
                    # The daemon reads the serial once, so wait until the mouse gives it
                    if not mouse and paired and paired[0] and receiver.mouse_has_serial():
                        mouse = VirtualMouse(paired[1], 'receiver-%04x' % receiver.product)
                        poller.register(mouse.fd, select.POLLIN)
                        log.info('Presenting mouse %04x from receiver %04x', mouse.product, receiver.product)
                except NoAnswer:
                    pass
                next_check = time.monotonic() + (CHECK_SECONDS if mouse else SEARCH_SECONDS)
                continue
            for fd, _ in poller.poll(max(0, next_check - now) * 1000 + 1):
                if fd == receiver.fd:
                    raise OSError(errno.ENODEV, 'receiver is gone')
                mouse.handle_event(receiver)
    finally:
        if mouse:
            mouse.close()


def main():
    logging.basicConfig(level=logging.DEBUG if '-v' in sys.argv[1:] else logging.INFO, format='%(message)s')
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    last_error = None
    while True:
        found = find_receiver()
        if found:
            try:
                receiver = Receiver(*found)
                try:
                    serve(receiver)
                finally:
                    receiver.close()
            except OSError as error:
                if str(error) != last_error:
                    log.warning('Lost the receiver: %s', error)
                last_error = str(error)
        time.sleep(SEARCH_SECONDS)


if __name__ == '__main__':
    main()
