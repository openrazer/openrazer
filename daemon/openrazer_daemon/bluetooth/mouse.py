# SPDX-License-Identifier: GPL-2.0-or-later

"""
Serve a Razer mouse that is connected over Bluetooth with the same D-Bus API as over USB.

Each mouse model is a class in openrazer_daemon.hardware, and its METHODS list
the features of the mouse by name. Over Bluetooth, the daemon serves the
features it can reach through Razer's vendor protocol instead of the kernel
driver.

The mouse keeps its own settings, so these devices have no daemon persistence
and nothing to restore on reconnect or resume.
"""

import functools
import logging
import math

import dbus.service

from openrazer_daemon.bluetooth import vendor_protocol
from openrazer_daemon.bluetooth.vendor_protocol import CommandRejected, DpiStage, DpiStageTable, ReplyStatus
from openrazer_daemon.dbus_services.dbus_methods import endpoints_by_feature
from openrazer_daemon.dbus_services.service import DBusService
from openrazer_daemon.misc.battery_notifier import BatteryManager

BLUETOOTH_VENDOR_ID = 0x068E
MISC = 'razer.device.misc'


def bluetooth_models(device_classes):
    return {(BLUETOOTH_VENDOR_ID, model.BLUETOOTH_PID): model for model in device_classes if model.BLUETOOTH_PID is not None}


@functools.cache
def bluetooth_mouse_class(model):
    """
    D-Bus methods are added to the class of a device, so each model needs a class of its own.
    """
    return type(model.__name__ + 'Bluetooth', (BluetoothMouse,), {'MODEL': model, 'DPI_MAX': model.DPI_MAX, 'HAS_MATRIX': model.HAS_MATRIX})


