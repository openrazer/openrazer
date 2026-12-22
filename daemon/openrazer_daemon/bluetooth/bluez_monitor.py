# SPDX-License-Identifier: GPL-2.0-or-later

"""
Follow BlueZ as Razer mice connect and disconnect.

Pairing and connecting stay with the desktop's Bluetooth settings.
"""

import logging
import re

import dbus

from openrazer_daemon.bluetooth.vendor_channel import BLUEZ, GATT_CHARACTERISTIC, VendorChannel

DEVICE_INTERFACE = 'org.bluez.Device1'
MODALIAS = re.compile(r'^usb:v(?P<vendor>[0-9A-F]{4})p(?P<product>[0-9A-F]{4})', re.IGNORECASE)


def vendor_and_product(modalias):
    match = MODALIAS.match(modalias)
    if match is None:
        return None
    return int(match['vendor'], 16), int(match['product'], 16)


class BluetoothMouseMonitor:
    """
    A mouse is ready once BlueZ has resolved its GATT services, and gone once
    they are no longer resolved.
    """

    def __init__(self, models, mouse_connected, mouse_disconnected):
        self._models = models
        self._mouse_connected = mouse_connected
        self._mouse_disconnected = mouse_disconnected
        self._logger = logging.getLogger('razer.bluetooth')
        self._system_bus = dbus.SystemBus()
        self._system_bus.add_signal_receiver(
            self._device_properties_changed, signal_name='PropertiesChanged', dbus_interface='org.freedesktop.DBus.Properties',
            bus_name=BLUEZ, arg0=DEVICE_INTERFACE, path_keyword='device_path')
        self._add_connected_mice()

    def _add_connected_mice(self):
        try:
            objects = self._managed_objects()
        except dbus.DBusException as error:
            self._logger.info('BlueZ is not running, waiting for it: %s', error.get_dbus_message())
            return
        for path, interfaces in objects.items():
            if interfaces.get(DEVICE_INTERFACE, {}).get('ServicesResolved', False):
                self._add_mouse(path, objects)

    def _device_properties_changed(self, _interface, changed, _invalidated, device_path):
        if 'ServicesResolved' not in changed:
            return
        if changed['ServicesResolved']:
            self._add_mouse(device_path, self._managed_objects())
        else:
            self._mouse_disconnected(device_path)

    def _add_mouse(self, device_path, objects):
        device = objects[device_path][DEVICE_INTERFACE]
        model = self._models.get(vendor_and_product(str(device.get('Modalias', ''))))
        if model is None:
            return
        characteristic_paths = {str(interfaces[GATT_CHARACTERISTIC]['UUID']): path for path, interfaces in objects.items()
                                if path.startswith(device_path + '/') and GATT_CHARACTERISTIC in interfaces}
        try:
            channel = VendorChannel(self._system_bus, characteristic_paths)
        except (KeyError, dbus.DBusException) as error:
            self._logger.warning('Cannot talk to %s: %s', model.BLUETOOTH_NAME, error)
            return
        self._mouse_connected(device_path, model, channel)

    def _managed_objects(self):
        object_manager = dbus.Interface(self._system_bus.get_object(BLUEZ, '/'), 'org.freedesktop.DBus.ObjectManager')
        return object_manager.GetManagedObjects()
