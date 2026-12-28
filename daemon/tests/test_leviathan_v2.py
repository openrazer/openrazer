# SPDX-License-Identifier: GPL-2.0-or-later

from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import Mock, patch

from openrazer_daemon.hardware.accessory import RazerLeviathanV2
from openrazer_daemon.hardware.device_base import RazerDeviceBrightnessSuspend


def _skip_device_setup(device, **_kwargs):
    device._is_closed = True


@patch.object(RazerDeviceBrightnessSuspend, '__init__', new=_skip_device_setup)
class LeviathanV2Test(unittest.TestCase):
    def test_advertises_extensions_only_with_the_new_driver(self):
        with TemporaryDirectory() as directory:
            legacy = RazerLeviathanV2.create(directory)
            for attribute in ('matrix_effect_fire', 'matrix_effect_starlight', 'matrix_effect_state'):
                (Path(directory) / attribute).touch()
            extended = RazerLeviathanV2.create(directory)

        self.assertIsNot(type(legacy), type(extended))
        self.assertIn('set_wave_effect', legacy.METHODS)
        for method in ('set_fire_effect', 'set_starlight_random_effect',
                       'set_wave_effect_with_speed', 'get_hardware_effect_state'):
            self.assertNotIn(method, legacy.METHODS)
            self.assertIn(method, extended.METHODS)

    @patch.object(RazerDeviceBrightnessSuspend, 'restore_effect')
    def test_keeps_saved_fire_when_the_driver_cannot_restore_it(self, restore_effect):
        device = RazerLeviathanV2(device_path='unused')
        device.logger = Mock()
        device.zone = {'backlight': {'effect': 'fire', 'colors': [255, 64, 0]}}

        device.restore_effect()

        restore_effect.assert_not_called()
        self.assertEqual(device.zone['backlight'], {'effect': 'fire', 'colors': [255, 64, 0]})