class BluetoothMouse(DBusService):
    MODEL: type
    DPI_MAX: int
    HAS_MATRIX: bool
    DPI_MIN = 100
    IDLE_TIME_RANGE_SECONDS = range(60, 901)

    # The daemon saves and restores the settings of the features in METHODS, but the mouse keeps its own.
    METHODS = []
    ZONES = ()

    ALWAYS_SERVED = ('get_firmware', 'get_device_name', 'has_matrix', 'version')
    SHARED_WITH_USB = ('has_matrix', 'get_device_type_mouse', 'max_dpi')
    SERVED_OVER_BLUETOOTH = ('get_firmware', 'get_device_name', 'version', 'get_dpi_xy', 'set_dpi_xy', 'get_dpi_stages', 'set_dpi_stages',
                             'get_battery', 'is_charging', 'get_idle_time', 'set_idle_time', 'get_low_battery_threshold', 'set_low_battery_threshold')

    def __init__(self, channel, config, driver_version):
        self._channel = channel
        self._driver_version = driver_version
        self.serial = vendor_protocol.decode_text(channel.read(vendor_protocol.SERIAL_NUMBER))
        self.storage_name = self.serial
        self.additional_interfaces = []
        self.effect_sync = False
        self.logger = logging.getLogger('razer.bluetooth.' + self.serial)
        super().__init__('/org/razer/device/' + self.serial)
        self._serve_features()
        self._battery_manager = None
        if 'get_battery' in self.features():
            self._battery_manager = BatteryManager(self, self.serial, self.MODEL.BLUETOOTH_NAME)
            self._battery_manager.active = config.getboolean('Startup', 'battery_notifier', fallback=False)
            self._battery_manager.frequency = config.getint('Startup', 'battery_notifier_freq', fallback=10 * 60)
            self._battery_manager.percent = config.getint('Startup', 'battery_notifier_percent', fallback=33)

    @classmethod
    def features(cls):
        available = cls.SHARED_WITH_USB + cls.SERVED_OVER_BLUETOOTH
        return [feature for feature in dict.fromkeys(cls.ALWAYS_SERVED + tuple(cls.MODEL.METHODS)) if feature in available]

    def _serve_features(self):
        endpoints = endpoints_by_feature()
        for feature in self.features():
            endpoint = endpoints[feature]
            implementation = endpoint if feature in self.SHARED_WITH_USB else getattr(type(self), feature)
            self.add_dbus_method(endpoint.interface, endpoint.name, implementation, endpoint.in_sig, endpoint.out_sig, endpoint.byte_arrays)

    def register_parent(self, parent):
        pass

    def notify(self, msg):
        pass

    def suspend_device(self):
        pass

    def resume_device(self):
        pass

    def close(self):
        if self._battery_manager is not None:
            self._battery_manager.close()
        self._channel.close()

    @dbus.service.method(MISC, out_signature='s')
    def getSerial(self):
        return self.serial

    @dbus.service.method(MISC, out_signature='ai')
    def getVidPid(self):
        return [BLUETOOTH_VENDOR_ID, self.MODEL.BLUETOOTH_PID]

    @dbus.service.method(MISC, out_signature='s')
    def getDeviceImage(self):
        return self.MODEL.DEVICE_IMAGE or ''

    def version(self):
        return self._driver_version

    def get_device_name(self):
        return self.MODEL.BLUETOOTH_NAME

    def get_firmware(self):
        major, minor = self._channel.read(vendor_protocol.FIRMWARE_VERSION)[:2]
        return f'v{major}.{minor}'

    def get_battery(self):
        return self._channel.read(vendor_protocol.BATTERY_LEVEL)[0] / 255 * 100

    def is_charging(self):
        """
        A mouse without a charging state, such as one that runs on AA batteries, rejects the command and never charges.
        """
        try:
            return self._channel.read(vendor_protocol.CHARGING_STATUS)[0] == 0x01
        except CommandRejected as rejection:
            if rejection.status != ReplyStatus.NOT_SUPPORTED:
                raise
            return False

    def get_idle_time(self):
        return int.from_bytes(self._channel.read(vendor_protocol.IDLE_TIME), 'little')

    def set_idle_time(self, seconds):
        if seconds not in self.IDLE_TIME_RANGE_SECONDS:
            raise ValueError(f'Idle time must be {self.IDLE_TIME_RANGE_SECONDS.start} to {self.IDLE_TIME_RANGE_SECONDS.stop - 1} seconds')
        self._channel.write(vendor_protocol.IDLE_TIME, int(seconds).to_bytes(2, 'little'))

    def get_low_battery_threshold(self):
        return round(self._channel.read(vendor_protocol.LOW_BATTERY_THRESHOLD)[0] / 255 * 100)

    def set_low_battery_threshold(self, percent):
        if not 0 <= percent <= 100:
            raise ValueError('Low battery threshold must be 0 to 100 percent')
        self._channel.write(vendor_protocol.LOW_BATTERY_THRESHOLD, bytes([math.floor(percent / 100 * 255)]))

    def get_dpi_xy(self):
        dpi = vendor_protocol.decode_dpi(self._channel.read(vendor_protocol.DPI))
        return [dpi.x, dpi.y]

    def set_dpi_xy(self, x, y):
        self._require_supported_dpi(x, y)
        self._channel.write(vendor_protocol.DPI, vendor_protocol.encode_dpi(x, y))

    def get_dpi_stages(self):
        table = self._read_dpi_stage_table()
        return (table.active_stage, [(stage.x, stage.y) for stage in table.stages])

    def set_dpi_stages(self, active_stage, stages):
        for x, y in stages:
            self._require_supported_dpi(x, y)
        edited = self._read_dpi_stage_table().with_stages(active_stage, [DpiStage(int(x), int(y)) for x, y in stages])
        self._channel.write(vendor_protocol.DPI_STAGES, bytes(edited))

    def _read_dpi_stage_table(self):
        return DpiStageTable(self._channel.read(vendor_protocol.DPI_STAGES))

    def _require_supported_dpi(self, x, y):
        if not (self.DPI_MIN <= x <= self.DPI_MAX and self.DPI_MIN <= y <= self.DPI_MAX):
            raise ValueError(f'DPI must be {self.DPI_MIN} to {self.DPI_MAX} on both axes')
