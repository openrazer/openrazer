# SPDX-License-Identifier: GPL-2.0-or-later

"""Offline tests for the battery notifier.

show_notification and subprocess.run are replaced for the whole test.
Nothing here may call notify-send or talk to a notification bus.
"""

import configparser
import datetime
import os
import time
import unittest
import unittest.mock

# Captured before tests patch openrazer_daemon.misc.battery_notifier.time.sleep.
# That name is the shared time module, so calling time.sleep from the replacement
# would recurse.
_REAL_SLEEP = time.sleep

from openrazer_daemon.hardware.device_base import RazerDevice
from openrazer_daemon.misc.battery_notifier import BatteryNotifier


REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), os.pardir, os.pardir))
CONF_PATH = os.path.join(REPO_ROOT, 'daemon', 'resources', 'razer.conf')
MAN_SCD = os.path.join(REPO_ROOT, 'daemon', 'resources', 'man', 'razer.conf.5.scd')
MAN_PAGE = os.path.join(REPO_ROOT, 'daemon', 'resources', 'man', 'razer.conf.5')


def _sleep_without_backoff(seconds):
    """Keep the notifier loop's short sleep, and skip the 10s bogus-read backoff."""
    if seconds < 1:
        _REAL_SLEEP(seconds)


class _Parent(object):
    def __init__(self, level, charging, has_charging=True):
        self.level = level
        self.charging = charging
        self.has_charging = has_charging

    def getBattery(self):
        return self.level

    def isCharging(self):
        if not self.has_charging:
            raise AttributeError('isCharging')
        return self.charging


class BatteryNotifierTest(unittest.TestCase):
    def setUp(self):
        self.notifications = []
        self.parent = _Parent(level=100.0, charging=True)

        def record(_notifier, summary, message, icon):
            self.notifications.append((summary, message, icon))

        self.show_patch = unittest.mock.patch.object(BatteryNotifier, 'show_notification', new=record)
        self.run_patch = unittest.mock.patch(
            'openrazer_daemon.misc.battery_notifier.subprocess.run',
            side_effect=AssertionError('notify-send must not run'))
        self.sleep_patch = unittest.mock.patch(
            'openrazer_daemon.misc.battery_notifier.time.sleep',
            side_effect=_sleep_without_backoff)
        self.show_patch.start()
        self.run_patch.start()
        self.sleep_patch.start()
        self.addCleanup(self.sleep_patch.stop)
        self.addCleanup(self.run_patch.stop)
        self.addCleanup(self.show_patch.stop)

        self.notifier = BatteryNotifier(self.parent, 1, 'Test Mouse')
        self.notifier.frequency = 0
        self.notifier.percent = 33

    def _poll(self):
        self.notifier._last_notify_time = datetime.datetime.now() - datetime.timedelta(seconds=self.notifier.frequency + 5)
        self.notifier.notify_battery()

    def test_full_battery_with_low_threshold_never_notifies_by_default(self):
        """Reproduction: 100% is outside battery_notifier_percent, so the default is silence."""
        self.parent.level = 100.0
        self.parent.charging = True
        self.notifier.percent = 33
        self._poll()
        self.assertEqual(self.notifications, [])

    def test_low_battery_still_notifies_and_full_charge_notifies_when_enabled(self):
        self.notifier.charged_percent = 100
        self.notifier.percent = 33
        self.parent.charging = True

        self.parent.level = 10.0
        self._poll()
        self.assertEqual(len(self.notifications), 1)
        summary, message, icon = self.notifications[0]
        self.assertEqual(summary, 'Test Mouse')
        self.assertIn('Battery is low', message)
        self.assertIn('10%', message)
        self.assertEqual(icon, 'battery-empty')

        self.parent.level = 100.0
        self._poll()
        self.assertEqual(len(self.notifications), 2)
        summary, message, icon = self.notifications[1]
        self.assertEqual(summary, 'Test Mouse')
        self.assertIn('fully charged', message)
        self.assertIn('100%', message)
        self.assertEqual(icon, 'battery-full')

    def test_full_battery_does_not_notify_when_disabled_or_between_thresholds(self):
        self.notifier.charged_percent = 0
        self.notifier.percent = 33
        self.parent.charging = True
        self.parent.level = 100.0
        self._poll()

        self.notifier.charged_percent = 100
        self.parent.level = 50.0
        self._poll()
        self.assertEqual(self.notifications, [])

    def test_full_battery_notifies_only_while_charging_and_once_per_cycle(self):
        self.notifier.charged_percent = 100
        self.notifier.percent = 33
        self.parent.level = 100.0

        self.parent.charging = False
        self._poll()
        self.assertEqual(self.notifications, [])

        self.parent.charging = True
        self._poll()
        self._poll()
        self.assertEqual(len(self.notifications), 1)

        self.parent.charging = False
        self.parent.level = 95.0
        self._poll()
        self.assertEqual(len(self.notifications), 1)

        self.parent.charging = True
        self.parent.level = 100.0
        self._poll()
        self.assertEqual(len(self.notifications), 2)
        self.assertIn('fully charged', self.notifications[1][1])

    def test_missing_charging_status_does_not_notify(self):
        self.parent.has_charging = False
        self.notifier = BatteryNotifier(self.parent, 1, 'Test Mouse')
        self.notifier.frequency = 0
        self.notifier.percent = 33
        self.notifier.charged_percent = 100
        self.parent.level = 100.0
        self._poll()
        self.assertEqual(self.notifications, [])

    def test_configured_charge_threshold_notifies_once_on_the_way_to_full(self):
        self.notifier.charged_percent = 80
        self.notifier.percent = 33
        self.parent.charging = True

        self.parent.level = 79.0
        self._poll()
        self.assertEqual(self.notifications, [])

        self.parent.level = 80.0
        self._poll()
        self.assertEqual(len(self.notifications), 1)
        self.assertNotIn('fully charged', self.notifications[0][1])
        self.assertIn('80%', self.notifications[0][1])
        self.assertEqual(self.notifications[0][2], 'battery-full')

        self.parent.level = 100.0
        self._poll()
        self.assertEqual(len(self.notifications), 1)

    def test_percent_at_100_still_repeats_on_the_low_battery_schedule(self):
        self.notifier.percent = 100
        self.notifier.charged_percent = 0
        self.parent.level = 100.0
        self.parent.charging = False
        self._poll()
        self._poll()
        self.assertEqual(len(self.notifications), 2)
        self.assertIn('fully charged', self.notifications[0][1])

    def test_bogus_reading_is_ignored_before_a_real_full_charge(self):
        self.notifier.charged_percent = 100
        self.parent.charging = True
        self.parent.level = 0.0
        self._poll()
        self.parent.level = -1.0
        self._poll()
        self.assertEqual(self.notifications, [])

        self.parent.level = 100.0
        self._poll()
        self.assertEqual(len(self.notifications), 1)
        self.assertIn('fully charged', self.notifications[0][1])


