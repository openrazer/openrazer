# SPDX-License-Identifier: GPL-2.0-or-later

"""Classic monochrome LED effects for the Razer Naga 2014."""

from openrazer_daemon.dbus_services import endpoint


def _set_naga2014_rgb_effect(self, zone, driver_attribute, effect, event_name, red, green, blue):
    if event_name is not None:
        self.send_effect_event(event_name, red, green, blue)
    self.set_persistence(zone, "effect", effect)
    self.zone[zone]["colors"][0:3] = int(red), int(green), int(blue)

    driver_path = self.get_driver_path(driver_attribute)
    with open(driver_path, 'wb') as driver_file:
        driver_file.write(bytes([red, green, blue]))


def _set_naga2014_breath_mono(self, zone, driver_attribute):
    self.send_effect_event('setBreathMono')
    self.set_persistence(zone, "effect", 'breathMono')

    driver_path = self.get_driver_path(driver_attribute)
    with open(driver_path, 'wb') as driver_file:
        driver_file.write(b'1')


@endpoint('razer.device.lighting.logo', 'setLogoStatic', in_sig='yyy')
def naga2014_set_logo_static(self, red, green, blue):
    """Set the logo to classic static mode."""
    _set_naga2014_rgb_effect(self, 'logo', 'logo_matrix_effect_static', 'static', 'setStatic', red, green, blue)


@endpoint('razer.device.lighting.logo', 'setLogoBlinking', in_sig='yyy')
def naga2014_set_logo_blinking(self, red, green, blue):
    """Set the logo to classic blinking mode."""
    _set_naga2014_rgb_effect(self, 'logo', 'logo_matrix_effect_blinking', 'blinking', 'setBlinking', red, green, blue)


@endpoint('razer.device.lighting.logo', 'setLogoBreathMono')
def naga2014_set_logo_breath_mono(self):
    """Set the logo to monochrome breathing mode."""
    _set_naga2014_breath_mono(self, 'logo', 'logo_matrix_effect_breath')


@endpoint('razer.device.lighting.scroll', 'setScrollStatic', in_sig='yyy')
def naga2014_set_scroll_static(self, red, green, blue):
    """Set the scroll wheel to classic static mode."""
    _set_naga2014_rgb_effect(self, 'scroll', 'scroll_matrix_effect_static', 'static', 'setStatic', red, green, blue)


@endpoint('razer.device.lighting.scroll', 'setScrollBlinking', in_sig='yyy')
def naga2014_set_scroll_blinking(self, red, green, blue):
    """Set the scroll wheel to classic blinking mode."""
    _set_naga2014_rgb_effect(self, 'scroll', 'scroll_matrix_effect_blinking', 'blinking', 'setBlinking', red, green, blue)


@endpoint('razer.device.lighting.scroll', 'setScrollBreathMono')
def naga2014_set_scroll_breath_mono(self):
    """Set the scroll wheel to monochrome breathing mode."""
    _set_naga2014_breath_mono(self, 'scroll', 'scroll_matrix_effect_breath')


@endpoint('razer.device.lighting.backlight', 'setBacklightStatic', in_sig='yyy')
def naga2014_set_backlight_static(self, red, green, blue):
    """Set the reticle backlight to classic static mode."""
    _set_naga2014_rgb_effect(self, 'backlight', 'backlight_matrix_effect_static', 'static', 'setStatic', red, green, blue)


@endpoint('razer.device.lighting.backlight', 'setBacklightBlinking', in_sig='yyy')
def naga2014_set_backlight_blinking(self, red, green, blue):
    """Set the reticle backlight to classic blinking mode."""
    _set_naga2014_rgb_effect(self, 'backlight', 'backlight_matrix_effect_blinking', 'blinking', 'setBlinking', red, green, blue)


@endpoint('razer.device.lighting.backlight', 'setBacklightBreathMono')
def naga2014_set_backlight_breath_mono(self):
    """Set the reticle backlight to monochrome breathing mode."""
    _set_naga2014_breath_mono(self, 'backlight', 'backlight_matrix_effect_breath')
