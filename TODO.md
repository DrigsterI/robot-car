# TODO

Code review of `RobotMain` and `HandheldGamepad` (commit `bab2b9d`). Ordered by priority within each section.

Legend: 🔴 safety / bug · 🟡 improvement · ⚪ cleanup

---

## 0. Main assignment: redundant control (done)

Two controllers on the car; the standby takes over when the active one fails or loses communication; the two motor drivers are never enabled at the same time. Extended with a backup gamepad (G2). Design: README, "Redundancy and failover". All failover tests passed on battery on 2026-12-04.

- [x] Firmware: role from MAC, E1↔E2 UART link, takeover/handback logic, relay control on E2, control task with 1 s watchdog
- [x] Gamepad sends to both controllers and reports each link
- [x] Test builds: `-DIGNORE_GAMEPAD_AFTER_MS=…` (simulated radio loss), `-DBATTERY_TEST_EMPTY_V=…`
- [x] Wire E2 and driver 2 (control pins, 3V3, VM, GND); E2 copies E1's GPIO20 → BIN2, GPIO21 → BIN1 (2026-12-03, see `BUILD_LOG.md`)
- [x] Wire the relay module (S → E2 GPIO22, + / −, COM chain, STBY terminals)
- [x] Wire the UART link, with a 1–3.3 kΩ resistor in series in each line
- [x] Move the link wires from GPIO16/17 to **GPIO10 (TX) / GPIO11 (RX)** on both boards (the CH343 holds GPIO17 high); flash E1
- [x] Relay COM series resistor: 2 × 3.3 kΩ (≈ 3.0 V on STBY), STBY pull-downs 10 kΩ
- [x] Re-check 5V ↔ GND (no short) after removing the wrong E1 GND → E2 5V wire; check the new buck converter outputs 5.0 V
- [x] Read E2's MAC (`20:6e:f1:08:64:7c`); put it in `RobotProtocol.h` (`STANDBY_RADIO_MAC`) and `tools/boards.sh`
- [x] Upload E1, E2 and G1 (2026-12-04; E1 replaced by `20:6e:f1:0a:73:9c`). Over USB all three report the right role and G1 shows `link=E1+E2`
- [x] Wire the new E1 onto the car like the old one (GPIO20 → BIN2, GPIO21 → BIN1)
- [x] Relay on level: HIGH (`SELECT_RELAY_ON_LEVEL`); NC/NO were swapped and are fixed
- [x] Check that unpowered E2 = relay off; E1 then drives on driver 1
- [x] Check the UART link: frames in both directions; E1 drives, E2 standby, relay off
- [x] E1 unplugged → E2 takes over, relay on, driver 1 STBY 0 V, driver 2 STBY ≈ 2.8 V (2026-12-04)
- [x] Connect driver 2's outputs to the motors, only after the relay check
- [x] Failover on battery: normal driving, E1 fails while driving → E2 takes over, only one STBY high in each state (2026-12-04)
- [x] Failover test 5 (README): E1 loses the gamepad while driving → E2 takes over (test build with 60 s; normal build back on E1)
- [x] Backup gamepad G2: takes over when G1 fails and keeps control; own stick calibration (`STICK_RANGES`). Tested by unplugging G1
- [ ] Battery reading sags to ≈ 6.3 V under motor load, below the 6.4 V cutoff: check with a multimeter under load before a long drive (see 2.3)

---

## 1. Safety & bugs

- [x] 🔴 **The car can keep driving for up to 5 s with no commands.** All three safety stops are checked in `loop()`. `server.handleClient()` can block for up to 5 s (`HTTP_MAX_SEND_WAIT`) while it reads a request that stalls halfway or sends a response to a client that stopped answering, and the loop stops during that time. If a phone loses Wi-Fi in the middle of a request, the motors keep running until the wait ends.
  *Fix:* move the motor timeouts into their own FreeRTOS task (or an `esp_timer`) that stops the motors no matter what `loop()` is doing. Optionally also switch to an async web server or WebSocket (see 2.1).
