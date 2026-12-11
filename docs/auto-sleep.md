# Auto Sleep

Auto sleep uses the QMI8658 IMU to detect inactivity, enters e-paper display
sleep first, and later enters ESP32-S3 light sleep. The current implementation is
proven on this hardware and intentionally uses direct IMU polling
instead of FIFO or IMU interrupts.

## Runtime Ownership

Auto sleep is split between policy and hardware runtime code:

- `device_sleep_service` owns the sleep state machine, inactivity timers,
  timeout validation, blocker state, and transition events.
- `main/device_sleep_runtime.cpp` owns product-specific hardware behavior:
  IMU polling, display sleep commands, ESP light-sleep entry, `ACTION` wake
  setup and blocker aggregation.
- `app_shell` remains an orchestrator. It provides settings, forwards user
  activity, supplies app-owned blocker state, and starts the runtime.

## Stages

The device moves through three stages:

- `awake`: normal app behavior.
- `display_sleeping`: the e-paper panel has refreshed to a blank screen and
  then entered panel sleep.
- `light_sleeping`: the e-paper panel has refreshed to a blank screen, entered
  panel sleep, and the ESP32-S3 has entered `esp_light_sleep_start()`.

Motion or user interaction wakes the display from `display_sleeping`.
`ACTION` / `GPIO0` or the PMIC interrupt wakes the ESP32-S3 from `light_sleeping`.

## Lock Screen Forces Display Sleep

Locking the device (`lock_screen_runtime::Show()`, wired to the `PWR`
short-press gesture) calls `device_sleep_service::ForceDisplaySleep()` right
after the lock screen is shown, tagged with `TransitionReason::kLockScreen`.
From `Stage::kAwake`, and only while auto-sleep and the display-sleep stage
are both enabled, this transitions straight to `display_sleeping` by
dispatching the same `Action::kEnterDisplaySleep` event (and therefore the
same hardware sequence) a normal inactivity timeout would, just without the
wait. This exists so a locked device carried in a pocket/bag goes dark right
away instead of sitting lit for the full display-sleep timeout window.

Light sleep is deliberately *not* forced along with it — it still follows
its own configured `light_sleep_timeout_seconds` from the moment of
locking (`ForceDisplaySleep()` arms the inactivity clock itself, so the
normal monitor tick carries it into `light_sleeping` without needing a
fresh stillness detection first). Forcing light sleep on every lock would
mean paying its cost (Wi-Fi teardown/reassociation, plus a forced SD-card
remount on wake — see Light Sleep below) on every quick lock/unlock cycle,
not just on a lock that's actually left alone long enough to matter.

Because of this, while the lock screen is active, `main/
device_sleep_runtime.cpp`'s motion classifier drops
motion-sourced wake notifications instead of forwarding them to
`device_sleep_service::NotifyMotionDetected()`. This matters for two
reasons: it stops IMU noise from carrying the locked device from waking
`display_sleeping` straight back to `awake` (per `motion_wake_enabled`
below), and — since *any* call into `NotifyUserActivity()` unconditionally
resets the inactivity clock armed above, regardless of whether it causes a
wake — it stops that same jostling from continually restarting the
light-sleep countdown and preventing it from ever elapsing. Only a real
button press wakes a locked+asleep device — the `PWR` key's
`power_key_runtime.cpp::ConsumeAsWake()` (and, for `ACTION`, the
wake-gesture suppression described in Light Sleep below) means that first
press doesn't also run its normal action a second time.

### Waking a locked device goes straight to the restore screen

A `PWR` press that wakes a locked+asleep device also unlocks it straight to
the restore screen (usually Home) in the same refresh, rather than just
redrawing the lock screen and requiring a second, separate press to
actually unlock. `ConsumeAsWake()` calls `device_sleep_runtime::
RequestUnlockOnWake()` before the `NotifyUserActivity()` that wakes the
device, which sets a one-shot flag consumed by whichever wake path actually
runs — `WakeDisplayRespectingLock()` for a display-sleep wake, or
`RecoverDisplayRespectingLock()` for a light-sleep wake — both in
`main/device_sleep_runtime.cpp`. If the flag is set (and the lock screen is
still active), that path calls `lock_screen_runtime::HideWaking()`
instead of the plain `WakeDisplay()`/`RecoverAfterLightSleep()`, which in
turn calls the new `display_service::WakeDisplayToScreen()` to set the
current screen and wake the panel in one atomic, single-refresh operation
(see that function's declaration for why: doing it as two separate calls —
change the screen, then wake — races between the async display command
queue and this direct wake path, with no ordering guarantee between them).

