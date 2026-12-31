# SPDX-License-Identifier: GPL-2.0-or-later

from collections.abc import Callable
from typing import Any

import dbus  # type: ignore
from openrazer.errors import DBusException, InvalidArgument, TimeoutException


_ERRORS: dict[str, type[TimeoutException] | type[InvalidArgument]] = {
    'org.freedesktop.DBus.Python.TimeoutError': TimeoutException,
    'org.freedesktop.DBus.Error.Timeout': TimeoutException,
    'org.freedesktop.DBus.Error.TimedOut': TimeoutException,
    'org.freedesktop.DBus.Error.NoReply': TimeoutException,
    'org.freedesktop.DBus.Error.InvalidArgs': InvalidArgument,
}


class Interface(dbus.Interface):  # type: ignore[misc]
    """Translate errors from synchronous daemon methods at the client boundary."""

    def __getattr__(self, member: str) -> Callable[..., Any]:
        method = super().__getattr__(member)

        def call(*args: Any, **kwargs: Any) -> Any:
            try:
                return method(*args, **kwargs)
            except DBusException as error:
                name = error.get_dbus_name()
                exception = _ERRORS.get(name)
                if exception is None:
                    raise
                raise exception(*error.args, name=name) from error

        return call