class BatteryNotifierConfigTest(unittest.TestCase):
    def setUp(self):
        self.show_patch = unittest.mock.patch.object(
            BatteryNotifier, 'show_notification', new=lambda *args, **kwargs: None)
        self.run_patch = unittest.mock.patch(
            'openrazer_daemon.misc.battery_notifier.subprocess.run',
            side_effect=AssertionError('notify-send must not run'))
        self.sleep_patch = unittest.mock.patch(
            'openrazer_daemon.misc.battery_notifier.time.sleep',
            side_effect=_sleep_without_backoff)
        self.show_patch.start()
        self.run_patch.start()
        self.sleep_patch.start()
        self.addCleanup(self.sleep_patch.stop)
        self.addCleanup(self.run_patch.stop)
        self.addCleanup(self.show_patch.stop)

    def _load(self, startup):
        config = configparser.ConfigParser()
        config['Startup'] = startup
        holder = type('Holder', (), {})()
        holder._device_number = 7
        holder.config = config
        holder.getDeviceName = lambda: 'Test Mouse'
        holder.getBattery = lambda: 40.0
        holder.isCharging = lambda: False
        holder._battery_manager = None
        RazerDevice._init_battery_manager(holder)
        self.addCleanup(holder._battery_manager.close)
        return holder._battery_manager

    def test_shipped_config_and_manual_default_to_off(self):
        config = configparser.ConfigParser()
        read = config.read(CONF_PATH)
        self.assertTrue(read)
        self.assertEqual(config.getint('Startup', 'battery_notifier_charged_percent'), 0)
        for path in (MAN_SCD, MAN_PAGE):
            with open(path, 'r', encoding='utf-8') as handle:
                self.assertIn('battery_notifier_charged_percent', handle.read())

    def test_loader_defaults_missing_key_to_off(self):
        manager = self._load({
            'battery_notifier': 'False',
            'battery_notifier_freq': '600',
            'battery_notifier_percent': '33',
        })
        self.assertFalse(manager.active)
        self.assertEqual(manager.frequency, 600)
        self.assertEqual(manager.percent, 33)
        self.assertEqual(manager.charged_percent, 0)

    def test_loader_applies_configured_threshold_and_rejects_out_of_range(self):
        enabled = self._load({
            'battery_notifier': 'False',
            'battery_notifier_charged_percent': '80',
        })
        self.assertEqual(enabled.charged_percent, 80)

        disabled = self._load({
            'battery_notifier': 'False',
            'battery_notifier_charged_percent': '0',
        })
        self.assertEqual(disabled.charged_percent, 0)

        invalid = self._load({
            'battery_notifier': 'False',
            'battery_notifier_charged_percent': '150',
        })
        self.assertEqual(invalid.charged_percent, 0)

    def test_notifier_default_is_off(self):
        parent = _Parent(level=100.0, charging=True)
        notifier = BatteryNotifier(parent, 1, 'Test Mouse')
        self.assertEqual(notifier.charged_percent, 0)


if __name__ == '__main__':
    unittest.main()
