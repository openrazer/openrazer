# SPDX-License-Identifier: GPL-2.0-or-later

import configparser
import datetime
import unittest
from unittest.mock import Mock, patch

from openrazer_daemon.misc.key_event_management import KeyboardKeyManager, random_colour_picker
from openrazer_daemon.misc.ripple_effect import RippleEffectThread, RippleManager

RED = (255, 0, 0)
BLUE = (0, 0, 255)
GREEN = (0, 255, 0)
BLACK = (0, 0, 0)
NOW = datetime.datetime(2026, 1, 1)


def press(position, colour, age):
    return NOW + datetime.timedelta(seconds=2 - age), position, colour


class RippleColourTest(unittest.TestCase):
    def test_first_colour_can_be_orange(self):
        with patch('random.randrange', side_effect=[30, 0]):
            self.assertEqual(random_colour_picker(None), (255, 128, 0))

    def test_hue_separation_wraps_around_red(self):
        # Starting at 300 degrees, the closest allowed hues are 0 and 240.
        with patch('random.randint', side_effect=[60, 300]) as offset, patch('random.randrange', return_value=63):
            self.assertEqual(random_colour_picker((255, 0, 255)), (255, 63, 63))
            self.assertEqual(random_colour_picker((255, 0, 255)), (63, 63, 255))
            offset.assert_called_with(60, 300)


class RippleTest(unittest.TestCase):
    def setUp(self):
        self.device = Mock(MATRIX_DIMS=(6, 22), zone={'backlight': {'colors': RED}})
        self.device.config = configparser.ConfigParser()
        self.device.key_manager = KeyboardKeyManager(0, [], self.device, testing=True)
        with patch.object(RippleEffectThread, 'run'):
            self.manager = RippleManager(self.device, 0)
            self.manager._ripple_thread.join()
        self.thread = self.manager._ripple_thread
        self.addCleanup(self.manager.close)

    def enable(self, colour=(None, None, None)):
        self.manager.notify(('effect', self.device, 'setRipple', *colour, 0.04))

    def frame(self, *events):
        self.thread.render_frame(events, NOW)
        return [[pixel.get() for pixel in row] for row in self.thread._keyboard_grid.get_rows_raw()]

    def test_existing_modes_draw_rings(self):
        self.enable()
        event = press((2, 2), BLUE, 0.125)
        self.assertEqual(self.frame(event)[2][2:7], [BLACK, BLUE, BLUE, BLUE, BLACK])
        self.assertEqual(self.frame()[2][2], BLACK)
        self.device.config['General'] = {'ripple_fill': 'True'}
        self.enable(GREEN)
        self.assertEqual(self.frame(event)[2][2:7], [BLACK, GREEN, GREEN, GREEN, BLACK])

    def test_newest_wave_wins_where_it_has_arrived(self):
        self.device.config['General'] = {'ripple_fill': 'True'}
        self.enable()
        self.assertEqual(self.frame()[0][0], RED)
        first = press((2, 2), BLUE, 0.25)
        second = press((2, 6), GREEN, 0.05)
        row = self.frame(first, second)[2]
        self.assertEqual(row[4:10], [BLUE, GREEN, GREEN, GREEN, BLUE, RED])
        self.assertEqual(self.frame(press((2, 6), GREEN, 1))[0][0], GREEN)
        self.manager.notify(('effect', self.device, 'setBrightness', 128))
        self.assertTrue(self.thread.active)
        self.assertEqual(self.frame(), [[GREEN] * 22 for _ in range(6)])

    def test_expired_wave_and_mode_change(self):
        self.device.config['General'] = {'ripple_fill': 'True'}
        self.enable()
        self.frame(press((0, 0), BLUE, 0.01))
        self.assertEqual(self.frame()[5][21], BLUE)
        self.manager.notify(('effect', self.device, 'setStatic', *GREEN))
        self.assertFalse(self.thread.active)
        self.device.zone['backlight']['colors'] = GREEN
        self.enable()
        self.assertEqual(self.frame()[5][21], GREEN)

    def test_logo_uses_physical_position(self):
        self.device.config['General'] = {'ripple_fill': 'True'}
        self.enable()
        self.assertEqual(self.frame(press((5, 11), BLUE, 0.05))[0][20], BLUE)

    def test_colour_is_chosen_once_per_press(self):
        self.device.config['General'] = {'ripple_fill': 'True'}
        self.enable()
        keys = self.device.key_manager
        with patch('random.randint', return_value=90), patch('random.randrange', return_value=0):
            keys.key_action(NOW, 30, 'press')
            keys.key_action(NOW, 30, 'release')
            keys.key_action(NOW, 30, 'press')
        self.assertEqual([event[2] for event in keys.temp_key_store], [(128, 255, 0), (0, 255, 255)])
        self.enable(RED)
        self.assertEqual(keys.temp_key_store, [])
