# SPDX-License-Identifier: GPL-2.0-or-later

"""
Contains the functions and classes to perform ripple effects
"""
import datetime
import logging
import math
import threading
import time

# pylint: disable=import-error
from openrazer_daemon.keyboard import KeyboardColour


class RippleEffectThread(threading.Thread):
    """
    Ripple thread.

    This thread contains the run loop which performs all the circle calculations and generating of the binary payload
    """

    def __init__(self, parent, device_number):
        super().__init__()

        self._logger = logging.getLogger('razer.device{0}.ripplethread'.format(device_number))
        self._parent = parent

        self._colour = (0, 255, 0)
        self._background = None
        self._frame_lock = threading.Lock()
        self._refresh_rate = 0.040

        self._shutdown = False
        self._active = False

        self._rows, self._cols = self._parent._parent.MATRIX_DIMS

        self._keyboard_grid = KeyboardColour(self._rows, self._cols)

    @property
    def shutdown(self):
        """
        Get the shutdown flag
        """
        return self._shutdown

    @shutdown.setter
    def shutdown(self, value):
        """
        Set the shutdown flag

        :param value: Shutdown
        :type value: bool
        """
        self._shutdown = value

    @property
    def active(self):
        """
        Get if the thread is active

        :return: Active
        :rtype: bool
        """
        return self._active

    @property
    def key_list(self):
        """
        Get key list

        :return: Key list
        :rtype: list
        """
        return self._parent.key_list

    def enable(self, colour, refresh_rate, background=None):
        """
        Enable the ripple effect

        If the colour tuple contains None then it will set the ripple to random colours
        :param colour: Colour tuple like (0, 255, 255)
        :type colour: tuple

        :param refresh_rate: Refresh rate in seconds
        :type refresh_rate: float
        :param background: Initial RGB colour for filled ripples, or None for rings
        """
        with self._frame_lock:
            self._colour = None if colour[0] is None else colour
            self._background = background
            self._last_fill = background
            self._idle = False
            self._refresh_rate = refresh_rate
            self._active = True

    def disable(self):
        """Wait for any pending frame before handing off to another effect."""
        with self._frame_lock:
            self._active = False
            self._background = None

    def render_frame(self, keys, now):
        """Draw ordinary rings or fill each LED with the newest wave to reach it."""
        fill = self._background is not None
        has_logo = (self._rows, self._cols) == (6, 22)
        expiry = datetime.timedelta(seconds=2)
        waves = []
        for end_time, (row, col), colour in keys:
            radius = (now - (end_time - expiry)).total_seconds() * 24
            if fill:
                # A completed wave replaces the background and hides all older waves.
                far_row = max(row, self._rows - 1 + has_logo - row)
                far_col = max(col, self._cols - 1 - col)
                if radius >= math.hypot(far_row, far_col):
                    self._background = colour
                    waves.clear()
                    continue
            waves.append((row, col, radius, self._colour or colour))

        if fill:
            if keys:
                self._last_fill = keys[-1][2]
            else:
                # The event list may expire between frames, e.g. during suspend.
                self._background = self._last_fill
            waves.reverse()

        for row in range(self._rows):
            for col in range(self._cols):
                # The logo at (0, 20) is physically below the keyboard.
                y, x = (6, 11) if has_logo and (row, col) == (0, 20) else (row, col)
                pixel = self._background or (0, 0, 0)
                for key_row, key_col, radius, colour in waves:
                    distance = math.hypot(key_row - y, key_col - x)
                    if distance <= radius and (fill or distance >= radius - 2):
                        pixel = colour
                        break
                self._keyboard_grid.set_key_colour(row, col, pixel)

    def run(self):
        """Render and submit one frame per refresh interval."""
        while not self._shutdown:
            with self._frame_lock:
                if self._active:
                    keys = self.key_list
                    # A filled matrix stays lit without continuous USB writes.
                    if keys or not self._idle:
                        self.render_frame(keys, datetime.datetime.now())
                        self._parent.set_rgb_matrix(self._keyboard_grid.get_total_binary())
                        self._parent.refresh_keyboard()
                        self._idle = self._background is not None and not keys
            time.sleep(self._refresh_rate)


class RippleManager(object):
    """
    Class which manages the overall process of performing a ripple effect
    """

    def __init__(self, parent, device_number):
        self._logger = logging.getLogger('razer.device{0}.ripplemanager'.format(device_number))
        self._parent = parent
        self._parent.register_observer(self)

        self._is_closed = False
        self._fill = False

        self._ripple_thread = RippleEffectThread(self, device_number)
        self._ripple_thread.start()

    @property
    def key_list(self):
        """
        Get the list of keys from the key manager

        :return: List of tuples (expire_time, (key_row, key_col), random_colour)
        :rtype: list of tuple
        """
        result = []
        if hasattr(self._parent, 'key_manager'):
            result = self._parent.key_manager.temp_key_store

        return result

    def set_rgb_matrix(self, payload):
        """
        Set the LED matrix on the keyboard

        :param payload: Binary payload
        :type payload: bytes
        """
        self._parent._set_key_row(payload)

    def refresh_keyboard(self):
        """
        Refresh the keyboard
        """
        self._parent._set_custom_effect()

    def notify(self, msg):
        """
        Receive notificatons from the device (we only care about effects)

        :param msg: Notification
        :type msg: tuple
        """
        if not isinstance(msg, tuple):
            self._logger.warning("Got msg that was not a tuple")
        elif msg[0] == 'effect':
            # We have a message directed at us
            # MSG format
            #  0         1       2             3
            # ('effect', Device, 'effectName', 'effectparams'...)
            # Device is the device the msg originated from (could be parent device)
            if msg[2] == 'setBrightness' and self._fill:
                return

            keys = self._parent.key_manager
            self._ripple_thread.disable()
            keys.temp_key_store_state = False
            was_filled = self._fill
            self._fill = (msg[2] == 'setRipple' and msg[3] is None and
                          self._parent.config.getboolean('General', 'ripple_fill', fallback=False))
            background = None
            if self._fill:
                background = tuple(self._parent.zone['backlight']['colors'][:3])
                if not any(background):
                    background = (128, 0, 255)
            if was_filled or self._fill:
                keys.reset_ripples(background)
            if msg[2] == 'setRipple':
                keys.temp_key_store_state = True
                self._ripple_thread.enable(msg[3:6], msg[6], background)

    def close(self):
        """
        Close the manager, stop ripple thread
        """
        if not self._is_closed:
            self._logger.debug("Closing Ripple Manager")
            self._is_closed = True

            self._ripple_thread.shutdown = True
            self._ripple_thread.join(timeout=2)
            if self._ripple_thread.is_alive():
                self._logger.error("Could not stop RippleEffect thread")

    def __del__(self):
        self.close()
