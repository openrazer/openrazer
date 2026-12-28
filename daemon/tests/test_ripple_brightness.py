# SPDX-License-Identifier: GPL-2.0-or-later

import unittest
from types import SimpleNamespace
from unittest.mock import Mock, patch

from openrazer_daemon.misc import ripple_effect


class RippleBrightnessTest(unittest.TestCase):
    def test_brightness_preserves_ripple_and_key_tracking(self):
        keyboard = Mock(key_manager=SimpleNamespace(temp_key_store_state=False))
        with patch.object(ripple_effect, 'RippleEffectThread') as thread_type:
            thread = thread_type.return_value
            thread.is_alive.return_value = False
            manager = ripple_effect.RippleManager(keyboard, 0)
            self.addCleanup(manager.close)

        manager.notify(('effect', keyboard, 'setRipple', 40, 71, 119, 0.03))
        self.assertTrue(keyboard.key_manager.temp_key_store_state)

        for source in (keyboard, object()):
            manager.notify(('effect', source, 'setBrightness', 25))
            self.assertTrue(keyboard.key_manager.temp_key_store_state)
        thread.enable.assert_called_once_with((40, 71, 119), 0.03)
        thread.disable.assert_not_called()

        manager.notify(('effect', keyboard, 'setCustom'))
        thread.disable.assert_called_once_with()
        self.assertFalse(keyboard.key_manager.temp_key_store_state)
