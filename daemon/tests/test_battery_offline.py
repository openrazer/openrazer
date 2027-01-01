# SPDX-License-Identifier: GPL-2.0-or-later
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock

from openrazer_daemon.dbus_services.dbus_methods import mamba


class BatteryOfflineTests(unittest.TestCase):
    def test_unavailable_sysfs_returns_unknown_instead_of_raising(self):
        device = SimpleNamespace(get_driver_path=lambda name: Path('/nonexistent') / name, logger=Mock())
        self.assertEqual(mamba.get_battery(device), -1.0)
        self.assertIs(mamba.is_charging(device), False)

    def test_empty_or_garbage_sysfs_returns_unknown(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            device = SimpleNamespace(get_driver_path=lambda name: root / name, logger=Mock())
            (root / 'charge_level').write_text('')
            (root / 'charge_status').write_text('')
            self.assertEqual(mamba.get_battery(device), -1.0)
            self.assertIs(mamba.is_charging(device), False)
            (root / 'charge_level').write_text('240\n')
            (root / 'charge_status').write_text('1\n')
            self.assertAlmostEqual(mamba.get_battery(device), 94.117647, places=5)
            self.assertIs(mamba.is_charging(device), True)

    def test_idle_time_unavailable_returns_zero(self):
        device = SimpleNamespace(get_driver_path=lambda name: Path('/nonexistent') / name, logger=Mock())
        self.assertEqual(mamba.get_idle_time(device), 0)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            device = SimpleNamespace(get_driver_path=lambda name: root / name, logger=Mock())
            (root / 'device_idle_time').write_text('900\n')
            self.assertEqual(mamba.get_idle_time(device), 900)


if __name__ == '__main__':
    unittest.main()
