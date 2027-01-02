# Validation record

Tested on 2026-10-27, Arch Linux, kernel `7.2.11-arch1-1`, physical
BlackShark V2 HyperSpeed headset and receiver, both reporting firmware
`v1.7.0.0`. Base: OpenRazer master
`477f4d6d3ab7e9deb6310d5bd3742560c5cbe80d`; the branch was explicitly rebased
onto that commit after fetching current master.

## Software checks

Passed:

- All five modules built with `make driver KCFLAGS='-Wall -Werror' W=1`.
  Kbuild reports the existing shared `compat.o` multiple-module warning; there
  were no compiler warnings or errors.
- Upstream `check-astyle-formatting.sh`, `check-autopep8-formatting.sh`,
  `check-pylint.sh`, `test-mypy.sh`, `test-vermin.sh`,
  `test-hex-casing.sh`, and `test-auto-generate.sh`.
- Upstream `test-daemon.sh` with all 276 fake devices on a private D-Bus.
- Five BlackShark daemon/client unit tests, including signed EQ values,
  invalid input, wired capabilities, and actual `dbus.Byte` conversion.
- The shared protocol-helper test with AddressSanitizer and UndefinedBehaviorSanitizer.
- Private D-Bus round trips through the source daemon and public Python client
  for both generated BlackShark devices.

The complete daemon unit suite ran 29 tests: 28 passed, and
`test_effect_sync.EffectSyncTest.test_notify_run_effect_edge_case_3` errored
because `effect_call` was `None`. The identical failure was reproduced on
pristine master `477f4d6d` (23 of 24 tests passed). This patch does not modify
that test or effect synchronization.

The fake-device harness bypassed only the distribution-specific `plugdev`
membership preflight. Live source-daemon tests used a private bus and disabled
startup persistence restoration, effect synchronization and battery notifications.
The reconnect test used real udev discovery, not a pinned fake-device path;
its private daemon loaded only the two BlackShark device classes.

## Physical hardware results

"Read/write/readback" below means values were accepted and read back through
the actual kernel driver, source daemon and public client. It does not imply an
acoustic measurement of an audio effect. All saved settings were restored and
compared with the originals after each write test.

| Check | Wireless `1532:0565` | Wired `1532:056E` |
| --- | --- | --- |
| Battery, charging | Passed; 91–96% observed across the session, not charging without cable | Passed; charging with cable |
| Receiver/headset identities and firmware | Passed; distinct real receiver and headset serials | Passed; real headset identity |
| Sidetone enable and levels | Read/write/readback; levels 0 and 15 | Same |
| EQ enable and all five presets | Read/write/readback | Same |
| Ten-band custom EQ and latch | Read/write/readback, including −9 and +6 dB | Same |
| Onboard DND bit | Read/write/readback | Same |
| Idle timer | Read/write/readback for 0, 60 and 15,300 seconds | Same |
| Microphone mute state | Read; physical switch transitions separately checked | Read |
| Receiver link and all four LED modes | Read/write/readback | Not advertised by wired client |
| Concurrent reads | 72 reads, four threads | Same |
| Invalid writes | Rejected out-of-range level/preset/bands/timer/LED, overflow and embedded NUL | Same, without receiver LED |
| Audio USB bindings | Interfaces 0–2 retained `snd_usb_audio` | Same |

Additional acceptance checks:

- Cable handover in both directions passed, including repeating the checks on
  the final V2 module. With the cable attached, receiver-local identity remains
  readable; an inactive radio battery query fails explicitly with `ETIMEDOUT`
  (about 0.84 seconds), rather than reporting a fabricated value.
- Physical receiver unplug/replug to the same port passed. The live daemon
  removed the old object, a stale client failed explicitly, and the same daemon
  discovered a new HID node with the same stable identity. Battery, firmware
  and all saved settings remained readable after reconnect.
  The receiver briefly enumerated as `0e8d:0003` before returning as
  `1532:0565`; this observation is included rather than treating a successful
  reconnect as proof against every possible enumeration fault. No kernel
  WARN/BUG or USB error/reset was observed during this test.
