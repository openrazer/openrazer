# SPDX-License-Identifier: GPL-2.0-or-later

"""
Laptop fan methods (razer.device.fan)

The kernel driver exposes the fans as a hwmon device ("razer_blade") below the
device's sysfs directory:

  fanN_input   current speed (RPM)
  fanN_target  manual target (RPM)
  pwm1_enable  1 = manual, 2 = automatic

Manual mode in the driver is a lease: if no manual write happens within its
fan_manual_timeout (30 s by default), the driver switches the fans back to
automatic. While manual mode is selected through the daemon, a keep-alive
thread re-writes the targets every few seconds, so manual mode lasts exactly as
long as the daemon is alive and wants it.
"""

import glob
import os
import threading

from openrazer_daemon.dbus_services import endpoint

# Renew well inside the driver's 30 s default lease
FAN_KEEPALIVE_INTERVAL = 10


def _fan_hwmon_path(self, filename):
    """
    Path of a file in the device's fan hwmon directory
    """
    for name_file in glob.glob(os.path.join(self.get_driver_path('hwmon'), 'hwmon*', 'name')):
        with open(name_file, 'r') as f:
            if f.read().strip() == 'razer_blade':
                return os.path.join(os.path.dirname(name_file), filename)
    raise FileNotFoundError("Fan hwmon device not found for this device (is the kernel driver up to date?)")


def _fan_read_int(self, filename):
    with open(_fan_hwmon_path(self, filename), 'r') as f:
        return int(f.read().strip())


def _fan_write_int(self, filename, value):
    with open(_fan_hwmon_path(self, filename), 'w') as f:
        f.write(str(int(value)))


def _fan_keepalive_stop(self):
    keepalive = getattr(self, '_fan_keepalive', None)
    if keepalive is not None:
        keepalive[0].set()
        self._fan_keepalive = None


def _fan_keepalive_start(self):
    """
    Renew the driver's manual-mode lease until stopped. Re-writing a target
    while in manual mode renews it.
    """
    _fan_keepalive_stop(self)
    stop = threading.Event()

    def run():
        while not stop.wait(FAN_KEEPALIVE_INTERVAL):
            try:
                if _fan_read_int(self, 'pwm1_enable') != 1:
                    # Switched to automatic outside the daemon
                    self.logger.info("Fans no longer in manual mode, stopping keep-alive")
                    return
                for fan in range(1, self.FAN_COUNT + 1):
                    _fan_write_int(self, 'fan{0}_target'.format(fan), _fan_read_int(self, 'fan{0}_target'.format(fan)))
            except OSError as e:
                self.logger.warning("Fan keep-alive failed: %s", e)

    thread = threading.Thread(target=run, name='fan-keepalive', daemon=True)
    self._fan_keepalive = (stop, thread)
    thread.start()


def fan_close(self):
    """
    Called when the device is closed: stop renewing, and hand the fans back to
    automatic rather than waiting for the lease to run out
    """
    _fan_keepalive_stop(self)
    try:
        if _fan_read_int(self, 'pwm1_enable') == 1:
            _fan_write_int(self, 'pwm1_enable', 2)
    except OSError:
        pass


def _check_fan(self, fan):
    if not 1 <= int(fan) <= self.FAN_COUNT:
        raise ValueError("Fan {0} does not exist, this device has {1} fans".format(fan, self.FAN_COUNT))


@endpoint('razer.device.fan', 'getFanCount', out_sig='i')
def get_fan_count(self):
    """
    Get the number of fans

    :return: Number of fans
    :rtype: int
    """
    self.logger.debug("DBus call get_fan_count")

    return self.FAN_COUNT


@endpoint('razer.device.fan', 'getFanSpeeds', out_sig='ai')
def get_fan_speeds(self):
    """
    Get the current speed of every fan, as reported by the laptop

    :return: Speed of fan 1, fan 2, ... in RPM
    :rtype: list of int
    """
    self.logger.debug("DBus call get_fan_speeds")

    return [_fan_read_int(self, 'fan{0}_input'.format(fan)) for fan in range(1, self.FAN_COUNT + 1)]


@endpoint('razer.device.fan', 'getFanTargets', out_sig='ai')
def get_fan_targets(self):
    """
    Get the manual target of every fan

    :return: Target of fan 1, fan 2, ... in RPM
    :rtype: list of int
    """
    self.logger.debug("DBus call get_fan_targets")

    return [_fan_read_int(self, 'fan{0}_target'.format(fan)) for fan in range(1, self.FAN_COUNT + 1)]


@endpoint('razer.device.fan', 'setFanTarget', in_sig='ii')
def set_fan_target(self, fan, rpm):
    """
    Set the manual target of one fan. Used in manual mode; the driver clamps
    it to the range from getFanTargetRange and rounds it to 100 RPM.

    :param fan: Fan number, starting at 1
    :type fan: int

    :param rpm: Target speed in RPM
    :type rpm: int
    """
    self.logger.debug("DBus call set_fan_target")

    _check_fan(self, fan)
    _fan_write_int(self, 'fan{0}_target'.format(int(fan)), rpm)


@endpoint('razer.device.fan', 'getFanTargetRange', out_sig='ai')
def get_fan_target_range(self):
    """
    Get the range of manual fan targets the laptop accepts

    :return: [minimum, maximum] in RPM
    :rtype: list of int
    """
    self.logger.debug("DBus call get_fan_target_range")

    return list(self.FAN_RPM_RANGE)


@endpoint('razer.device.fan', 'getFanMode', out_sig='s')
def get_fan_mode(self):
    """
    Get the fan mode

    :return: "auto" or "manual"
    :rtype: str
    """
    self.logger.debug("DBus call get_fan_mode")

    return 'manual' if _fan_read_int(self, 'pwm1_enable') == 1 else 'auto'


@endpoint('razer.device.fan', 'setFanMode', in_sig='s')
def set_fan_mode(self, mode):
    """
    Set the fan mode. In manual mode the fans run at their targets for as long
    as the daemon keeps running; if it stops, the driver returns them to
    automatic within its lease timeout.

    :param mode: "auto" or "manual"
    :type mode: str
    """
    self.logger.debug("DBus call set_fan_mode")

    if mode == 'manual':
        _fan_write_int(self, 'pwm1_enable', 1)
        _fan_keepalive_start(self)
    elif mode == 'auto':
        _fan_keepalive_stop(self)
        _fan_write_int(self, 'pwm1_enable', 2)
    else:
        raise ValueError("Fan mode must be 'auto' or 'manual', not {0!r}".format(mode))