- [x] 🔴 **A late "forward" request can restart the car after STOP.** Each web command is a separate `fetch()`, which can use its own TCP connection, so requests can arrive out of order. A "forward" that arrives just after "stop" drives the car again for up to 500 ms.
  *Fix:* add a sequence number to each request (`/cmd?c=forward&seq=42`) and ignore anything older than the last one. A WebSocket also fixes this, because it keeps messages in order.
- [x] 🔴 **Instant reversal.** The web page can switch straight from forward to backward (hold W, press S) without stopping in between. The gamepad already stops first. Instant reversal causes a big current spike, which can reset E1.
  *Fix:* in the car's firmware, stop the motors for about 50 ms before any change of direction, so it works for every input.
- [x] 🟡 **Any gamepad can take over.** The car accepts packets from any sender. Two gamepads, or anyone sending the same packet format, would take turns controlling it, and a different gamepad resets the relay press count.
  *Fix:* lock onto the first sender's MAC address (`info->src_addr`) until it times out, or pair with a fixed MAC address. **Done:** fixed MACs (`GAMEPAD_MACS`, G1 and G2).
- [x] 🟡 **The gamepad assumes its calibration worked.** If the stick is pushed during boot, the center is wrong and the car may drive as soon as the gamepad starts.
  *Fix:* don't compare against 2048. This stick rests at about X=2553, Y=2522, roughly 500 above the ideal center. Instead, check that the 20 calibration readings are steady (max − min below ~100), and repeat the calibration until they are. Optionally also reject a center outside a wide range such as 1500–3200. **Done:** requires steady readings in the middle 40 % of each axis; tested by holding the stick forward through a reset.
- [x] 🟡 **The gamepad gives no feedback when its radio fails to start.** If `esp_now_init()` or `add_peer` fails, `setup()` returns and the gamepad does nothing, with no sign of it except on the serial port.
  *Fix:* retry, or call `ESP.restart()` after a delay, and show the error on the LED (see 2.3). **Done:** 3 attempts, then red LED and a restart after 5 s. Test with `--build-property "compiler.cpp.extra_flags=-DSIMULATE_RADIO_FAILURE"`.
- [x] ⚪ **The relay pin briefly goes LOW at boot.** No longer an issue: the driver-select relay switches on HIGH, so LOW at boot is "off".

## 2. Improvements to current functionality