- Headset idle sleep occurred after 60.3 seconds with a temporary one-minute
  timer. Receiver-local identity remained readable while asleep, and a battery
  query returned a D-Bus timeout error. After the user woke the headset, the
  same client recovered battery, charging, firmware and mute reads. The original
  1,800-second timer and every other saved setting were verified restored.
  The desktop's continuously linked playback/capture streams initially
  prevented sleep. For the successful test, only this headset's PipeWire audio
  profile was temporarily turned off with `save=false`; the original profile
  and all five original headset routes were compared and restored afterward.
  The PC was not suspended.
- The physical microphone mute **switch** was observed changing `1 → 0 → 1`
  through the driver, returning to its initial state. Microphone audio was not
  recorded for this check.
- The user confirmed that short-pressing the power button controls play/pause
  and that normal playback works with the temporary driver. This is a user
  confirmation of behavior; no specific Linux key code is claimed as captured.

## Limits

Not established by these tests: PC suspend/resume, long-duration soak or repeated
reconnect stress, other firmware revisions, Bluetooth call/voice-prompt behavior
of the DND bit, measured EQ/sidetone audio response, or firmware flashing.
Host-side THX processing and Bluetooth pairing are outside this patch. Battery
`power_supply`/UPower export is separate work in #2868 and is not claimed here.

The experimental module was loaded temporarily, without persistent installation.
The production driver/daemon configuration is a separate deployment decision.

## Integration hardware validation (2026-12-31, firmware v1.6.11.0)

Tested on a retail 1532:0565 receiver + headset, both reporting firmware
v1.6.11.0, kernel `7.3.11-arch1-2`, module loaded with `insmod`:

- Module auto-bound on load; udev rule changed attributes to `root:plugdev`.
- Readbacks: `device_type` correct, `device_serial`/`headset_serial`
  `HN2448D31602893`, firmware `v1.6.11.0`, `wireless_connected=1` when powered
  on (0 and all headset commands `ETIMEDOUT` after ~480 ms when powered off),
  `charge_level=240` (daemon shows 94%), `charge_status=0`,
  `device_idle_time=900`, sidetone off/3, DND 0, `microphone_muted=0`,
  `equalizer_enabled=1`, `equalizer_preset=7`,
  `equalizer_bands=-5 -5 -5 -5 -5 -5 -5 -5 -5 -5`, `dongle_led_mode=2`.
- Write/read round-trips all passed: sidetone level 0/15 and enable 0/1, DND 0/1,
  idle 120/600 s, presets 7/8/9/0, dongle LED 1/2. EQ bands round-trip with
  the +5 offset (game curve `-7 -5 -3 -3 3 4 -2 -3 -3 -3` and extremes
  `-9 -8 -5 0 5 6 6 1 -1 6`); a +7 gain is rejected and leaves the curve intact.
- Raw-wire probe confirmed the offset/clamp: sending direct signed values `W`
  returns `clamp(W - 5, -9, +6)` for every band.
- Daemon/pylib run from the branch on a private bus discovered the device and
  returned battery 94%, charging False, identity/firmware/image, `getDeviceMode`
  `0:0`, and successfully set/read/restore EQ bands, preset and sidetone.
  All original device settings were restored and verified after testing.

## UPower / KDE battery + offline daemon behavior (2027-01-01)

- Incorporated FalconHeavy57/openrazer PR #1 (Lunixizm0) adapted to the V2
  HyperSpeed: generic `razer_power_supply` in `razercommon.{c,h}`, registered on
  the HyperSpeed HID device (30 s refresh, 3 missed polls before absent), and
  `70-sound-card-razer.hwdb` for `usb:v1532p0565*` / `p056E*`.
- After DKMS rebuild + reload: `/sys/class/power_supply/razer_battery_0` exists
  (model "Razer BlackShark V2 HyperSpeed", scope Device, type Battery); the USB
  device udev property is `SOUND_FORM_FACTOR=headset`; UPower lists
  `/org/freedesktop/UPower/devices/battery_razer_battery_0` and reports it under
  the `headset` kind. With the headset powered off it shows present=0/capacity=0
  until the link is up and the next 30 s refresh fills it.
- Shared daemon `getIdleTime` now returns 0 (and logs debug) when the headset is
  off/asleep instead of raising TimeoutError; `polychromatic-cli -d headset -k`
  opens the device page cleanly and lists the idle_time option, battery shows
  -1% while off.

