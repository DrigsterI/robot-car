# Robot Car

A two-wheeled robot car built on ESP32-C6 boards. You can drive it two ways:

- **Handheld gamepad**: a second ESP32 with a joystick, whose built-in push button toggles the relay. It talks to the car directly over ESP-NOW, with no router in between.
- **Web page**: any phone or laptop that joins the car's own Wi-Fi network.

The car also has firmware support for a relay, which you toggle with the gamepad button or the web page. The relay isn't wired up yet.

**Goal: redundancy.** The finished car will have two ESP32-C6 controllers (E1, E2) and two motor drivers, so it keeps driving if one of them fails. Right now only E1 and one driver are installed. See [Future plans](#future-plans).

```
robot-car/
  RobotMain/RobotMain.ino              # firmware for the car
  RobotMain/web_page.h                 # the car's control web page (HTML/CSS/JS)
  HandheldGamepad/HandheldGamepad.ino  # firmware for the controller
  JoystickCalibration/                 # one-off tool: measures the stick, suggests thresholds
  libraries/RobotProtocol/             # shared by both sketches: channel, MACs, packet, commands
  .vscode/tasks.json                   # VSCodium build / upload / monitor tasks
```

---

## Functions

### Handheld gamepad (`HandheldGamepad`)

| Feature | Behaviour |
|---|---|
| Stick calibration | At boot it averages 20 readings as the stick's center, but only accepts them if they're steady (max − min ≤ 100) and in the middle part of each axis (more than 30 % away from both ends). Otherwise the LED stays **yellow**, it prints "Let go of the stick" every second and retries. The radio stays off until then, so the car can't drive from a stick that was pushed during power-on. |
| Direction reading | Reads the stick every 10 ms and takes the middle value of 3 readings to filter out noise. |
| Deadzone (hysteresis) | Measured as a percentage of the stick's travel on the side it is pushed to: it starts moving at **45 %** (`MOVE_PERCENT`) and keeps moving until the stick is back under **25 %** (`RELEASE_PERCENT`). This keeps every direction equally sensitive even if the two sides of an axis have different travel. The ends are set in `JOYSTICK_X/Y_MIN/MAX`. |
| Debounce | A new direction must be read 4 times in a row (about 40 ms) before it counts. Switching directions always goes through STOP first. |
| Relay button | Each press toggles the relay on the car. The button is debounced (25 ms), and holding it down counts as one press. |
| Radio | Sends a control message every **30 ms** over ESP-NOW on Wi-Fi channel **6**, **directly to the car** (`CAR_MAC`, E1's soft-AP MAC `20:6e:f1:08:a2:a9`). The car's radio acknowledges each packet, so the gamepad knows whether the car is receiving: the link counts as lost after 300 ms without an acknowledgement. The serial output shows `link=ok` / `link=lost`. |

Directions: 0 = stop, 1 = forward, 2 = backward, 3 = left, 4 = right. Only one direction at a time; there's no diagonal driving.

### Robot car (`RobotMain`)

| Feature | Behaviour |
|---|---|
| Wi-Fi network | Creates its own network **`Robot-Car`**, password **`robotcar123`**, on channel 6 |
| Web control | Open **http://192.168.4.1**. Hold an arrow button or a **W/A/S/D** key to drive. **Space** or **STOP** stops. Separate buttons turn the relay on and off. |
| Gamepad receiver | Listens for ESP-NOW messages on the same channel. **Only accepts packets from G1's MAC address** (`GAMEPAD_MAC` in `RobotMain`), and ignores anything with the wrong ID byte, version or length. Rejected senders are logged on the serial port at most every 5 s, with their MAC address. |
| Who's in control | **The web page wins.** While web commands are arriving, the gamepad's movement commands are ignored. The gamepad's relay button still works. |
| Motor control | TB6612FNG motor driver. Full speed only, no speed control. To stop, it switches the motors off and lets the wheels coast. Every change of direction first coasts for 100 ms (`DIRECTION_CHANGE_PAUSE_MS`), so the motors never reverse instantly. |

#### Serial output

At boot the car waits up to 1.5 s for a serial monitor to connect, so the startup messages can be seen. Without USB, startup is just 1.5 s slower. After that it prints events (gamepad connected/lost, commands, relay, safety stops, rejected senders) and a status line every 2 s:

```
STATUS control=gamepad motors=stop relay=off gamepad=connected battery=7.42V(ok) safetyStops=0 rejected=0 uptime=6s
```

| Field | Meaning |
|---|---|
| `control` | Who's in control: `web`, `gamepad` or `none` |
| `motors` | What the motors are actually doing (from the drive task): `stop`, `forward`, `backward`, `left`, `right` |
| `relay` | `on` / `off` |
| `gamepad` | `connected` if packets from G1 arrived in the last 450 ms |
| `safetyStops` | How often the drive task stopped the motors because commands stopped arriving |
| `battery` | Battery voltage and state: `none`, `ok`, `low` or `empty` (see Battery monitoring) |
| `rejected` | ESP-NOW packets dropped because they weren't from G1 |

#### Battery monitoring

A voltage divider feeds the 2S pack's voltage to GPIO0 (10 kΩ from battery + to GPIO0, 3.3 kΩ from GPIO0 to GND, so 8.4 V becomes 2.08 V). The car samples it every 100 ms and smooths the result.

| State | Condition | Effect |
|---|---|---|
| `none` | Below 3.0 V, or never seen above 6.6 V | No battery, for example on USB only. **No cutoff**, so an unconnected or floating pin can't disable the motors. |
| `ok` | Seen at ≥ 6.6 V for 2 s | Battery present, cutoff armed |
| `low` | Below 6.8 V (3.4 V per cell); clears above 6.9 V | Warning: the LED flickers off once a second, and the web page shows the battery in amber |
| `empty` | Below 6.4 V (3.2 V per cell) **for 3 s straight** | **Motors disabled until restart.** The LED blinks red. The 3 s keep a short dip, when the motors start, from triggering it. |

**Testing the cutoff without draining the battery:** build with `--build-property "compiler.cpp.extra_flags=-DBATTERY_TEST_EMPTY_V=8.6f"`. That moves `empty` to 8.6 V, above any 2S voltage, so a charged pack goes `ok` → `low` → `empty` within a few seconds. The serial output starts with `TEST BUILD: battery cutoff at 8.60 V`. **Upload the normal build afterwards**, or the car never drives on battery.

Charge the cells and restart the car to clear `empty`. If the shown voltage differs from a multimeter, set `BATTERY_CALIBRATION` in `RobotMain` to *multimeter ÷ shown*.

#### Safety stops

The car stops by itself when any of these happens:

| Condition | Timeout |
|---|---|
| No message from the gamepad | 450 ms |
| No command from the web page (the page resends every 150 ms while you hold a button) | 500 ms |
| No movement command of any kind (checked by a separate task, see below) | 500 ms |

The last timeout is checked by `driveTask()`, a separate FreeRTOS task that is the only code allowed to write the motor pins. Because it doesn't depend on `loop()`, it still stops the car while `loop()` is blocked, for example for up to 5 s while the web server reads a request that stalls halfway, or sends a response to a phone that lost its connection.

The web page also sends a stop when you release a button or key, or switch away from the browser tab.

#### Web addresses

| Address | Action |
|---|---|
| `/` | Control page |
| `/forward`, `/backward`, `/left`, `/right` | Drive (must be resent within 500 ms or the car stops) |
| `/stop` | Stop and hand control back to the gamepad |
| `/relay-on`, `/relay-off` | Turn the relay on or off |
| `/status` | JSON with the same fields as the serial status line: `control`, `motors`, `relay`, `gamepad`, `safetyStops`, `rejected`, `uptime` |

The page polls `/status` every 500 ms and shows it in a status bar above the controls. If the car doesn't answer for 1.5 s, the bar shows **Disconnected** and the controls are greyed out. They still send commands, so STOP keeps trying.

The page adds `?sid=<random page id>&seq=<counter>` to every request. Requests can arrive out of order, so the car ignores any drive request (`/forward` … `/stop`) older than the newest one it has handled, and does the same separately for relay requests. Requests without `sid`, such as from `curl`, are always accepted.

### Status LEDs

Both boards use their built-in RGB LED (GPIO8) at low brightness (`LED_LEVEL`).

| Car (E1) | Meaning |
|---|---|
| 🟡 Yellow | Waiting: no gamepad and no web control |
| 🟢 Green | Gamepad connected and in control |
| 🔵 Blue | Web page in control |
| 🟣 Magenta, 1 s | Safety stop: drive commands stopped arriving |
| 🔴 Red | Error: radio or drive task failed to start (motors disabled if it's the drive task) |
| 🔴 Blinking red | Battery empty: motors disabled until restart |
| Any color, flickering off once a second | Battery low |

| Gamepad (G1) | Meaning |
|---|---|
| 🟢 Green | Car receiving, stick centered |
| 🩵 Cyan | Car receiving a drive command |
| 🟡 Blinking yellow | **No link:** the car hasn't acknowledged a packet for 300 ms (car off, out of range or wrong `CAR_MAC`) |
| 🟡 Steady yellow | At power-on: waiting for the stick to be released |
| ⚪ White flash | Relay button pressed |
| 🔴 Red | Radio failed to start after 3 attempts. The gamepad restarts itself after 5 s and tries again. |

An acknowledgement only means the car's radio received the packet. It doesn't confirm the car accepted it (for example, if the car's `GAMEPAD_MAC` doesn't match). The car's LED (green) and its `rejected` counter show that.

### Radio message format

8 bytes, defined once in `libraries/RobotProtocol/RobotProtocol.h` together with the radio channel, both MAC addresses and the `Command` enum. Both sketches include it, so they can't drift apart. A `static_assert` stops the build if the packet size changes. When you change the layout, increase `PACKET_VERSION` and upload **both** boards.

| Byte(s) | Field | Value |
|---|---|---|
| 0 | `magic` | ID byte, always `0xA5` |
| 1 | `version` | `2` |
| 2 | `command` | `CMD_STOP` 0, `CMD_FORWARD` 1, `CMD_BACKWARD` 2, `CMD_LEFT` 3, `CMD_RIGHT` 4 |
| 3 | `relayPressCount` | How many times the button has been pressed (wraps around at 255) |
| 4–7 | `senderSession` | Random number picked each time the gamepad boots |

---

## Pinout

### Robot car: E1

| ESP32-C6 pin | Connects to | Notes |
|---|---|---|
| GPIO18 | TB6612FNG **AIN1** | Right motor (AO1/AO2) |
| GPIO19 | TB6612FNG **AIN2** | Right motor |
| GPIO20 | TB6612FNG **BIN1** | Left motor (BO1/BO2) |
| GPIO21 | TB6612FNG **BIN2** | Left motor |
| GPIO22 | Relay module **IN** | *Not connected yet.* Relay switches on when the pin is LOW |
| GPIO0 | Battery divider midpoint (10 kΩ to battery +, 3.3 kΩ to GND) | Battery voltage ÷ 4.03 |
| GPIO8 | Built-in RGB LED | Status LED |
| 3V3 | TB6612FNG **VCC**, **PWMA**, **PWMB**, **STBY** | PWMA/PWMB tied high means motors always run at full speed |
| 5V | Buck converter 5 V output | Powers E1 |
| GND | TB6612FNG GND, buck GND, battery − | **All grounds must be connected together** |
| — | TB6612FNG **VM** | Buck converter 5 V output |

| TB6612FNG output | Motor |
|---|---|
| AO1 / AO2 | Right motor |
| BO1 / BO2 | Left motor |

### Power (car)

| Part | Details |
|---|---|
| Battery | 2 × 18650 Li-ion **in series (2S)**: 6.0–8.4 V, 7.4 V nominal |
| DC-DC converter | LAOMAO DM0019X6 step-down (buck), set to **5 V** output |
| Motor driver | TB6612FNG module (board marked TB408A2) |
| Boards | E1 (ESP32-C6, runs `RobotMain`, MAC `20:6e:f1:08:a2:a8`). E2 (ESP32-C6) is not connected yet. G1, the gamepad, has MAC `20:6e:f1:09:b1:b4`. |

```
2S 18650 (6.0–8.4 V) ──► Buck DM0019X6 (5 V out) ──┬──► E1 5V pin
        │                                           ├──► TB6612FNG VM (motors)
        │                                           └──► Relay module VCC (not connected yet)
        └── 10 kΩ ──┬── E1 GPIO0 (battery voltage)
                    └── 3.3 kΩ ── GND
Battery − ─── Buck GND ─── E1 GND ─── TB6612FNG GND
```

The divider draws about 0.6 mA from the battery all the time, even with the car idle. A power switch on the battery output stops that.

- **Tune the buck converter before connecting anything.** Adjust it to 5.0 V with a multimeter first. If it's set too high, it can destroy the ESP32.
- **Never power E1 from USB-C and the 5 V pin at the same time** unless the board has a protection diode. Disconnect the battery while flashing, or check the board's schematic first.
- **The cells have no protection.** Without a charger/BMS there's no cutoff for over-discharge, overcharge or short circuit. Use cells with built-in protection or add a 2S BMS, and charge them in an external charger. Don't let either cell drop below about 3.0 V.
- **Add a capacitor on the 5 V rail** (≥ 470 µF near the TB6612 VM pin). Without it, the current spike when the motors start can dip the 5 V rail enough to reset E1.

### Handheld gamepad

| ESP32-C6 pin | Connects to | Notes |
|---|---|---|
| GPIO0 | Joystick **VRX** | Analog input |
| GPIO1 | Joystick **VRY** | Analog input |
| GPIO10 | Joystick **SW** (press the stick down) | Relay button. Uses the board's internal pull-up resistor. Don't use GPIO8 (RGB LED, boot strapping) or GPIO12/13 (USB). |
| 3V3 / GND | Joystick **+5V/VCC** and **GND** | **Must be 3V3, not 5V.** On 5V the stick outputs up to 5 V, more than the ESP32's pins can take. |
| GPIO8 | Built-in RGB LED | Status LED |
| GPIO9 | Board's **BOOT** button | Only used by `JoystickCalibration` |
| USB-C | USB power (power bank or PC) | No battery yet |

---

## Future plans

**Redundancy:** add E2 (already on the car, not wired) and a second TB6612FNG, so the car keeps driving if one ESP32 or one driver fails. Not started yet. Points to settle first:

- Never let two drivers drive the same motor at once. Either give each driver its own motors, or wire each driver's **STBY** pin to a GPIO so only one driver is switched on.
- E1 and E2 need a way to decide who drives, for example a regular "I'm alive" signal from E1 that E2 watches.
- Only one board should host the `Robot-Car` network.
- The gamepad sends only to E1 (`CAR_MAC`). For E2 to listen as well, add it as a second ESP-NOW peer and send to both, or go back to broadcasting with a reply packet from the car for the link status.
- The battery and buck converter remain a single point of failure.

---

## Building & flashing

Requires **Arduino-ESP32 core 3.3 or newer** (tested to compile with 4.0.0). The ESP-NOW callback signatures don't exist in older versions. For the same reason, PlatformIO's official `espressif32` platform can't build this code; use `arduino-cli` or the community *pioarduino* fork instead.

```sh
arduino-cli config add board_manager.additional_urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
arduino-cli core update-index
arduino-cli core install esp32:esp32

FQBN=esp32:esp32:esp32c6:CDCOnBoot=cdc   # CDCOnBoot=cdc is needed for Serial output over the board's USB

arduino-cli compile --fqbn $FQBN --libraries libraries RobotMain
arduino-cli upload  --fqbn $FQBN -p /dev/ttyACM0 RobotMain
arduino-cli monitor -p /dev/ttyACM0 -c baudrate=115200
```

Repeat for `HandheldGamepad`. Run `arduino-cli board list` to find the port. **With both boards plugged in, check which one is on which port before uploading.** Both show up as "ESP32 Family Device". The upload output prints the board's `BASE MAC`, or run `esptool --port /dev/ttyACM1 read-mac` (in `~/.arduino15/packages/esp32/tools/esptool_py/*/`) and compare it with the MAC addresses under Power (car). `read-mac` can leave the board in flashing mode with its firmware stopped (the LED keeps its last color). Unplug and replug it, or upload again, afterwards. On Arch-based Linux, add your user to the `uucp` group for serial port access.

### In VSCodium

Open the `robot-car` folder, then use **Terminal → Run Task…**:

| Task | What it does |
|---|---|
| **Compile** (also **Ctrl+Shift+B**) | Builds the sketch you pick, with all warnings on |
| **Upload** | Builds and flashes the sketch you pick to the port you enter |
| **Serial monitor** | Opens the serial output at 115200 baud |
| **List boards** | Shows the connected boards and their ports |

Close the serial monitor before uploading, because both need the same port.

---

## Joystick calibration

`JoystickCalibration` is a separate sketch for the handheld (G1). It measures the stick and prints suggested settings for `HandheldGamepad`. Use it after replacing the joystick, or when the gamepad drives in the wrong direction or reacts too late or too early.

1. Upload `JoystickCalibration` to G1 and open the serial monitor (115200 baud).
2. Follow the prompts. Press the board's **BOOT** button to confirm each step. The joystick's own button isn't used, because pressing it moves the stick. Between steps, the monitor only shows the next instruction.
   1. **Center:** let go of the stick, press BOOT. It takes 200 readings and asks again if the stick moved.
   2. **Range:** recording starts right away, and the range measured so far is printed every second. Move the stick slowly around its edge a few times, then press BOOT.
   3. **Forward:** hold the stick fully forward and press BOOT.
   4. **Right:** hold the stick fully right and press BOOT.

   Don't hold BOOT while the board resets, or it starts in flashing mode instead.
3. Read the results:
   - center, noise at rest and the range of each axis
   - which way forward and right are, and whether that matches the code (forward = Y decreasing, right = X increasing). If not, it says what to change.
   - suggested `JOYSTICK_X/Y_MIN/MAX` (the measured ends of each axis), `MOVE_PERCENT` (45 %) and `RELEASE_PERCENT` (25 %, raised if the noise at rest is high)
4. Copy the suggested values into `HandheldGamepad.ino` and upload `HandheldGamepad` again.

Last calibration of this stick (powered from 3V3): center X=1619 Y=1598, noise 20/44, range X 0..3303 and Y 0..3307, orientation OK.

You don't need to copy the center: `HandheldGamepad` measures it at every boot.

---

## Caveats

1. **The right motor is wired reversed.** `RIGHT_MOTOR_DIRECTION = -1` in `RobotMain` makes up for it. If you rewire a motor, flip its `*_MOTOR_DIRECTION` constant instead of changing the drive code.
2. **The relay may click at power-on.** GPIO22 floats until `setup()` drives it HIGH, and the relay switches on when the pin is LOW. Add a pull-up resistor on IN if the click matters.
3. **Weak authentication.** The car only accepts gamepad packets from G1's MAC address, but a MAC address can be faked, so this keeps out other gamepads, not a determined attacker. Anyone who knows the Wi-Fi password can use the web page. **To use a different gamepad**, put its MAC into `GAMEPAD_MAC` in `RobotProtocol.h`. **To use a different car board**, put its soft-AP MAC (printed at boot as "Car radio MAC") into `CAR_MAC` in `RobotProtocol.h`. The car logs the MAC of any rejected sender, or you can read it with `udevadm info -q property -n /dev/ttyACM0 | grep ID_SERIAL_SHORT`.
4. **Full speed only.** PWMA/PWMB are tied to 3V3. Connect them to GPIOs and use `analogWrite`/LEDC to get speed control.
5. **Shared settings need both boards uploaded.** `RADIO_CHANNEL`, the MAC addresses and the packet format live in `RobotProtocol.h`. After changing any of them, upload **both** `RobotMain` and `HandheldGamepad`, or they won't understand each other.
6. **Builds need `--libraries libraries`.** Without it, `arduino-cli` can't find `RobotProtocol.h`. The VSCodium tasks already pass it.
7. **Joystick direction depends on how it's mounted.** Stick up (Y below center) means forward. If yours is mounted rotated, swap the comparisons in `getCommand()`.
8. **Let go of the stick at power-on.** If it's pushed, the gamepad waits (yellow LED) until it's released. A stick held only slightly off center, within the middle 40 %, can still be accepted as the center and would make that direction a bit more sensitive.
9. **The relay button is on the stick.** Pressing the stick down to toggle the relay can tilt it a little. The 45 % threshold and the 40 ms direction filter should keep this from moving the car, but a hard, sideways press could cause a short movement command.

### Fixed

- The safety stops ran in `loop()`, so the car could keep driving for up to 5 s while the web server was stuck on a stalled request or response. A separate task now owns the motor pins and stops them 500 ms after the last drive command.
- A "forward" request arriving after a newer "stop" could restart the car. Web requests now carry a page id and a counter, and older ones are ignored.
- The web page could reverse the motors instantly (hold W, press S), causing a current spike that can reset E1. The drive task now coasts for 100 ms before any change of direction, whatever the input.

- The web page's 4.7 KB HTML was copied onto the stack on every page load, which could crash the car. It is now `static`, so it stays in flash.
- The relay could toggle by itself when the car rebooted while the gamepad stayed on. The car now takes the gamepad's current press count when it first hears it.
- The gamepad stopped transmitting for good if an ESP-NOW send confirmation was lost. It now retries after 100 ms.
