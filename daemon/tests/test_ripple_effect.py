# SPDX-License-Identifier: GPL-2.0-or-later

import unittest
from unittest.mock import patch

from openrazer_daemon.misc.key_event_management import random_colour_picker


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