## Sidetone capture-stream requirement (2027-01-01)

On firmware v1.6.11.0, writing the sidetone registers (0x98/0x99) succeeds and
reads back, but no sidetone is audible until the headset's USB microphone
capture stream is active (joining a voice call made it work). Once the capture
stream stops, sidetone stops again. The daemon now starts/stops a quiet
`parec` capture stream of the BlackShark PipeWire/Pulse source when
`sidetone_enabled` is toggled (and on first get if already enabled). Unit tests
cover the helper and skip fake devices.

Enabling sidetone before the capture stream is active can also leave the DSP
stuck on permanent static until the level register is rewritten (lowering and
raising the slider clears it). The daemon now waits for the capture stream to
report RUNNING before writing `sidetone_enabled`, and re-sends the current
sidetone level after enabling or after a capture restart to clear that state.

## Integration update (2026-12-31)

The patch was rebased onto OpenRazer master `d2ef6275` (the original branch was
based on `477f4d6d`). Integration changes beyond conflict resolution:

- Added `DEVICE_IMAGE` for both BlackShark classes (fixes the D-Bus
  `getDeviceImage` `TypeError` reported by TheBlackAbbot in PR #2974 and the
  empty image in Polychromatic).
- Added a no-op `device_mode` sysfs attribute so the daemon's generic
  `getDeviceMode`/`setDeviceMode` endpoints work like on other devices.
- `wireless_connected` is now created only for the wireless receiver PID.
- Reply matching now requires the ACK byte (`report[11] == 1`), so unsolicited
  frames cannot complete a pending request.
- Transactions retry up to three times with a fresh sequence number and a 150 ms
  per-attempt wait (adopted from PR #2862's dozing-link fix); observed Synapse
  reply latency on the receiver was 6–81 ms across the captured files, so 150 ms
  provides headroom and the worst case is ~450 ms instead of 800 ms per request.
- EQ band encoding: the original PR value (write `gain + 5`, read back signed dB,
  range −9…+6) was re-validated on real v1.6.11.0 hardware after a capture-only
  analysis briefly suggested direct signed values on a ±12 scale. Direct writes
  returned `clamp(W − 5, −9, +6)` (game curve `-7…+4` read back
  `-9,-9,-8,-8,-2,-1,-7,-8,-8,-8`; extremes `-12…+12` hit the −9/+6 clamp), so
  the PR's +5 SET offset and −9/+6 range are correct and were restored. The
  captures' raw ±12 values are the Synapse UI/wire scale, not the stored dB
  curve returned by `0x15`. The EQ write ordering itself was not changed;
  captures show Synapse sending only GET `0x1E`, SET `0x93`, SET `0x95`, so the
  original enable/latch writes remain an unverified (but hardware-tested)
  superset.
- Added a `< 5.10` `sysfs_emit_at()` compat shim, explicit kernel header
  includes, NULL drvdata guard in `raw_event`, mutex fence in `remove`, and
  non-empty serial validation.
- Fake-driver generation made locale-independent (`LC_ALL=C sort`) and wired
  `headset_serial` now uses the wired PID; fixtures regenerated.

Re-run on the integration tree (unprivileged host, Arch kernel `7.3.11-arch1-2`):

- Kernel modules (all five) built cleanly with `-Wall -Werror`; `modinfo`
  reports both HID aliases.
- `test_protocol.c` (with ACK-byte rejection case) passed under ASan/UBSan.
- `daemon/tests/test_blackshark.py` passed; D-Bus fake-device round-trip
  (`test_dbus.py`) passed including `device_image`, `headset_serial` and
  `getDeviceMode`.
- `scripts/ci/test-daemon.sh` (286 fake devices), `test-auto-generate.sh` and
  `test-hex-casing.sh` passed. Full daemon suite: only the pre-existing
  `test_effect_sync` failure.

Not re-run on physical hardware from the integration environment (no root to
insert the module). The kernel-driver retry/ACK/compat changes and the corrected
EQ encoding still need a physical read/write test on the headset (both wired and
wireless) before this integration is submitted upstream.
