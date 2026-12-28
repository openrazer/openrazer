# SPDX-License-Identifier: GPL-2.0-or-later

import configparser
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from openrazer._fake_driver import FakeDevice
from openrazer_daemon.dbus_services.service import DBusService
from openrazer_daemon.device import DeviceCollection
from openrazer_daemon.hardware.accessory import RazerNommoChroma
from openrazer_daemon.hardware.mouse import RazerBasiliskV3, RazerLanceheadTE


class MouseZoneSyncTest(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.devices = DeviceCollection()

    def add_device(self, spec, device_class):
        device_dir = self.root / spec
        driver = FakeDevice(spec, tmp_dir=str(device_dir))
        self.addCleanup(driver.close)
        device_path = next(device_dir.iterdir())
        config = configparser.ConfigParser()
        config['Startup'] = {'restore_persistence': 'False'}
        persistence = configparser.ConfigParser()
        persistence.status = {'changed': False}
        with patch.object(DBusService, '__init__', return_value=None):
            device = device_class(
                str(device_path), len(self.devices), config, persistence, testing=True,
                additional_interfaces=None, additional_methods=[], unknown_serial_counter={},
            )
        self.devices.add(device_path.name, device.serial, device)
        self.addCleanup(device.close)
        return device, driver

    def test_syncs_a_zone_to_its_siblings_and_other_devices(self):
        mouse, driver = self.add_device('razerlanceheadtournamentedition', RazerLanceheadTE)
        _, peer = self.add_device('razernommochroma', RazerNommoChroma)
        mouse.setLogoStatic(20, 40, 60)

        self.assertEqual(driver.get('logo_matrix_effect_static', binary=True), bytes((20, 40, 60)))
        for zone in ('scroll', 'left', 'right'):
            self.assertEqual(driver.get(f'{zone}_matrix_effect_static', binary=True), b'')
        self.assertEqual(peer.get('matrix_effect_static', binary=True), b'')

        mouse.effect_sync = True
        mouse.setScrollStatic(90, 80, 70)

        for zone in ('logo', 'scroll', 'left', 'right'):
            self.assertEqual(driver.get(f'{zone}_matrix_effect_static', binary=True), bytes((90, 80, 70)))
        self.assertEqual(peer.get('matrix_effect_static', binary=True), bytes((90, 80, 70)))

    def test_zone_sync_uses_only_zone_setters_on_a_mouse_with_global_effects(self):
        mouse, driver = self.add_device('razerbasiliskv3', RazerBasiliskV3)
        mouse.effect_sync = True

        mouse.setLogoStatic(90, 80, 70)
        self.assertEqual(driver.get('scroll_matrix_effect_static', binary=True), bytes((90, 80, 70)))
        self.assertEqual(driver.get('matrix_effect_static', binary=True), b'')

        mouse.setStatic(20, 40, 60)
        self.assertEqual(driver.get('matrix_effect_static', binary=True), bytes((20, 40, 60)))
        self.assertEqual(driver.get('scroll_matrix_effect_static', binary=True), bytes((90, 80, 70)))

    def test_restores_distinct_saved_zone_effects_with_sync_enabled(self):
        mouse, driver = self.add_device('razerlanceheadtournamentedition', RazerLanceheadTE)
        mouse.setLogoStatic(20, 40, 60)
        mouse.setScrollStatic(90, 80, 70)
        mouse.effect_sync = True
        for zone in ('logo', 'scroll'):
            Path(mouse.get_driver_path(f'{zone}_matrix_effect_static')).write_bytes(b'')

        mouse.restoreLastEffect()

        self.assertEqual(driver.get('logo_matrix_effect_static', binary=True), bytes((20, 40, 60)))
        self.assertEqual(driver.get('scroll_matrix_effect_static', binary=True), bytes((90, 80, 70)))
