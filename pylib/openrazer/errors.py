# SPDX-License-Identifier: GPL-2.0-or-later

"""Exceptions from calls to the OpenRazer daemon.

Catch TimeoutException or InvalidArgument before DBusException. The latter
also covers unclassified bus errors and remains compatible with dbus-python
exception handlers. Local argument validation still raises ValueError.
"""

from dbus.exceptions import DBusException as DBusException  # type: ignore


class TimeoutException(DBusException):  # type: ignore[misc]
    """The device timed out or the daemon did not reply in time."""


class InvalidArgument(DBusException):  # type: ignore[misc]
    """The remote method rejected its arguments (InvalidArgs)."""