The flag is scoped to the specific press that requested it (consumed on
first use) so that a *different* wake source — most notably the `ACTION`
button, which is also a light-sleep wake source but has no lock-toggle
meaning — still just wakes to the lock screen rather than silently
unlocking. For the light-sleep case specifically, the interrupt-decoding
task that calls `ConsumeAsWake()` runs at a lower priority
(`kInterruptTaskPriority` = 2 in `axp2101.cc`) than the auto-sleep task
running the light-sleep wake/restore sequence (`kPriorityAppSleep` = 4), so
in practice that sequence normally finishes — and `RecoverDisplayRespectingLock()`
normally already ran — before `ConsumeAsWake()` gets scheduled to set the
flag; the end result is still correct (the existing `ConsumeAsWake()` /
`HandlePowerKeyPress()` path notices the device is already awake and runs
the normal lock-toggle handler instead), just via a redraw-then-redraw
rather than the single clean refresh the display-sleep case gets.

### On this board (notas-voz)

The two sections above come from Chroninkle, where `PWR` arrives as an AXP2101
interrupt. On this unit `PWR` never reaches the firmware that way: it shares
`GPIO0` with `BOOT`, and both are the lock key (a tap toggles the lock). So the
unlock-on-wake request is made from `app_shell` (the `BOOT` press that wakes a
locked, display-sleeping panel) and from `EnterLightSleep()` (a GPIO wake while
the PMIC line reads high, that is, by `GPIO0`). The lock screen is painted
synchronously with the fast clean before the forced display sleep, and the
PMIC IRQ line is armed as a light-sleep wake source only when it reads high.

## IMU Inactivity Detection

The runtime samples `imu_service::ReadSample(...)` every `200 ms` and compares
the latest accelerometer sample against the previous sample. Accelerometer
values are converted from `g` to `mg` before applying thresholds.

Current validated thresholds:

- Motion starts when the axis-delta sum is at least `60 mg`.
- Motion also starts when the largest single-axis delta is at least `25 mg`.
- Stillness requires the axis-delta sum to stay at or below `20 mg`.
- Stillness also requires the largest single-axis delta to stay at or below
  `8 mg`.
- No-motion is armed only after a continuous `2 s` stillness window.

These values were validated on-device. Normal table vibration did not require
threshold changes, and picking up the device wakes the display promptly.

## Display Sleep

After the configured display-sleep timeout has elapsed during a no-motion
period, the runtime asks `display_service` to enter display sleep.

The display sequence is:

1. Refresh the e-paper panel to a blank screen.
2. Wait for the e-paper refresh to finish.
3. Put the e-paper panel into sleep.
4. Leave the panel asleep until motion or user interaction wakes it.

Motion or user interaction wakes the display and restores the blank app surface
with a full refresh.

## Light Sleep

After the configured light-sleep timeout has elapsed during the same no-motion
period, the runtime enters ESP32-S3 light sleep.

There is no power latch to protect on this board -- the AXP2101 holds the rails
across light sleep on its own, which removes the Sticky's whole `PWR_HOLD` /
`PWR_LOCK` sleep-GPIO problem.

One protection does carry over: `ACTION` / `GPIO0` is both a light-sleep wake
source and the app's record button. The runtime arms wake-only suppression before
calling `esp_light_sleep_start()` so the wake-causing press cannot leak into
`app_shell` and arm a recording. The suppression is cleared by the matching
release/click event after wake, or by a timeout if that event never arrives.

The AXP2101 interrupt line (`GPIO38`) is the second wake source, which is how a
`PWR` press wakes the board.

The light-sleep sequence is:

1. Configure `ACTION` / `GPIO0` as an input with pull-up.
2. Wait for `ACTION` / `GPIO0` to be released/high.
3. Arm `ACTION` / `GPIO0` and the PMIC IRQ / `GPIO38` as active-low
   `gpio_wakeup_enable` light-sleep wake sources (not EXT1: this board uses the
   light-sleep GPIO-wake path, which leaves the pads on the digital peripheral).
