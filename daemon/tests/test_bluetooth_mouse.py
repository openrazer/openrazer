# SPDX-License-Identifier: GPL-2.0-or-later

import types
import unittest

import openrazer_daemon.hardware
from openrazer_daemon.bluetooth.mouse import BluetoothMouse, bluetooth_models, bluetooth_mouse_class
from openrazer_daemon.bluetooth.vendor_protocol import CommandRejected, ReplyStatus
from openrazer_daemon.dbus_services.dbus_methods import endpoints_by_feature


def model(name, methods):
    return type(name, (), {'METHODS': methods, 'DPI_MAX': 30000, 'HAS_MATRIX': False})


class FakeChannel:
    def __init__(self, answer):
        self._answer = answer

    def read(self, _setting):
        if isinstance(self._answer, Exception):
            raise self._answer
        return self._answer


def is_charging(answer):
    return BluetoothMouse.is_charging(types.SimpleNamespace(_channel=FakeChannel(answer)))


class BluetoothMouseTest(unittest.TestCase):
    def test_serves_the_model_features_that_work_over_bluetooth(self):
        mouse = model('MouseWithLightsAndPolling', ['get_device_type_mouse', 'max_dpi', 'get_dpi_xy', 'set_poll_rate', 'get_battery', 'set_static_effect'])

        self.assertEqual(bluetooth_mouse_class(mouse).features(),
                         ['get_firmware', 'get_device_name', 'has_matrix', 'version', 'get_device_type_mouse', 'max_dpi', 'get_dpi_xy', 'get_battery'])

    def test_every_feature_served_over_bluetooth_has_a_usb_endpoint(self):
        endpoints = endpoints_by_feature()

        for feature in BluetoothMouse.SHARED_WITH_USB + BluetoothMouse.SERVED_OVER_BLUETOOTH:
            self.assertIn(feature, endpoints)

    def test_every_feature_served_over_bluetooth_is_implemented(self):
        for feature in BluetoothMouse.SERVED_OVER_BLUETOOTH:
            self.assertTrue(callable(getattr(BluetoothMouse, feature, None)), feature)

    def test_each_model_has_a_class_of_its_own(self):
        first, second = model('FirstMouse', []), model('SecondMouse', [])

        self.assertIsNot(bluetooth_mouse_class(first), bluetooth_mouse_class(second))
        self.assertIs(bluetooth_mouse_class(first), bluetooth_mouse_class(first))

    def test_mouse_without_a_charging_state_is_not_charging(self):
        self.assertFalse(is_charging(CommandRejected(ReplyStatus.NOT_SUPPORTED)))

    def test_mouse_on_the_cable_is_charging(self):
        self.assertTrue(is_charging(b'\x01'))
        self.assertFalse(is_charging(b'\x00'))

    def test_other_rejections_of_the_charging_state_are_errors(self):
        with self.assertRaises(CommandRejected):
            is_charging(CommandRejected(ReplyStatus.FAILURE))


class BluetoothModelsTest(unittest.TestCase):
    def test_every_bluetooth_model_has_a_name(self):
        for mouse in bluetooth_models(openrazer_daemon.hardware.get_device_classes()).values():
            self.assertTrue(mouse.BLUETOOTH_NAME, mouse.__name__)

    def test_no_two_models_share_a_bluetooth_product_id(self):
        device_classes = openrazer_daemon.hardware.get_device_classes()
        models_with_a_product_id = [cls for cls in device_classes if cls.BLUETOOTH_PID is not None]

        self.assertEqual(len(bluetooth_models(device_classes)), len(models_with_a_product_id))