### 2.1 Web control
- [x] 🟡 **Show status on the page.** Add a `/status` JSON endpoint (relay state, gamepad connected, who's in control, last command) and poll it, or push it over a WebSocket. Right now the page can't show whether the relay is on or whether the car is even reachable.
- [x] 🟡 **Show connection loss on the page.** If `fetch` fails or the status goes stale, grey out the controls and show "Disconnected".
- [ ] 🟡 **Switch to a WebSocket** instead of a new HTTP request every 150 ms. It's lower latency, keeps messages in order and doesn't block the loop. This needs a library such as `ESPAsyncWebServer` / `AsyncTCP`, or `WebSockets` by Links2004.
- [x] ~~Make the relay a single toggle button~~ Obsolete: the relay is now the driver selector, not controlled from the page.
- [ ] ⚪ **Keys interfere when several are held.** Releasing one key while holding another sends STOP. Track which keys are held and fall back to the one still held.
- [ ] ⚪ **The page re-sends a command that's already active.** `start()` returns early if the command is already active, but the keyboard's auto-repeat still fires `keydown`. It's harmless, but the code could check `event.repeat`.

### 2.2 Driving
- [x] 🟡 **Speed control.** PWM on the direction inputs (no rewiring; PWMA/PWMB stay on 3V3). The gamepad sends throttle + steering, the car mixes them (turning while driving) and ramps each wheel. **Still to do:** tune `MOTOR_MIN_DUTY_PERCENT` and the dead zone on the car.
  - [ ] add a speed slider to the web page
- [ ] 🟡 **Configurable stop mode.** Coasting (both inputs LOW) is used now. Braking (both HIGH) stops faster; make it an option.
- [x] 🟡 **Check the motor directions on the car.** The right motor is wired reversed and `RIGHT_MOTOR_DIRECTION = -1` corrects it. Verified on the car: W/S drive forward/backward and A/D turn left/right.

### 2.3 Feedback / telemetry
- [x] 🟡 **Status LED on both boards.** Built-in RGB LED on GPIO8; colors are listed in the README under "Status LEDs". The gamepad can't show "link OK" until the next item is done.
- [x] 🟡 **Confirm the link back to the gamepad.** ESP-NOW broadcasts never get a delivery confirmation, so the gamepad can't tell whether the car hears it. Either the car sends a small reply packet (relay state, battery), or the gamepad sends directly to the car's MAC address, so `esp_now_send_status_t` actually shows whether delivery worked. **Done:** the gamepad sends directly to the car's MAC; blinking yellow LED when deliveries stop.
- [ ] 🟡 **Measure the battery voltage.** Wire a resistor divider from the 2S pack to an ADC pin. Show the voltage on the web page and stop the motors below about 6.4 V (3.2 V per cell). This also makes up for the missing BMS cutoff. **Firmware done** (GPIO0, 10k/3.3k divider). **Divider wired** (top end on the buck's IN+); measured 1.96 V at 8.03 V battery. Still to do: compare the shown voltage with a multimeter at the same moment (the page showed about 6.6 V under load, 7.8 V without), test the cutoff.

## 3. Cleanups

- [x] ⚪ **Replace the magic numbers** `0..4` for commands with an `enum class Command : uint8_t { Stop, Forward, Backward, Left, Right }` shared by both sketches. `commandName()` and the web routes can then use it.
- [x] ⚪ **One shared protocol header.** `ControlPacket`, the magic byte, the version, `RADIO_CHANNEL` and the command enum are copied in both sketches. Move them to a local library (for example `libraries/RobotProtocol/RobotProtocol.h`) and build with `arduino-cli compile --libraries libraries`. Add `static_assert(sizeof(ControlPacket) == 8)` so a change in size fails at compile time.
- [x] ⚪ **Remove the redundant timeout.** `MOTOR_TIMEOUT_MS` is now the 500 ms timeout enforced by `driveTask()`.
- [x] ⚪ **Bundle the motor state.** One `Wheel` struct per wheel: its pins, mounting direction, ramp and PWM output (`rightWheel`, `leftWheel`).
- [x] ⚪ **Move the web page out of the `.ino`.** Put the HTML in a `web_page.h` (still `static const char[]`) so `RobotMain.ino` holds only logic.
- [x] ⚪ **Name the timing constants consistently.** All use `_MS` and sit in a "Timing" block at the top of each sketch (battery timings stay with the battery code); the LED blink rates and the calibration retry are named constants now.
- [x] ⚪ **Move the Wi-Fi name and password into a `config.h`**, with a committed `config.example.h`. Note: the old password `robotcar123` is still in the git history; change it in `config.h` before making the repository public.

## 4. Tooling

- [ ] ⚪ **Set up code completion in VSCodium.** Install the clangd extension and generate `compile_commands.json` with `arduino-cli compile --only-compilation-database --build-path build/<sketch>`. Then add a `.clangd` file pointing at it.
- [ ] ⚪ **Compile check on every push.** A GitHub Actions workflow (`arduino/compile-sketches`) that builds both sketches for `esp32c6`.
- [ ] ⚪ **Pin the core version** in the README (currently 4.0.0) so the project still builds after future core updates.

## 5. Hardware (not code)

- [ ] 🔴 Protected 18650 cells or a 2S BMS, plus a fuse and a power switch on the battery output.
- [x] 🔴 Set the buck converter to 5.0 V with a multimeter **before** connecting E1. (Done for the replacement buck, 2026-12-04.)
- [ ] 🟡 ≥ 470 µF capacitor (≥ 16 V) across VM and GND near the TB6612s.
- [x] 🟡 Don't power a board from USB-C and the 5 V pin at the same time while flashing: take its 5V wire off the rail (README, "Power").
- [x] ~~Pull-up resistor (10 kΩ to 5 V/VCC) on the relay IN pin~~ **Don't:** S is connected to E2 GPIO22, and ESP pins take 3.3 V max. Not needed for the Keyes_SR1y module.