4. Suspend the button-service polling timer, so light sleep's clock jump cannot
   replay a burst of missed ticks and destroy click classification on wake.
5. Arm wake-only `ACTION` event suppression.
6. Refresh the e-paper panel to a blank screen.
7. Wait for the e-paper refresh to finish and put the panel into sleep.
8. Call `esp_light_sleep_start()`.
9. On wake, disarm the GPIO wake sources, restore the `ACTION` pad, and resume
   button polling before anything slow runs.
10. Commit the wake transition immediately, without queueing a second wake event.
11. Consume the wake-causing power-button event as wake-only.
12. Restore the display with a forced full refresh, even if software state has
    already moved back to awake.

Normal awake-state power-button interactions remain available outside the
light-sleep wake path. On Chroninkle's unit that means a short press of the
`PWR` key toggles the lock screen, while a ~1s `PWR` hold opens the shutdown
confirmation. (On this board neither happens: the AXP2101 never sees `PWR` while
the board is on, so `PWR` acts as `BOOT` on `GPIO0`.) Both arrive as AXP2101 interrupts rather than GPIO button events
chord and then requires explicit confirmation through the global shutdown
modal.

## Sleep Blockers

Auto sleep is blocked during workflows where sleeping would interrupt active
work or make hardware state harder to reason about.

Current blockers:

- recording active
- recording armed
- recording saving or exporting
- shutdown pending, including the shutdown confirmation modal
- display refresh active
- app-declared storage write activity
- Wi-Fi access-point setup mode
- SNTP time sync in progress

Plain USB power does not block auto sleep.

During SD format, `storage_service::IsWriteBusy()` raises the `storage_write`
blocker. That keeps the sleep state machine from entering display sleep or
light sleep in the middle of the format operation. IMU motion polling still
continues during that time, but it reads the QMI8658 over the shared sensor
I2C bus and does not directly contend with the shared SPI bus used by MicroSD
and the e-paper panel. Motion logs during formatting are therefore expected and
are not, by themselves, evidence that the SD format path is being interrupted.

## Configuration

The build-time settings live under `Folloup Settings`:

- `CONFIG_FOLLOWUP_AUTO_SLEEP_DISPLAY_SLEEP_TIMEOUT_SECONDS`
- `CONFIG_FOLLOWUP_AUTO_SLEEP_LIGHT_SLEEP_TIMEOUT_SECONDS`

Current defaults:

- display sleep: `180 s` (3 minutes)
- light sleep: `1800 s` (30 minutes)

Set either timeout to `0` to disable that stage. When both stages are enabled,
the light-sleep timeout must be greater than or equal to the display-sleep
timeout.

## Logging

The runtime logs the resolved auto-sleep settings at startup, motion and
no-motion detection, blocker changes, stage transitions, display sleep/wake
actions, light-sleep entry, and light-sleep wake cause after
light sleep. These logs were used for on-device validation and should stay
stable enough for future hardware testing.

## Deferred FIFO And Shared ISR Plan

FIFO-backed sampling and IMU interrupt handling are intentionally deferred.
The current `200 ms` polling approach is simple, debuggable, responsive enough,
and does not require sharing `GPIO7` between two interrupt sources.

FIFO should be revisited only if one of these becomes true:

- polling consumes too much power
- short motion bursts are missed
- I2C traffic becomes a problem
- smoother motion history is needed for a future feature

IMU interrupt handling should be revisited only if one of these becomes true:

- motion wake needs to work from ESP light sleep
- pickup wake latency needs to be lower than the polling interval
- hardware measurements show polling should be replaced
- another feature needs IMU activity, inactivity, FIFO watermark, orientation,
  tap, or data-ready interrupts

The QMI8658 IMU shares the sensor I2C bus with the PMIC and RTC. If the IMU
interrupt path is added later, neither `power_service` nor `imu_service` should
claim `GPIO7` independently. Add one shared-line owner that:

- owns the `GPIO7` ISR
- keeps the ISR minimal
- defers all I2C work to a task
- checks and logs PMIC interrupt state without losing existing diagnostics
- checks and logs IMU interrupt source or FIFO state
- identifies which source asserted the shared line
- preserves current auto-sleep behavior until the new interrupt path is proven
