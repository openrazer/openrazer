# SPDX-License-Identifier: GPL-2.0-or-later

import unittest

from openrazer_daemon.bluetooth import vendor_protocol
from openrazer_daemon.bluetooth.bluez_monitor import vendor_and_product
from openrazer_daemon.bluetooth.vendor_protocol import CommandRejected, DpiStage, DpiStageTable, MouseBusy, Reply, ReplyStatus

STALE_BYTES = bytes.fromhex('ec95ff061a803a53df7e5ff2')
FIVE_STAGE_DPI_TABLE = bytes.fromhex(
    '0405'
    '01200320030000'
    '02b004b0040000'
    '03280a280a0000'
    '04800c800c0000'
    '050019001900')


def header(request_id, payload_length, status):
    return bytes([request_id, payload_length, 0, 0, 0, 0, 0, status]) + STALE_BYTES


class RequestFramesTest(unittest.TestCase):
    def test_read_request_is_a_single_header_frame(self):
        self.assertEqual(vendor_protocol.request_frames(0x30, vendor_protocol.BATTERY_LEVEL.read_key),
                         [bytes.fromhex('30000000 05810001')])

    def test_write_request_splits_the_payload_into_twenty_byte_frames(self):
        frames = vendor_protocol.request_frames(0x31, vendor_protocol.DPI_STAGES.write_key, bytes(range(38)))

        self.assertEqual(frames[0], bytes.fromhex('31260000 0b040100'))
        self.assertEqual(frames[1:], [bytes(range(20)), bytes(range(20, 38))])


class ReplyTest(unittest.TestCase):
    def test_payload_comes_from_the_frames_after_the_header(self):
        reply = Reply(0x30)
        reply.add(header(0x30, 4, ReplyStatus.SUCCESS))
        reply.add(bytes.fromhex('01010000') + STALE_BYTES)

        self.assertTrue(reply.complete)
        self.assertEqual(reply.payload, bytes.fromhex('01010000'))

    def test_payload_spanning_several_frames_is_joined(self):
        reply = Reply(0x3A)
        reply.add(header(0x3A, len(FIVE_STAGE_DPI_TABLE), ReplyStatus.SUCCESS))
        reply.add(FIVE_STAGE_DPI_TABLE[:20])
        self.assertFalse(reply.complete)
        reply.add(FIVE_STAGE_DPI_TABLE[20:] + bytes(4))

        self.assertEqual(reply.payload, FIVE_STAGE_DPI_TABLE)

    def test_empty_payload_is_complete_at_the_header(self):
        reply = Reply(0x3B)
        reply.add(header(0x3B, 0, ReplyStatus.SUCCESS))

        self.assertTrue(reply.complete)
        self.assertEqual(reply.payload, b'')

    def test_frames_for_other_requests_are_ignored(self):
        reply = Reply(0x31)
        reply.add(header(0x30, 1, ReplyStatus.SUCCESS))
        reply.add(header(0x01, 1, ReplyStatus.SUCCESS))

        self.assertFalse(reply.complete)

    def test_busy_mouse_dropped_the_request(self):
        reply = Reply(0x32)

        with self.assertRaises(MouseBusy):
            reply.add(header(0x32, 0, ReplyStatus.BUSY))

    def test_unsupported_command_is_rejected(self):
        reply = Reply(0x31)
        reply.add(header(0x31, 0, ReplyStatus.NOT_SUPPORTED))

        self.assertTrue(reply.complete)
        with self.assertRaises(CommandRejected) as rejection:
            _ = reply.payload
        self.assertEqual(rejection.exception.status, ReplyStatus.NOT_SUPPORTED)

    def test_rejection_is_complete_once_its_payload_arrives(self):
        reply = Reply(0x33)
        reply.add(header(0x33, 1, ReplyStatus.FAILURE))
        self.assertFalse(reply.complete)
        reply.add(bytes(20))

        self.assertTrue(reply.complete)
        with self.assertRaises(CommandRejected):
            _ = reply.payload

    def test_undocumented_status_is_a_rejection(self):
        reply = Reply(0x34)
        reply.add(header(0x34, 0, 0x07))

        with self.assertRaises(CommandRejected) as rejection:
            _ = reply.payload
        self.assertEqual(rejection.exception.status, 0x07)


