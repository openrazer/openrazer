# SPDX-License-Identifier: GPL-2.0-or-later

"""
Module for kraken methods
"""
from openrazer_daemon.dbus_services import endpoint


@endpoint('razer.device.lighting.kraken', 'setCustom', in_sig='ai')
def set_custom_kraken(self, rgbi):
    """
    Set custom colour on kraken

    :return: List of args used for breathing effect
    :rtype: int
    """
    self.logger.debug("DBus call set custom")

    driver_path = self.get_driver_path('matrix_effect_custom')

    if len(rgbi) not in (3, 4):
        raise ValueError("List must be of 3 or 4 bytes")

    # DodgyCoding
    rgbi_list = list(rgbi)
    for index, item in enumerate(list(rgbi)):
        item = int(item)

        if item < 0:
            rgbi_list[index] = 0
        elif item > 255:
            rgbi_list[index] = 255
        else:
            rgbi_list[index] = item

    with open(driver_path, 'wb') as driver_file:
        driver_file.write(bytes(rgbi_list))


@endpoint('razer.device.audio.equalizer', 'getHeadphoneEQ', out_sig='ai')
def get_headphone_eq(self):
    """
    Get the equaliser of the headphones

    :return: Gain of each band in dB, from the lowest to the highest frequency
    :rtype: list of int
    """
    self.logger.debug("DBus call get_headphone_eq")

    driver_path = self.get_driver_path('headphone_eq')

    with open(driver_path, 'r') as driver_file:
        return [int(gain) for gain in driver_file.read().split()]


@endpoint('razer.device.audio.equalizer', 'setHeadphoneEQ', in_sig='ai')
def set_headphone_eq(self, gains):
    """
    Set the equaliser of the headphones

    :param gains: Gain of each band in dB, from the lowest to the highest frequency
    :type gains: list of int
    """
    self.logger.debug("DBus call set_headphone_eq")

    driver_path = self.get_driver_path('headphone_eq')

    with open(driver_path, 'w') as driver_file:
        driver_file.write(' '.join(str(int(gain)) for gain in gains))


@endpoint('razer.device.audio.headphone', 'getSidetone', out_sig='i')
def get_sidetone(self):
    """
    Get how loud the headphones play the voice of their user

    :return: Level, 0 is off
    :rtype: int
    """
    self.logger.debug("DBus call get_sidetone")

    driver_path = self.get_driver_path('sidetone')

    with open(driver_path, 'r') as driver_file:
        return int(driver_file.read().strip())


@endpoint('razer.device.audio.headphone', 'setSidetone', in_sig='i')
def set_sidetone(self, level):
    """
    Set how loud the headphones play the voice of their user

    :param level: Level, 0 is off
    :type level: int
    """
    self.logger.debug("DBus call set_sidetone")

    driver_path = self.get_driver_path('sidetone')

    with open(driver_path, 'w') as driver_file:
        driver_file.write(str(int(level)))
