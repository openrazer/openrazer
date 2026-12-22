# SPDX-License-Identifier: GPL-2.0-or-later

"""
Razer's vendor protocol over Bluetooth Low Energy.

Requests are written to the vendor GATT characteristic as a header frame
followed by payload frames. Replies arrive as notifications in the same shape.
"""

from dataclasses import dataclass
from enum import IntEnum

MAXIMUM_FRAME_LENGTH = 20
HEADER_LENGTH = 8


class ReplyStatus(IntEnum):
    BUSY = 0x01
    SUCCESS = 0x02
    FAILURE = 0x03
    NOT_SUPPORTED = 0x05


class CommandRejected(Exception):
    def __init__(self, status):
        name = ReplyStatus(status).name if status in iter(ReplyStatus) else f'status 0x{status:02x}'
        super().__init__(f'Device rejected the command: {name}')
        self.status = status


class MouseBusy(Exception):
    """
    The mouse was still sending an earlier reply, so it dropped this request.
    """


@dataclass(frozen=True)
class Setting:
    category: int
    identifier: int
    profile: int = 0x00
    index: int = 0x00

    @property
    def read_key(self):
        return bytes([self.category, self.identifier | 0x80, self.profile, self.index])

    @property
    def write_key(self):
        return bytes([self.category, self.identifier, self.profile, self.index])


ACTIVE_PROFILE = 0x01

FIRMWARE_VERSION = Setting(0x00, 0x01)
SERIAL_NUMBER = Setting(0x01, 0x03)
BATTERY_LEVEL = Setting(0x05, 0x01, index=0x01)
# Reads 01 while the cable charges a Basilisk V3 Pro and 00 otherwise: https://github.com/gh123man/OpenSnek/blob/main/docs/protocol/BLE_PROTOCOL.md
CHARGING_STATUS = Setting(0x05, 0x05, index=0x01)
LOW_BATTERY_THRESHOLD = Setting(0x05, 0x02)
IDLE_TIME = Setting(0x05, 0x04)
DPI = Setting(0x0B, 0x01, profile=ACTIVE_PROFILE)
DPI_STAGES = Setting(0x0B, 0x04, profile=ACTIVE_PROFILE)


def request_frames(request_id, key, payload=b''):
    header = bytes([request_id, len(payload), 0x00, 0x00]) + key
    payload_frames = [payload[offset:offset + MAXIMUM_FRAME_LENGTH] for offset in range(0, len(payload), MAXIMUM_FRAME_LENGTH)]
    return [header] + payload_frames


class Reply:
    """
    Collects the notification frames that answer one request.

    The header frame carries the payload length and status. The payload follows
    in separate frames; bytes after the header are stale buffer contents. A
    rejection can carry a payload too, and the mouse treats the next request as
    busy until it has sent it.
    """

    def __init__(self, request_id):
        self._request_id = request_id
        self._status = None
        self._payload_length = None
        self._payload = b''

    def add(self, frame):
        if self._payload_length is None:
            self._accept_header(frame)
        else:
            self._payload += frame

    @property
    def complete(self):
        return self._payload_length is not None and len(self._payload) >= self._payload_length

    @property
    def payload(self):
        if self._status != ReplyStatus.SUCCESS:
            raise CommandRejected(self._status)
        return self._payload[:self._payload_length]

    def _accept_header(self, frame):
        if len(frame) < HEADER_LENGTH or frame[0] != self._request_id:
            return
        if frame[7] == ReplyStatus.BUSY:
            raise MouseBusy()
        self._status = frame[7]
        self._payload_length = frame[1]


@dataclass(frozen=True)
class DpiStage:
    x: int
    y: int


class DpiStageTable:
    """
    The five DPI stage slots stored on the mouse.

    Layout: active stage id, stage count, then five slots of stage id, X and Y
    as little-endian 16-bit values, and two reserved bytes, then one reserved
    byte. Reads may omit trailing zero bytes. Edits keep the reserved bytes.
    """

    LENGTH = 38
    SLOT_COUNT = 5
    SLOT_LENGTH = 7
    FIRST_SLOT_OFFSET = 2

    def __init__(self, raw):
        if not 2 <= len(raw) <= self.LENGTH:
            raise ValueError(f'DPI stage table has {len(raw)} bytes')
        self._raw = bytearray(raw.ljust(self.LENGTH, b'\x00'))
        if not 1 <= self.stage_count <= self.SLOT_COUNT:
            raise ValueError(f'DPI stage table has {self.stage_count} stages')
        if self._raw[0] not in self._stage_ids()[:self.stage_count]:
            raise ValueError('Active DPI stage is not one of the stages')

    @property
    def stage_count(self):
        return self._raw[1]

    @property
    def active_stage(self):
        return self._stage_ids().index(self._raw[0]) + 1

    @property
    def stages(self):
        return [self._read_stage(slot) for slot in range(self.stage_count)]

    def with_stages(self, active_stage, stages):
        if not 1 <= len(stages) <= self.SLOT_COUNT:
            raise ValueError('A mouse has one to five DPI stages')
        if not 1 <= active_stage <= len(stages):
            raise ValueError('The active DPI stage must be one of the stages')
        stage_ids = self._stage_ids()
        raw = bytearray(self._raw)
        raw[0] = stage_ids[active_stage - 1]
        raw[1] = len(stages)
        for slot, stage in enumerate(stages):
            offset = self._slot_offset(slot)
            raw[offset] = stage_ids[slot]
            raw[offset + 1:offset + 3] = stage.x.to_bytes(2, 'little')
            raw[offset + 3:offset + 5] = stage.y.to_bytes(2, 'little')
        return DpiStageTable(bytes(raw))

    def __bytes__(self):
        return bytes(self._raw)

    def _stage_ids(self):
        return [self._raw[self._slot_offset(slot)] or slot + 1 for slot in range(self.SLOT_COUNT)]

    def _slot_offset(self, slot):
        return self.FIRST_SLOT_OFFSET + slot * self.SLOT_LENGTH

    def _read_stage(self, slot):
        offset = self._slot_offset(slot)
        return DpiStage(x=int.from_bytes(self._raw[offset + 1:offset + 3], 'little'),
                        y=int.from_bytes(self._raw[offset + 3:offset + 5], 'little'))


def decode_text(payload):
    return payload.rstrip(b'\x00').decode('ascii')


def encode_dpi(x, y):
    return x.to_bytes(2, 'little') + y.to_bytes(2, 'little') + bytes(2)


def decode_dpi(payload):
    return DpiStage(x=int.from_bytes(payload[0:2], 'little'), y=int.from_bytes(payload[2:4], 'little'))