class SettingTest(unittest.TestCase):
    def test_read_key_sets_the_high_bit_of_the_identifier(self):
        self.assertEqual(vendor_protocol.IDLE_TIME.read_key, bytes.fromhex('05840000'))
        self.assertEqual(vendor_protocol.IDLE_TIME.write_key, bytes.fromhex('05040000'))

    def test_dpi_settings_address_the_active_profile(self):
        self.assertEqual(vendor_protocol.DPI_STAGES.read_key, bytes.fromhex('0b840100'))
        self.assertEqual(vendor_protocol.DPI.write_key, bytes.fromhex('0b010100'))

    def test_serial_number_is_command_three_of_category_one(self):
        self.assertEqual(vendor_protocol.SERIAL_NUMBER.read_key, bytes.fromhex('01830000'))


class TextTest(unittest.TestCase):
    def test_serial_number_drops_its_zero_padding(self):
        payload = b'632548H18202458' + bytes(7)

        self.assertEqual(vendor_protocol.decode_text(payload), '632548H18202458')


class DpiTest(unittest.TestCase):
    def test_dpi_round_trips_through_its_encoding(self):
        encoded = vendor_protocol.encode_dpi(3200, 1600)

        self.assertEqual(encoded, bytes.fromhex('800c40060000'))
        self.assertEqual(vendor_protocol.decode_dpi(encoded), DpiStage(3200, 1600))


class DpiStageTableTest(unittest.TestCase):
    def test_reads_a_five_stage_table(self):
        table = DpiStageTable(FIVE_STAGE_DPI_TABLE)

        self.assertEqual(table.active_stage, 4)
        self.assertEqual(table.stages, [DpiStage(800, 800), DpiStage(1200, 1200), DpiStage(2600, 2600),
                                        DpiStage(3200, 3200), DpiStage(6400, 6400)])

    def test_unedited_table_is_written_back_at_full_length(self):
        self.assertEqual(bytes(DpiStageTable(FIVE_STAGE_DPI_TABLE)),
                         FIVE_STAGE_DPI_TABLE + bytes(2))

    def test_editing_keeps_stage_ids_and_reserved_bytes(self):
        original = bytearray(FIVE_STAGE_DPI_TABLE)
        original[7] = 0xAA

        edited = DpiStageTable(bytes(original)).with_stages(2, [DpiStage(400, 500), DpiStage(1600, 1600)])

        self.assertEqual(edited.active_stage, 2)
        self.assertEqual(edited.stages, [DpiStage(400, 500), DpiStage(1600, 1600)])
        self.assertEqual(bytes(edited)[2:9], bytes.fromhex('019001f401aa00'))

    def test_shrinking_then_growing_restores_hidden_stage_ids(self):
        table = DpiStageTable(FIVE_STAGE_DPI_TABLE)
        shrunk = DpiStageTable(bytes(table.with_stages(1, [DpiStage(800, 800)]))[:9])

        grown = shrunk.with_stages(3, [DpiStage(800, 800), DpiStage(1600, 1600), DpiStage(3200, 3200)])

        self.assertEqual(bytes(grown)[0:2], bytes([3, 3]))
        self.assertEqual(grown.stages[2], DpiStage(3200, 3200))

    def test_active_stage_must_be_one_of_the_stages(self):
        table = DpiStageTable(FIVE_STAGE_DPI_TABLE)

        with self.assertRaises(ValueError):
            table.with_stages(3, [DpiStage(800, 800), DpiStage(1600, 1600)])

    def test_a_table_without_stages_is_malformed(self):
        with self.assertRaises(ValueError):
            DpiStageTable(bytes.fromhex('0100'))

    def test_an_active_stage_outside_the_table_is_malformed(self):
        with self.assertRaises(ValueError):
            DpiStageTable(bytes.fromhex('0702') + FIVE_STAGE_DPI_TABLE[2:])


class ModaliasTest(unittest.TestCase):
    def test_reads_vendor_and_product_from_the_bluez_modalias(self):
        self.assertEqual(vendor_and_product('usb:v1A2Bp3C4Dd0001'), (0x1A2B, 0x3C4D))

    def test_modalias_from_another_namespace_is_not_a_known_mouse(self):
        self.assertIsNone(vendor_and_product('bluetooth:v000Fp1200d1436'))
