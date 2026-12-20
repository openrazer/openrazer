# A mouse paired to a keyboard's receiver

Razer's HyperSpeed receivers can carry a keyboard and a mouse at once, but have
only one USB id. OpenRazer then shows the keyboard and not the mouse
([#1892](https://github.com/openrazer/openrazer/issues/1892)).

`openrazer-receiver.service` asks the receiver what is paired to it and presents
the mouse as a virtual device. `razermouse` drives that with the code it already
has for the model, so the daemon and Polychromatic show an ordinary mouse.

Tested with one setup: a DeathAdder V2 X HyperSpeed (`1532:009C`) on the
receiver of a DeathStalker V2 Pro TKL (`1532:0296`), Linux 7.3, with the
drivers of 3.12.5 and daemon 3.12.4.
Other receivers have to be added to `RECEIVERS` and tested. A keyboard on a
mouse's receiver isn't supported.

## Install

`make receiver_install` installs the service for packaging. Then:

    systemctl enable --now openrazer-receiver.service

## Good to know

- On first sight of a mouse, openrazer-daemon sets its own defaults: 1800 DPI
  and a poll rate of 500 Hz.
- razerkbd and this service share the receiver. Both check that an answer is
  theirs and ask again if not. A program that queries the keyboard without pause
  makes mouse settings slow (up to 1.6 s measured), not wrong.

## Tests

    python3 -m unittest discover receiver
