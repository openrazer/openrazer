# SPDX-License-Identifier: GPL-2.0-or-later

import unittest
from unittest.mock import Mock, patch

import dbus
from openrazer import errors
from openrazer.client import DaemonNotFound, DeviceManager
from openrazer.client.devices.mice import RazerMouse


class ClientErrorTest(unittest.TestCase):
    def setUp(self):
        # Use real dbus.Interface dispatch with a stand-in for the remote object.
        self.methods = Mock()
        self.methods.Introspect.return_value = """
            <node>
                <interface name="razer.device.power">
                    <method name="getBattery"/>
                    <method name="getLowBatteryThreshold"/>
                </interface>
                <interface name="razer.device.dpi">
                    <method name="getDPI"/>
                    <method name="setDPI"/>
                </interface>
            </node>"""
        self.methods.getVidPid.return_value = (0x1532, 0x00AB)
        self.methods.hasMatrix.return_value = False
        with patch('dbus.SessionBus') as bus:
            proxy = bus.return_value.get_object.return_value
            proxy.get_dbus_method.side_effect = lambda member, interface: getattr(self.methods, member)
            self.mouse = RazerMouse('test')

    def test_threshold_timeouts(self):
        for name in ('org.freedesktop.DBus.Python.TimeoutError',
                     'org.freedesktop.DBus.Error.Timeout',
                     'org.freedesktop.DBus.Error.TimedOut',
                     'org.freedesktop.DBus.Error.NoReply'):
            with self.subTest(name=name):
                error = dbus.DBusException('Connection timed out', name=name)
                self.methods.getLowBatteryThreshold.side_effect = error
                with self.assertRaises(errors.TimeoutException) as raised:
                    self.mouse.get_low_battery_threshold()
                self.assertIsInstance(raised.exception, dbus.DBusException)
                self.assertIs(raised.exception.__cause__, error)
                self.assertEqual(raised.exception.get_dbus_name(), name)
                self.assertEqual(raised.exception.get_dbus_message(), 'Connection timed out')

    def test_dpi_timeout_and_recovery(self):
        self.methods.getDPI.side_effect = [
            dbus.DBusException('No reply', name='org.freedesktop.DBus.Error.NoReply'),
            (800, 1600),
        ]
        with self.assertRaises(errors.TimeoutException):
            _ = self.mouse.dpi
        self.assertEqual(self.mouse.dpi, (800, 1600))

    def test_invalid_argument(self):
        self.methods.setLowBatteryThreshold.side_effect = dbus.DBusException(
            'Invalid threshold', name='org.freedesktop.DBus.Error.InvalidArgs')
        with self.assertRaises(errors.InvalidArgument):
            self.mouse.set_low_battery_threshold(15)

    def test_lighting_timeout(self):
        self.methods.getEffect.side_effect = dbus.DBusException(
            'No reply', name='org.freedesktop.DBus.Error.NoReply')
        with self.assertRaises(errors.TimeoutException):
            _ = self.mouse.fx.effect

    def test_device_list_timeout(self):
        with patch('dbus.SessionBus') as bus:
            proxy = bus.return_value.get_object.return_value
            proxy.get_dbus_method.return_value.side_effect = dbus.DBusException(
                'No reply', name='org.freedesktop.DBus.Error.NoReply')
            with self.assertRaises(errors.TimeoutException):
                DeviceManager()

    def test_other_errors_pass_through(self):
        error = dbus.DBusException('Access denied', name='org.freedesktop.DBus.Error.AccessDenied')
        self.methods.getEffect.side_effect = error
        with self.assertRaises(errors.DBusException) as raised:
            _ = self.mouse.fx.effect
        self.assertIs(raised.exception, error)

    def test_daemon_not_found(self):
        with patch('dbus.SessionBus') as bus:
            bus.return_value.get_object.side_effect = dbus.DBusException('Service unknown')
            with self.assertRaises(DaemonNotFound):
                DeviceManager()
