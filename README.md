<div align="center">

# Smart Desk

**An ESP32-powered retrofit that turns a manual standing desk into an active sit-stand workstation.**

![ESP32](https://img.shields.io/badge/ESP32-WROOM-216457?style=flat-square)
![C++](https://img.shields.io/badge/C%2B%2B-Arduino-00599C?style=flat-square)
![PlatformIO](https://img.shields.io/badge/PlatformIO-Embedded-F5822A?style=flat-square)
![Firmware](https://img.shields.io/badge/Firmware-v2.2-216457?style=flat-square)
![Status](https://img.shields.io/badge/Status-Working%20prototype-21805e?style=flat-square)

[Features](#features) · [User manual](#user-manual) · [Hardware](#hardware) · [Wiring](#wiring) · [Firmware](#firmware) · [Calibration](#calibration)

</div>

<!-- PHOTO SLOT: finished desk / installed controller. Paste a GitHub-uploaded image here. -->

Smart Desk is a self-contained controller for an existing electric height-adjustable desk. It retains manual height adjustment while adding saved sitting and standing positions, a timed 40-minute sitting / 20-minute standing cycle, and runtime-based height estimation with passive ultrasonic verification. The controller is housed in a custom 3D-printed enclosure and does not require an app, internet connection, or computer for normal operation.

## Features

- **Manual control:** hold UP or DOWN to move; release to stop.
- **Automatic mode:** repeat a 40-minute sitting and 20-minute standing cycle using saved height presets.
- **Smart SET button:** snap to the nearest preset, or switch to the other preset if already at a saved height.
- **Runtime positioning:** independently calibrated upward/downward speeds and startup delays estimate height from actual relay-on time, even when the sonar is obstructed.
- **Passive ultrasonic verification:** median-filtered floor-distance readings can correct small stationary deviations. Missing or inconsistent readings do not interrupt an otherwise valid preset move.
- **Persistent calibration:** physical limits, presets, valid speed calibration and the last cleanly saved position survive normal power cycles in NVS.
- **Audio feedback:** startup, mode changes, calibration, scheduled movement warnings, and faults.
- **Movement cancellation:** any button interrupts automatic positioning; changing modes also stops movement.
- **Independent relay control:** active-low outputs with software break-before-make interlocking.

## User manual

[**Download the printable Smart Desk owner's manual (PDF)**](docs/Smart_Desk_Manual.pdf)

The manual is formatted as two A4 landscape pages. Print double-sided, flip on the short edge, and fold in half to make a four-page A5 booklet.

### Controls

| Control | Action |
| :--- | :--- |
| UP | Move upward while held. |
| DOWN | Move downward while held. |
| SET (short press) | Move to the nearest saved height; if already at a preset, switch to the other. |
| SET (hold for 2 seconds) | Enter calibration or capture the current calibration height. |
| MANUAL / AUTO toggle | Select manual control or enable the automatic cycle. |

### Operating modes

| | MANUAL | AUTO |
| :--- | :--- | :--- |
| Hold-to-move UP / DOWN | Yes | Yes |
| Recall saved presets | Yes, with a valid position estimate | Yes, with a valid position estimate |
| Scheduled movement | No | Yes, with presets and a valid position estimate |
| Automatic correction after a manual adjustment | No | No |

With valid presets, speeds and position estimate, entering AUTO starts a fresh 40-minute sitting timer without immediately moving the desk. On the first transition it moves to the saved standing height, waits 20 minutes, then returns to the saved sitting height. The cycle repeats. If already at the scheduled target, no movement is necessary.

Manual adjustments between scheduled transitions do not change the stored heights or reset the cycle. A button pressed during automatic travel or its warning is consumed as a brake; in AUTO, the timer restarts from the sitting phase without immediately moving the desk. Scheduled motion that is needed is preceded by two warning beeps and a three-second pause. A positioning fault pauses the automatic cycle; resolve the fault in MANUAL and select AUTO again.

### Sound signals

| Pattern | Meaning |
| :--- | :--- |
| 1 short beep | Mode change, accepted positioning command, or cancelled movement |
| 2 short beeps | Startup, calibration capture/save, or estimated target reached |
| 3 short beeps | Enter preset calibration |
| 2 longer beeps | Upcoming scheduled movement |
| 3 longer beeps | Invalid calibration, unknown/excessively uncertain position, or travel fault |

## Hardware

<!-- PHOTO SLOT: enclosure exterior / button panel. Paste a GitHub-uploaded image here. -->

### Parts list

| Qty. | Component | Specification / purpose |
| ---: | :--- | :--- |
| 1 | ESP32 DevKit | 30-pin ESP32-WROOM-32, USB-C, CH340 USB-to-UART |
| 1 | Dual-channel relay module | Songle SRD-05VDC-SL-C relays, 5 V coils, active-low inputs; board used: HL-52S V1.0 |
| 1 | HC-SR04 ultrasonic sensor | 5 V module; downward-facing height measurement |
| 1 | Active piezo buzzer | Operates at 3.3 V; DC-driven, not PWM |
| 3 | Momentary push buttons | SET, UP, DOWN; normally open |
| 1 | Toggle switch | MANUAL / AUTO selection |
| 1 | 1 kΩ resistor | Upper leg of HC-SR04 ECHO voltage divider |
| 1 | 2 kΩ resistor | Lower leg of HC-SR04 ECHO voltage divider |
| 1 | Regulated 5 V DC supply | USB-C or verified board power input; recommended 1 A or greater |
| 1 | Perfboard | ECHO divider and common ground connections |
| 1 | Custom 3D-printed enclosure | Controller, relay, sensor, buttons and buzzer |
| As needed | Hookup wire, connectors, mounting screws, heat-shrink | Internal wiring and mechanical assembly |

The original desk motor supply, motor controller, and end-of-travel protection are retained. The relay outputs interface with the original desk's UP/DOWN control wiring. Motor-side wiring and contact assignments depend on the desk model; this project does not publish a universal motor or mains wiring schematic.

<!-- PHOTO SLOT: internal assembly / perfboard / relay board. Paste a GitHub-uploaded image here. -->
<!-- PHOTO SLOT: CAD model or enclosure render. Paste a GitHub-uploaded image here. -->

### Voltage and current budget

The control electronics operate from a regulated **5 V rail**, with **3.3 V GPIO logic**. The relay coils and HC-SR04 share the 5 V rail. The ESP32 uses its onboard regulator.

| Load | Voltage | Current / power | Notes |
| :--- | :--- | :--- | :--- |
| ESP32 DevKit | 5 V input / 3.3 V regulated | Allow approximately 500 mA for supply sizing | Provisioning estimate, not measured board consumption |
| Relay coil (one channel) | 5 V | ~72 mA / 0.36 W | Nominal datasheet value; module circuitry adds a small load |
| Relay coils (both channels) | 5 V | ~144 mA / 0.72 W | Supply contingency; normal firmware commands one channel at most |
| HC-SR04 | 5 V | ~15 mA | Nominal module specification |
| Active buzzer | 3.3 V | Not measured | Use direct GPIO drive only if verified GPIO-safe; target low current (e.g. under 10 mA) |
| Push buttons / toggle | 3.3 V logic | Negligible | ESP32 internal pull-ups |
| ECHO divider | 5 V pulse | ~1.67 mA while high | 1 kΩ + 2 kΩ |

**Supply recommendation:** a regulated 5 V / 1 A minimum for the controller electronics, with 2 A an optional margin. This is a design allowance, not a measurement of the installed system. The motor is powered separately and is not included in this budget.

> [!IMPORTANT]
> The rail feeding VIN is the board's verified 5 V path, not a GPIO. Do not connect separate USB and external VIN supplies simultaneously unless the board's power isolation has been verified. Check the board's VIN/USB circuit and regulator limits before powering peripherals from it.

## Wiring

### ESP32 pinout

![Color-coded ESP32 DevKit pinout, viewed from the component side with USB at the bottom](docs/images/pinout.svg)

| Group | Function | GPIO | Board label |
| :--- | :--- | ---: | :--- |
| 🟢 Controls | SET / RESET | 18 | D18, right |
| 🟢 Controls | UP | 19 | D19, right |
| 🟢 Controls | DOWN | 21 | D21, right |
| 🟢 Controls | MANUAL / AUTO | 22 | D22, right |
| 🟣 Buzzer | Positive (+) | 17 | D17, right |
| 🟣 Buzzer | Negative (−), output held LOW | 16 | D16, right |
| 🔵 Sonar | ECHO, via divider | 26 | D26, left |
| 🔵 Sonar | TRIG | 27 | D27, left |
| 🟠 Relays | IN1 / UP | 32 | D32, left |
| 🟠 Relays | IN2 / DOWN | 33 | D33, left |
| 🔴 Power | Relay VCC + sonar VCC | N/A | VIN (5 V), left |
| ⚫ Ground | Relay ground | N/A | GND, left |
| ⚫ Ground | Buttons + sonar ground | N/A | GND, right |

### Electrical connections

![Controller wiring overview with power, ultrasonic voltage divider and control signals](docs/images/wiring.svg)

- **Buttons and toggle:** one terminal to its assigned GPIO, the other to common ground. All four inputs use `INPUT_PULLUP` and are active LOW. Toggle grounded selects AUTO.
- **Relay module:** JD-VCC/VCC jumper fitted; VCC connects to 5 V and GND to common ground. GPIO32 and GPIO33 connect to IN1 and IN2 respectively. LOW activates the corresponding relay; HIGH requests OFF. The installed board worked with 3.3 V logic in testing, but this does not guarantee every 5 V relay module is 3.3 V-safe. Verify input thresholds and absence of 5 V backfeed, or use suitable interface drivers.
- **HC-SR04:** VCC to 5 V, GND to common ground, TRIG directly to D27, ECHO through the divider to D26.
- **Active buzzer:** GPIO17 drives the positive leg; adjacent GPIO16 is configured as a constant LOW output for the negative leg. This is not a dedicated ground pin. The actual buzzer current was not measured; for a higher-current or inductive buzzer, use a proper driver and ground connection.

#### ECHO voltage divider

The HC-SR04's 5 V ECHO output must not be connected directly to an ESP32 GPIO. The installed 1 kΩ / 2 kΩ voltage divider produces approximately 3.33 V with a 5.00 V input:

```text
HC-SR04 ECHO ── 1 kΩ ──┬── GPIO26
                       │
                      2 kΩ
                       │
                      GND
```

**Vout = Vin × R2 / (R1 + R2) = 5 × 2 / 3 ≈ 3.33 V.** Check resistor tolerance and worst-case rail voltage; if needed, use a level shifter or a divider with greater high-voltage margin.

## Firmware

The controller is implemented in C++ using the Arduino framework for ESP32 and built with PlatformIO. No external Arduino libraries are required.

### Design overview (v2.2)

![Runtime positioning with directional speeds, relay interlocking, passive sonar verification and persistent state](docs/images/positioning.svg)

The initial firmware controlled preset travel directly from ultrasonic readings. A leg or nearby object could interrupt the echo and abort normal travel. Version 2.2 uses **dead reckoning** as the primary position source, rather than treating the sonar as a real-time movement controller.

1. A button press or scheduled AUTO transition requests a target; the current estimated height determines the direction.
2. The firmware accumulates motor-on time and applies the calibrated speed and startup delay for that direction. The estimated height is clamped to the commissioned range.
3. The selected relay is switched off when the estimated target is crossed. Missing or obstructed echoes do not extend, reverse or retry travel.
4. When stationary, a fresh, stable sonar reading within 2 cm of the estimate may correct that estimate once after a movement, without commanding the motor. Large deviations are ignored. Arrival feedback means estimated arrival, not guaranteed physical arrival.
5. The firmware tracks a heuristic uncertainty budget (0.5 cm after anchoring, +0.12 cm per motor start, +3% of the modeled distance). If it exceeds 5 cm, new preset moves are blocked until the position is explicitly synchronized. This budget is not a guaranteed error bound.

The displacement model for each continuous motor run is:

```text
estimated displacement = direction × speed × max(0, relay-on time − startup delay)
```

Use seconds and cm/s. The upward and downward models are independent. The firmware clamps negative fitted startup delays to zero when integrating motion.

Other implementation details:

- Interrupt-driven HC-SR04 echo capture, sampled every 70 ms; a five-sample median, plausible-change filter, range checks and stale-reading detection support stationary verification and calibration.
- Independent debounced inputs, non-blocking buzzer patterns and automatic cycle timers.
- Active-low relay switching with 80 ms break-before-make dead time, user cancellation and bounded preset movement. The time budget is calculated from the requested distance and modeled speed/delay, with a one-second allowance and a 45-second ceiling.
- Original NVS configuration is preserved. Separate records store speed calibration and position. A movement-in-progress marker is saved before energizing a relay; a clean stationary position is saved after stopping. If the marker remains dirty after power loss, run `sync` with a clear sonar before recalling presets.
- No immediate movement on boot. AUTO starts a new 40-minute countdown only when the presets and estimate are valid. Manual UP/DOWN remain hold-to-run; the original desk's physical end limits are essential.
- Neither the timing model nor the HC-SR04 can detect an actual motor stall, verify that the desk moved as intended, or provide collision protection.

| Firmware default | Value |
| :--- | :--- |
| Sitting / standing cycle | 40 / 20 minutes |
| Input debounce / SET long press | 30 ms / 2 s |
| Relay dead time | 80 ms |
| Sonar sample period / stale threshold | 70 ms / 350 ms |
| Calibration stability threshold | ≤1 cm sample spread |
| Preset recognition tolerance | ±1 cm |
| Stationary correction window | ±2 cm |
| Maximum uncertainty for new preset moves | 5 cm (heuristic) |
| Maximum automatic run / active speed test | 45 s |
| Speed test waiting for button | No timeout |
| Scheduled movement warning pause | 3 s |

### Directional speed defaults

These are measured values from the original desk, not universal motor specifications. Valid stored speed values take precedence, independently for each direction. If none are available, v2.2 uses the following fallback model:

| Direction | Speed | Startup delay |
| :--- | ---: | ---: |
| UP | 3.778 cm/s | 589 ms |
| DOWN | 4.807 cm/s | 40 ms |

The original installation's saved sitting and standing distances are 63.44 cm and 97.67 cm; these remain in NVS, not hardcoded as mandatory presets. Recalibrate speed for a different motor, load, or mechanical setup before relying on preset travel.

### Build and upload

The firmware entry point is `src/main.cpp`. Example PlatformIO environment:

```ini
[env:esp32dev]
platform = espressif32
board = esp32dev
framework = arduino
monitor_speed = 115200
```

```sh
pio run
pio run -t upload
pio device monitor --baud 115200 --filter send_on_enter --eol LF
```

The USB port may be specified with `--upload-port COMx` or `--port COMx` if automatic detection does not select the board. The serial command parser accepts CR, LF, or CRLF line endings.

## Calibration

### 1. Physical range (one time)

With the toggle in MANUAL, enter the following commands over serial at 115200 baud:

| Command | Purpose |
| :--- | :--- |
| `commission` | Begin endpoint calibration. |
| `min` | Capture and persist the stationary minimum height. |
| `max` | Capture and persist the stationary maximum height. |
| `done` | Exit commissioning when the range is valid. |
| `status` | Inspect the measured height and stored values. |

Move to each physical endpoint manually, release the button and allow the sonar reading to settle before capturing. The original installation measured approximately **62.00-112.02 cm**; these are sensor-to-floor distances for this particular desk, not universal limits.

### 2. Personal sitting and standing presets

1. Hold SET for two seconds. Three short beeps indicate calibration has started.
2. Adjust the sitting height using UP and DOWN.
3. Hold SET again. Two short beeps confirm sitting-height capture.
4. Adjust the standing height (at least 5 cm above the sitting preset).
5. Hold SET again. Two short beeps confirm that both presets are saved.

Keep the floor beneath the sonar clear while capturing. Three longer beeps mean the reading or configuration was rejected; wait for stability and retry the current step. Previously saved presets remain intact until both replacements are accepted.

### 3. Directional speed calibration (optional on the original desk; required for a different desk)

The built-in speed defaults were measured on this installation. To measure or refine the speed model, first finish physical-range commissioning. Keep the entire movement path and sonar beam clear throughout the test.

1. Select MANUAL, move to the physical minimum, release the button and wait for a stable sonar reading. Send `speed_up`.
2. Hold UP continuously to the physical maximum, release and wait for the speed result.
3. At the maximum, send `speed_down`. Hold DOWN to the physical minimum, release and wait for the result.
4. Send `status` and verify both directional speeds, delays and `ready=YES`. An unsuccessful test keeps prior valid speed values.

Each test is armed until the expected button is pressed (no waiting timeout). The 45-second run cap applies only once the motor is on. The firmware fits distance versus relay-on time across the middle of the trace, excluding endpoint samples; it rejects incomplete or poorly fitted runs and saves accepted results separately in NVS. Use `stop` to cancel while moving, or `speed_cancel` while idle.

### 4. Position synchronization / recovery

In stationary MANUAL mode, clear the sonar's view of the floor, allow the reading to settle and send `sync`. A successful result anchors the estimate and saves it without moving the desk or erasing presets. Use this after an unexpected power interruption during movement, an unknown position, or when the uncertainty budget prevents preset travel. Check `status`, then verify the two preset moves with a clear travel path.

### Serial service commands

| Command | Description |
| :--- | :--- |
| `status` | Mode, estimated height, uncertainty, sonar, directional speeds/delays, limits, presets and timer |
| `sync` | Anchor and save the estimate from stable, in-range sonar in MANUAL |
| `speed_up` | Arm upward speed calibration from the physical minimum |
| `speed_down` | Arm downward speed calibration from the physical maximum |
| `speed_cancel` | Cancel an armed speed test while stopped |
| `stop` | Stop movement, cancel an active speed test and reset the active automatic timer |
| `cancel_cal` | Abandon preset calibration, keeping prior saved presets |
| `reset_presets` | Erase sitting / standing presets; keep physical limits |
| `reset_limits` | Erase physical limits, dependent presets, speed calibration and position; speed defaults become available after commissioning |
| `help` | List serial commands |

Configuration commands generally require the stationary MANUAL state. Serial diagnostics may be suppressed during travel; the device can be operated normally without a connected computer once calibrated.

## Validation & design limitations

The controller was assembled, checked for shorts and continuity, then tested using independent hardware smoke tests before the motor was connected. Both directions, all inputs, buzzer, sonar, height calibration and normal preset operation were validated on the physical desk. Version 2.2 passed 19 host-side simulated checks covering speed estimation, NVS and flash-write delays, missing/false sonar readings, user braking, relay interlocking, timer transitions and calibration timeouts. The updated firmware was uploaded to the physical desk and initial preset moves were reported to work accurately with fewer nuisance stops. These tests are not safety certification or a long-duration drift characterization.

> [!WARNING]
> This is an experimental retrofit, not a certified safety controller. Preserve the desk's original mechanical limits and any original collision protection. The HC-SR04 can reflect from legs, furniture and other objects and is **not** an anti-collision sensor. Software interlocking alone does not guarantee a safe relay state during hardware reset, driver failure or a stuck relay. Keep the travel path clear and a power disconnect accessible. Verify desk-specific contact wiring and ratings before connecting a different desk.

## Changelog

- **v2.2:** directional speed defaults measured on the installed desk; indefinite waiting for speed-test input; active run timeout retained; expanded status diagnostics.
- **v2.1:** fixed stale loop timestamps after NVS writes and enforced relay reversal dead time.
- **v2.0:** runtime-based positioning with passive sonar correction, independent speed calibration, uncertainty tracking and persistent position recovery. Existing physical limits and presets retained.

## References

- [Espressif ESP32 hardware design guidelines](https://docs.espressif.com/projects/esp-hardware-design-guidelines/en/latest/esp32/schematic-checklist.html)
- [HC-SR04 5 V ultrasonic module specifications](https://www.sparkfun.com/ultrasonic-distance-sensor-hc-sr04.html)
- [HC-SR04 datasheet](https://cdn.sparkfun.com/datasheets/Sensors/Proximity/HCSR04.pdf)
- [Songle SRD relay datasheet](https://uelectronics.com/wp-content/uploads/2018/06/Datasheet-SRD-05VDC-SL-C-v1.pdf)
- [PlatformIO ESP32 Dev Module](https://docs.platformio.org/en/latest/boards/espressif32/esp32dev.html)

---

Built with ❤ by **AmZu**.
