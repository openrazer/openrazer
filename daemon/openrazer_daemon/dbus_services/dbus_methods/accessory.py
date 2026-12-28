# SPDX-License-Identifier: GPL-2.0-or-later

"""
Module for accessory methods
"""
from openrazer_daemon.dbus_services import endpoint


@endpoint('razer.device.lighting.chroma', 'getHardwareEffectState', out_sig='sayii')
def get_hardware_effect_state(self):
    """Read the active hardware effect, its colors, speed and direction."""
    with open(self.get_driver_path('matrix_effect_state'), 'r') as driver_file:
        state = bytes.fromhex(driver_file.read())

    if len(state) < 4 or len(state) != 4 + 3 * state[3]:
        raise ValueError('Invalid matrix effect state')

    effect_id, direction, speed, color_count = state[:4]
    if effect_id == 0x02:
        effect = {0: 'breathRandom', 1: 'breathSingle', 2: 'breathDual'}.get(color_count, 'unknown')
    elif effect_id == 0x07:
        effect = {0: 'starlightRandom', 1: 'starlightSingle', 2: 'starlightDual'}.get(color_count, 'unknown')
    else:
        effect = {0x00: 'none', 0x01: 'static', 0x03: 'spectrum', 0x04: 'wave',
                  0x08: 'custom', 0x09: 'fire'}.get(effect_id, 'unknown')

    effect_speed = speed if effect_id in (0x04, 0x07) else 0
    wave_direction = direction if effect_id == 0x04 else 0
    return effect, state[4:], effect_speed, wave_direction


@endpoint('razer.device.lighting.chroma', 'setFire', in_sig='yyy')
def set_fire_effect(self, red, green, blue):
    """Set the native Fire effect to the given RGB color."""
    color = bytes([red, green, blue])
    with open(self.get_driver_path('matrix_effect_fire'), 'wb') as driver_file:
        driver_file.write(color)

    self.set_persistence('backlight', 'effect', 'fire')
    self.zone['backlight']['colors'][0:3] = color
    self.send_effect_event('setFire', red, green, blue)


@endpoint('razer.device.lighting.chroma', 'setWaveWithSpeed', in_sig='ii')
def set_wave_effect_with_speed(self, direction, speed):
    """Set a native Wave effect, with lower speed values moving faster."""
    if direction not in self.WAVE_DIRS:
        raise ValueError(f'Wave direction must be one of {self.WAVE_DIRS}')

    min_speed, max_speed = self.WAVE_SPEED_RANGE
    if not min_speed <= speed <= max_speed:
        raise ValueError(f'Wave speed must be between {min_speed} and {max_speed}')

    with open(self.get_driver_path('matrix_effect_wave'), 'w') as driver_file:
        driver_file.write(f'{direction} {speed}')

    self.set_persistence('backlight', 'effect', 'wave')
    self.set_persistence('backlight', 'wave_dir', int(direction))
    self.set_persistence('backlight', 'wave_speed', int(speed))
    self.send_effect_event('setWaveWithSpeed', direction, speed)


@endpoint('razer.device.misc.mug', 'isMugPresent', out_sig='b')
def is_mug_present(self):
    """
    Get if the mug is present

    :return: True if there's a mug
    :rtype: bool
    """
    self.logger.debug("DBus call is_mug_present")

    driver_path = self.get_driver_path('is_mug_present')

    with open(driver_path, 'r') as driver_file:
        return int(driver_file.read().strip()) == 1
