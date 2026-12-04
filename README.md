# Robot Car

A two-wheeled robot car with **redundant control**: **two joystick remotes** and **two controllers on the car**. If the active controller fails or loses communication, the standby controller takes over automatically; if the gamepad in control fails, the other gamepad takes over. The **two motor drivers are never enabled at the same time**.

| Board | Role | Firmware |
|---|---|---|
| **G1** | Handheld gamepad (joystick), **main** | `HandheldGamepad` |
| **G2** | Handheld gamepad, **backup**: takes over when G1 fails | `HandheldGamepad` (same firmware; picks its stick calibration by MAC) |
| **E1** | Car controller, **primary**: drives by default, hosts the web page | `RobotMain` |
| **E2** | Car controller, **standby**: takes over when E1 fails | `RobotMain` (same firmware; the role comes from the board's MAC) |

You can drive with a gamepad (ESP-NOW radio, no router needed), or from a phone/laptop on E1's own Wi-Fi network.

**Build status:** everything is wired and the failover tests pass on battery. Details, measurements and open steps: [`BUILD_LOG.md`](BUILD_LOG.md).

```
robot-car/
  RobotMain/RobotMain.ino              # firmware for both car controllers (E1 and E2)
  RobotMain/web_page.h                 # E1's control web page (HTML/CSS/JS)
  HandheldGamepad/HandheldGamepad.ino  # firmware for both gamepads (G1 and G2)
  JoystickCalibration/                 # one-off tool: measures a stick, suggests its limits
  libraries/RobotProtocol/             # shared: channel, MACs, packet
  tools/upload.sh, tools/monitor.sh    # upload to / read from a board by name (E1, E2, G1, G2)
  tools/clangd-setup.sh                # compile_commands.json for code completion
  .vscode/tasks.json                   # VSCodium build / upload / monitor tasks
  .github/workflows/compile.yml        # compile check on every push (core 4.0.0)
```

---

## Redundancy and failover

```
                 ESP-NOW (every 30 ms, to both)
      G1, G2 ───────────────┬──────────────────┐
                            ▼                  ▼
                           E1 ◄── UART link ──► E2
                        (primary)  20 ms    (standby)
                            │                  │  GPIO22
                    AIN/BIN │                  │──────► relay module IN
                            ▼                  ▼
                       TB6612 #1          TB6612 #2
                         STBY ◄── NC ─ relay ─ NO ──► STBY
                            │       COM ← 5 V          │
                            └────► same 2 motors ◄─────┘
```

**Only one driver can be enabled.** The relay routes the STBY (enable) signal to driver 1 (relay off, contact NC) **or** to driver 2 (relay on, contact NO). A relay contact can't touch both sides; while it switches, neither is connected, so both drivers are briefly *off*, never both on. Each STBY has a pull-down resistor, so the driver that isn't selected is firmly off.

**The relay falls back to E1.** Only E2 drives the relay. If E2 is unpowered, resetting or crashed (reset by its watchdog), its pin releases, the relay drops out and driver 1 / E1 is in charge.

### Who drives

E1 and E2 send each other a 4-byte status frame every 20 ms over UART: *alive*, *hears the gamepad*, *active*, *battery empty*.

| Situation | Result |
|---|---|
| Normal | E1 drives with driver 1, E2 stands by (relay off) |
| **E1 crashes, hangs, resets or loses power** | E2 gets no frames for 200 ms → **E2 takes over** (relay on) about 0.3 s later |
| **E1 loses the gamepad** (its radio, range, interference) while E2 still hears it | **E2 takes over** after 100 ms |
| E2 is driving and **E2 fails** | Relay drops out (watchdog reset or power loss) → **E1 drives again** |
| E2 is driving and **loses the gamepad** while E1 still hears it | **E2 hands back** to E1 |
| E1 recovers while E2 drives | E2 keeps driving (no automatic switch back, so it can't flip back and forth). E1 waits as standby. |
| Both lose the gamepad | The car stops (no commands), nobody switches |
| UART link broken, both alive | E2 assumes E1 failed and takes over through the relay. E1 keeps sending to driver 1, which the relay has disabled, so it can't move the car |
| Battery empty (measured by E1) | E1 tells E2 over the link; **neither** drives until restart |

Switch conditions must hold for 100 ms, and the relay switches at most once per second, so a short glitch can't make it flip back and forth.

"Hears the gamepad" means *either* gamepad, so the controller failover and the gamepad failover work independently.

### Which gamepad drives

Each controller decides for itself, from the packets it receives:

| Situation | Result |
|---|---|
| Start, both gamepads on | **G1** is in control; G2's stick does nothing |
| **G1 fails** (no packets for 450 ms) | **G2 takes over** |
| G1 comes back while G2 is in control | **G2 keeps control** until G2 itself is lost |
| The gamepad in control fails, the other is alive | The other takes over |
| Neither gamepad is heard | The car stops |

### What makes it safe

- **Control task + watchdog:** in each controller, everything that affects the motors (gamepad, link, takeover, relay, motor pins) runs in `controlTask()`, every 10 ms. A hardware watchdog restarts the board if that task stops for **1 s**. `loop()` only serves the web page and prints status, so a slow web client can't delay a takeover or a stop.
- **The inactive controller keeps its motor pins at STOP.** Even if the relay failed, it wouldn't drive.
- **Every stop rule still applies** on the active controller: gamepad timeout, web timeout, 100 ms coast before a wheel reverses, battery cutoff.

### Limitations

- **The web page is on E1.** While E2 drives, the page shows *Driver: E2 (web control off)*: only the gamepad works.
- **Single points of failure remain:** the battery, the buck converter, the relay itself, and the motors and their wiring.
- **The battery is measured by E1 only.** If E1 is dead, E2 has no low-voltage cutoff.

---

## Functions

### Handheld gamepad (`HandheldGamepad`)

| Feature | Behaviour |
|---|---|
| Stick calibration | At boot it averages 20 readings as the stick's center, but only accepts them if they're steady (max − min ≤ 100) and in the middle part of each axis (more than 30 % away from both ends). Otherwise the LED stays **yellow**, it prints "Let go of the stick" every second and retries. The radio stays off until then, so the car can't drive from a stick that was pushed during power-on. |
| Stick reading | Reads the stick every 10 ms and takes the middle value of 3 readings to filter out noise. |
| Proportional control | Sends **throttle** (stick forward/back) and **steering** (left/right), each −100…100. Per axis, as a percentage of the travel on that side: **0 inside 12 %** (`DEADZONE_PERCENT`), **100 from 95 %** (`FULL_SCALE_PERCENT`), and an **expo curve** in between (`EXPO_PERCENT` = 70: half the stick gives about 24 %, so small movements are gentle). **Steering is limited to 30 %** at full deflection (`STEERING_MAX_PERCENT`). The ends of each axis are in `STICK_RANGES`, one row per gamepad (see "Joystick calibration"). |
| Identity | At boot it prints `Gamepad G1` or `G2` (by MAC) and uses that gamepad's stick limits. An unknown MAC gets a warning: the car would ignore it. |
| Button | The stick's push button (SW) isn't used. |
| Radio | Sends a control message every **30 ms** over ESP-NOW on Wi-Fi channel **6**, **directly to both controllers** (`PRIMARY_RADIO_MAC`, `STANDBY_RADIO_MAC`). Each controller's radio acknowledges its copy; a link counts as lost after 300 ms without acknowledgement. Serial output shows `link=E1+E2`, `E1`, `E2` or `lost`. If `STANDBY_RADIO_MAC` is all zeros, it sends to E1 only. |

The car mixes throttle and steering into the wheel speeds, so it can turn while driving: forward + right is a right curve, steering alone turns on the spot.

### Car controllers (`RobotMain`)

| Feature | Behaviour |
|---|---|
| Role | Read from the board's base MAC at boot: `PRIMARY_BASE_MAC` = E1, anything else = E2. |
| Radio start | Checks that Wi-Fi started on channel 6 (up to 3 attempts; otherwise **red LED** and `Wi-Fi start failed`), and warns if the board's radio MAC doesn't match `RobotProtocol.h` (the gamepads couldn't reach it). |
| Wi-Fi (E1) | Creates the network **`Robot-Car`** on channel 6. Name and password are in **`RobotMain/config.h`** (not committed; copy `config.example.h` to start). E2 has no network of its own. |
| Web control (E1) | Open **http://192.168.4.1**. Hold an arrow button or a **W/A/S/D** key to drive (full speed; left/right turn on the spot). With several keys held, the newest drives; releasing it goes back to the one still held. **Space** or **STOP** stops. |
| Gamepad receiver | **Only accepts packets from G1's and G2's MAC addresses** (`GAMEPAD_MACS`), and ignores anything with the wrong ID byte, version or length. Rejected senders are logged at most every 5 s, with their MAC. Logs `Gamepad G2 in control` etc. when control changes. |
| Who's in control | **The web page wins** on E1: while web commands arrive, the gamepad's movement commands are ignored. |
| Motor control | TB6612FNG. Speed by **20 kHz PWM on the direction inputs** (AIN/BIN; PWMA/PWMB stay tied to 3V3): one input HIGH, the other PWMed, so the motor alternates between driving and braking. Any non-zero speed starts at **20 % duty** (`MOTOR_MIN_DUTY_PERCENT`, the motors don't turn below it). |
| Mixing | Left = throttle + steering, right = throttle − steering. If one wheel would need more than 100 %, both are scaled down together. |
| Ramps | Each wheel speeds up from 0 to full in **250 ms** (`WHEEL_ACCEL_MS`) and slows down at once. A wheel that changes direction first coasts for **100 ms**, so it never reverses instantly. Stopped = both inputs LOW (coast). |

#### Serial output

At boot each controller waits up to 1.5 s for a serial monitor, then prints its role, its radio MAC and events (G1/G2 connected/lost, which gamepad is in control, link OK/LOST, TAKEOVER/HANDBACK, safety stops, battery, rejected senders), plus a status line every 2 s:

```
STATUS role=E1/primary driver=E1 peer=standby,gamepad control=gamepad motors=L+80/R+45 gamepad=G1 link=400b/100f battery=7.42V(ok) takeovers=0 safetyStops=0 rejected=0 uptime=6s
```

| Field | Meaning |
|---|---|
| `role` | `E1/primary` or `E2/standby` |
| `driver` | Which driver is enabled, as far as this controller knows: `E1` or `E2` |
| `peer` | The other controller: `lost`, or `active`/`standby` plus `gamepad` if it hears a gamepad |
| `control` | `standby` (this controller isn't driving), `web`, `gamepad` or `none` |
| `motors` | What this controller's motor pins do: `stop`, or the wheel speeds, e.g. `L+80/R+45` (−100…100) |
| `gamepad` | The gamepad in control: `G1`, `G2` or `none` (see "Which gamepad drives") |
| `link` | Link bytes / valid frames received from the other controller since boot. `0b` = nothing arrives (wire or pin); bytes without frames = garbled |
| `battery` | Voltage and state: `none`, `ok`, `low` or `empty` |
| `takeovers` | (E2) how often E2 has taken over |
| `safetyStops` | How often the motors were stopped because commands stopped arriving |
| `rejected` | ESP-NOW packets dropped because they weren't from G1 or G2 |

#### Battery monitoring (E1)

A voltage divider feeds the 2S pack's voltage to GPIO0 (10 kΩ from battery + to GPIO0, 3.3 kΩ from GPIO0 to GND, so 8.4 V becomes 2.08 V). Sampled every 100 ms and smoothed.

| State | Condition | Effect |
|---|---|---|
| `none` | Below 3.0 V, or never seen above 6.6 V | No battery, for example on USB only. **No cutoff**, so a floating pin can't disable the motors. |
| `ok` | Seen at ≥ 6.6 V for 2 s | Battery present, cutoff armed |
| `low` | Below 6.8 V (3.4 V per cell); clears above 6.9 V | Warning: LED flickers off once a second; amber on the web page |
| `empty` | Below 6.4 V (3.2 V per cell) **for 3 s straight** | **Motors disabled until restart**, on both controllers. LED blinks red. |

**Testing the cutoff without draining the battery:** build with `--build-property "compiler.cpp.extra_flags=-DBATTERY_TEST_EMPTY_V=8.6f"` (e.g. `tools/upload.sh E1 RobotMain --build-property "compiler.cpp.extra_flags=-DBATTERY_TEST_EMPTY_V=8.6f"`). That moves `empty` to 8.6 V, above any 2S voltage. The serial output starts with `TEST BUILD: battery cutoff at 8.60 V`. **Upload the normal build afterwards.**

Charge the cells and restart the car to clear `empty`. If the shown voltage differs from a multimeter, set `BATTERY_CALIBRATION` to *multimeter ÷ shown*.

#### Safety stops

| Condition | Timeout |
|---|---|
| No message from the gamepad in control (and the other gamepad isn't heard either) | 450 ms |
| No command from the web page (resent every 150 ms while you hold a button) | 500 ms |
| The command being followed is too old (backstop) | 500 ms |

The web page also sends a stop when you release a button or key, or switch away from the browser tab.

#### Web addresses (E1)

| Address | Action |
|---|---|
| `/` | Control page |
| `/forward`, `/backward`, `/left`, `/right` | Drive (must be resent within 500 ms or the car stops) |
| `/stop` | Stop and hand control back to the gamepad |
| `/status` | JSON: `role`, `driver`, `peer`, `control`, `motors`, `gamepad`, `battery`, `batteryState`, `takeovers`, `safetyStops`, `rejected`, `uptime` |

The page polls `/status` every 500 ms. It shows **Disconnected** (controls greyed out) after 1.5 s without an answer, and **Driver: E2 (web control off)** when E2 drives. Every request carries `?sid=<page id>&seq=<counter>`, and the car ignores drive requests older than the newest one it has handled, because requests can arrive out of order. Requests without `sid` (e.g. `curl`) are always accepted.

### Status LEDs

| Car (E1 and E2) | Meaning |
|---|---|
| ⚪ Dim white | **Standing by:** the other controller drives |
| 🟢 Green | Driving, gamepad connected |
| 🔵 Blue | Driving, web page in control (E1) |
| 🟡 Yellow | Active but no gamepad and no web control |
| 🟣 Magenta, 1 s | Safety stop: drive commands stopped arriving |
| 🔴 Red | Error: radio or control task failed to start |
| 🔴 Blinking red | Battery empty: motors disabled until restart |
| Any color, flickering off once a second | Battery low |

| Gamepad (G1, G2) | Meaning |
|---|---|
| 🟢 Green | At least one controller receiving, stick centered |
| 🩵 Cyan | At least one controller receiving, stick pushed |
| 🟡 Blinking yellow | **No link:** no controller has acknowledged a packet for 300 ms |
| 🟡 Steady yellow | At power-on: waiting for the stick to be released |
| 🔴 Red | Radio failed to start after 3 attempts; restarts itself after 5 s |

### Message formats

**Gamepad → controllers** (8 bytes, `ControlPacket` in `libraries/RobotProtocol/RobotProtocol.h`, which also holds the channel and all MAC addresses). A `static_assert` stops the build if the size changes; when you change the layout, increase `PACKET_VERSION` and upload **all** boards.

| Byte(s) | Field | Value |
|---|---|---|
| 0 | `magic` | `0xA5` |
| 1 | `version` | `3` |
| 2 | `throttle` | −100…100 (signed), + = forward |
| 3 | `steering` | −100…100 (signed), + = right |
| 4–7 | `senderSession` | Random, new at every gamepad boot |

**E1 ↔ E2 link** (4 bytes every 20 ms, 115200 baud): `0xC3`, flags (`1` = hears the gamepad, `2` = active, `4` = battery empty), sequence number, check byte (`0xC3 ^ flags ^ seq ^ 0x5A`). Bad frames (for example noise while a board boots) are skipped.

---

## Pinout

### Car controllers: E1 and E2 (same pins)

| ESP32-C6 pin | E1 connects to | E2 connects to | Notes |
|---|---|---|---|
| GPIO18 | Driver 1 **AIN1** | Driver 2 **AIN1** | Right motor |
| GPIO19 | Driver 1 **AIN2** | Driver 2 **AIN2** | Right motor |
| GPIO20 | Driver 1 **BIN2** | Driver 2 **BIN2** | Left motor. Swapped compared with AIN; that's how E1 is wired, and E2 copies it |
| GPIO21 | Driver 1 **BIN1** | Driver 2 **BIN1** | Left motor |
| GPIO22 | – (leave unconnected) | **Relay module S** (IN) | On level: `SELECT_RELAY_ON_LEVEL` = HIGH (Keyes_SR1y, verified on the car) |
| GPIO10 (link TX) | → resistor → E2 **GPIO11** | → resistor → E1 **GPIO11** | UART link, crossed. 1–3.3 kΩ in series in each line |
| GPIO11 (link RX) | ← E2 **GPIO10** | ← E1 **GPIO10** | |
| GPIO16/17 (label TX/RX) | – (leave unconnected) | – (leave unconnected) | Driven by the on-board CH343; unusable for the link |
| GPIO0 | Battery divider | – | Battery voltage ÷ 4.03 |
| GPIO8 | Built-in RGB LED | Built-in RGB LED | Status LED |
| 3V3 | Driver 1 **VCC**, **PWMA**, **PWMB** | Driver 2 **VCC**, **PWMA**, **PWMB** | Each driver from its own controller. Speed is PWMed on GPIO18–21 |
| 5V / GND | Buck 5 V / GND | Buck 5 V / GND | **All grounds common** |

**Both controllers must be wired identically** (GPIO18–21 to the same driver inputs). Otherwise a wheel turns the other way after a takeover.

**Why not the TX/RX pins:** GPIO16/17 are UART0 and connected to the board's CH343 USB-UART chip (the second USB-C port). The CH343 holds GPIO17 high, so the other board's signal never gets through (verified with a loopback test). The series resistors stay: they stop two outputs from fighting if a line is miswired or one board is unpowered; at 115200 baud they don't affect the link.

### Motor drivers and relay

| Connection | Notes |
|---|---|
| Driver 1 and driver 2 **VM** → battery + (buck **IN+**, 6.0–8.4 V) | TB6612 VM takes 2.5–13.5 V. Motor current stays off the 5 V rail |
| **AO1/AO2 → right motor, BO1/BO2 → left motor**, on *both* drivers, in parallel | Same polarity on both: driver 1 AO1 and driver 2 AO1 go to the same motor wire |
| Relay module **+ → 5 V**, **− → GND**, **S → E2 GPIO22** | Keyes_SR1y module with on-board transistor and diode (SRD-05VDC-SL-C relay). **Never pull S up to 5 V**: it's connected to an ESP pin (3.3 V max). |
| Relay **COM ← 5 V through 6.6 kΩ** (2 × 3.3 kΩ in series) | Supplies STBY independently of both ESPs: with the 10 kΩ pull-down, the selected STBY sees 5 V × 10 / 16.6 ≈ **3.0 V** (TB6612 needs ≥ 2 V, max its 3.3 V supply) |
| Relay **NC → driver 1 STBY**, relay **NO → driver 2 STBY** | Relay off = driver 1, relay on = driver 2. Verified on the car (the first wiring had them swapped) |
| **Driver 1 STBY → 10 kΩ → GND**, **driver 2 STBY → 10 kΩ → GND** | Keeps the unselected driver off |

### Power (car)

| Part | Details |
|---|---|
| Battery | 2 × 18650 Li-ion **in series (2S)**: 6.0–8.4 V, 7.4 V nominal |
| DC-DC converter | Adjustable step-down (buck) module, pins **IN+, GND, VO+, EN**, set to **5 V** output. Replaced on 2026-12-03 after a short; a new one must be set to 5.0 V before connecting anything |
| Motor drivers | 2 × TB6612FNG module (board marked TB408A2) |
| Boards | E1 base MAC `20:6e:f1:0a:73:9c` (radio `…:9d`; replaced 2026-12-04, the first E1 stopped showing up on USB), E2 `20:6e:f1:09:69:3c` (radio = base; replaced 2026-12-04, the first E2 died), G1 `20:6e:f1:09:b1:b4`, G2 `20:6e:f1:08:66:b4` |

```
2S 18650 (6.0–8.4 V) ──► Buck IN+ … VO+ (5 V out) ─┬──► E1 5V, E2 5V
        ├──► driver 1 VM, driver 2 VM (battery V)   ├──► relay module VCC
        │                                           └──► 3.3 kΩ ── 3.3 kΩ ──► relay COM
        └── 10 kΩ ──┬── E1 GPIO0 (battery voltage)
                    └── 3.3 kΩ ── GND
Battery − ─── Buck GND ─── E1/E2 GND ─── driver GNDs ─── relay GND
```

- **Tune the buck converter to 5.0 V with a multimeter before connecting anything.**
- **Never power a board from USB-C and the 5 V pin at the same time.** While a car board is on USB, **take its 5V wire off the rail**: otherwise the laptop powers the whole rail (the other ESP, the relay) through that board, and it browns out and drops off USB. Put the wire back before running on battery.
- **The cells have no protection.** Use protected cells or a 2S BMS, and charge externally. Don't let a cell drop below about 3.0 V.
- **Add a capacitor across the drivers' VM and GND** (≥ 470 µF, rated ≥ 16 V). Motor start-up spikes pull the battery down and can reset the ESPs through the buck.
- The battery divider draws about 0.6 mA all the time; a power switch on the battery stops that.
- **The divider takes the battery voltage**: its top end goes to the buck's **IN+** (battery +), not to VO+. On VO+ it would always read about 5 V.

#### Power wiring (5 V and GND)

Use the breadboard's long red (+) and blue (−) rails as the 5 V and GND bus. If you use rails on several breadboards, or a rail is split in the middle, bridge them (red to red, blue to blue). **Nothing from the battery goes on the 5 V rail** (the drivers' VM is wired to battery + directly, not via a rail), and **3V3 never goes on a rail**: each ESP's 3V3 feeds only its own driver.

| 5 V wire | From | To |
|---|---|---|
| 1 | Buck **VO+** | 5 V rail |
| 2 | 5 V rail | E1 **5V** |
| 3 | 5 V rail | E2 **5V** |
| 4 | 5 V rail | Relay **+** |
| 5 | 5 V rail | First 3.3 kΩ of the relay COM chain |
| – | Battery + (buck **IN+**) | Driver 1 **VM** and driver 2 **VM** (not the 5 V rail) |

| GND wire | From | To |
|---|---|---|
| 1 | Buck **GND** | GND rail |
| 2 | Battery **−** | GND rail |
| 3 | GND rail | E1 **GND** |
| 4 | GND rail | E2 **GND** |
| 5 | GND rail | Driver 1 **GND** |
| 6 | GND rail | Driver 2 **GND** |
| 7 | GND rail | Relay **−** |
| 8 | GND rail | Battery divider 3.3 kΩ |
| 9, 10 | GND rail | The 10 kΩ pull-downs of driver 1 and driver 2 STBY |

**Before the first power-up**, unpowered, on the 200 Ω range: 5V ↔ GND, E1 3V3 ↔ GND and E2 3V3 ↔ GND must **not** read about 0 Ω. A GND wire landing on a 5V pin (this happened once) shorts the buck converter.

### Handheld gamepads (G1, G2)

Both are wired the same.

| ESP32-C6 pin | Connects to | Notes |
|---|---|---|
| GPIO0 | Joystick **VRX** | Analog input |
| GPIO1 | Joystick **VRY** | Analog input |
| GPIO10 | Joystick **SW** | Wired, but not used by the firmware. Don't use GPIO8 (LED, boot strapping) or GPIO12/13 (USB). |
| 3V3 / GND | Joystick **+5V/VCC** and **GND** | **Must be 3V3, not 5V.** |
| GPIO8 | Built-in RGB LED | Status LED |
| GPIO9 | Board's **BOOT** button | Only used by `JoystickCalibration` |
| USB-C | USB power | No battery yet |

---

## Checking the relay

Do this after E2 is flashed and **before** connecting driver 2's outputs to the motors. Battery in, gamepad on, E1 driving normally (E1 green, E2 dim white). **Check E2's serial output first** (`driver=E1`, `peer=active,gamepad`): if the UART link isn't working, E2 has taken over and the readings below mean something else. Measure STBY of each driver against GND (20 V range).

| Result | Meaning | Fix |
|---|---|---|
| Driver 1 STBY ≈ 3 V, driver 2 STBY 0 V, relay off (no LED on the module) | Correct | – |
| Relay **on** (LED lit) while E1 drives | Wrong on level | Flip `SELECT_RELAY_ON_LEVEL` in `RobotMain.ino` (now HIGH), upload E2 again |
| Relay off, but driver 2 STBY ≈ 3 V | NC and NO swapped | Swap the two outer relay terminals |
| Both 0 V | No 5 V on COM, or a STBY is shorted to GND | Check the 2 × 3.3 kΩ chain and the wiring |

Then **unplug E2's 5V**: the relay must stay off and driver 1 STBY must stay at ≈ 3 V. Only then connect driver 2's outputs to the motors (AO1 to AO1, AO2 to AO2, BO1 to BO1, BO2 to BO2).

## Testing the failover

Lift the wheels off the table. Watch E2 with `tools/monitor.sh E2` (look for `TAKEOVER` / `HANDBACK`), and keep the web page open on E1 if it's alive.

| # | Test | Expected |
|---|---|---|
| 1 | Power everything, gamepad on | E1 green, E2 dim white. Status: `driver=E1`, `peer=standby,gamepad` |
| 2 | Hold forward, **press RST on E1** | The wheels pause briefly (< 0.5 s), then keep turning: E2 has taken over (E2 green, `TAKEOVER: E2 drives (E1 not responding)`). E1 comes back as dim white. |
| 3 | Hold forward, **press RST on E2** | Relay drops out, E1 drives (E1 green), wheels keep turning after a short pause |
| 4 | **Unplug E1's 5 V** while driving | E2 takes over |
| 5 | **E1 loses the gamepad:** upload a test build to E1 that ignores the gamepad after 60 s: `tools/upload.sh E1 RobotMain --build-property "compiler.cpp.extra_flags=-DIGNORE_GAMEPAD_AFTER_MS=60000"`. Flashing silences E1, so E2 takes over: **press RST on E2** so E1 drives again, then hold forward. | At E1 uptime 60 s: `TAKEOVER: E2 drives (E1 lost the gamepad)`, wheels keep turning. **Upload the normal build to E1 afterwards.** |
| 6 | **Pull one UART wire** | E2 takes over; E1 can't move the car (its driver is disabled) |
| 7 | **Both drivers never enabled:** measure STBY of driver 1 and 2 with a multimeter in every state above | Exactly one is high (≈ 3 V), the other 0 V |
| 8 | **G1 fails:** both gamepads on, drive with G1, then switch G1 off | Within 0.5 s the car follows G2 (`Gamepad G2 in control`). Switch G1 on again: G2 keeps control |
| 9 | **G2 fails while in control** (G1 on) | G1 takes over |

---

## Building & flashing

Uses **Arduino-ESP32 core 4.0.0** (pinned below and in the CI build; 3.3 or newer should work). PlatformIO's official `espressif32` platform can't build this code; use `arduino-cli` or the *pioarduino* fork.

```sh
arduino-cli config add board_manager.additional_urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
arduino-cli core update-index
arduino-cli core install esp32:esp32@4.0.0
```

**Upload by board name** (finds the port by MAC, so the wrong board can't be flashed when several are plugged in):

```sh
tools/upload.sh E1 RobotMain
tools/upload.sh E2 RobotMain
tools/upload.sh G1 HandheldGamepad
tools/upload.sh G2 HandheldGamepad
tools/monitor.sh E2          # serial output, follows resets; Ctrl+C to stop
```

The board MACs are in `tools/boards.sh`. Manually:

```sh
FQBN=esp32:esp32:esp32c6:CDCOnBoot=cdc   # CDCOnBoot=cdc is needed for Serial over the board's USB
arduino-cli compile --fqbn $FQBN --libraries libraries --upload -p /dev/ttyACM0 RobotMain
arduino-cli monitor -p /dev/ttyACM0 -c baudrate=115200
```

All boards show up as "ESP32 Family Device". To see which is which without resetting it: `udevadm info -q property -n /dev/ttyACM0 | grep ID_SERIAL_SHORT` (the serial number is the MAC). Avoid `esptool read-mac`: it can leave the board halted. On Arch-based Linux, add your user to the `uucp` group for serial port access.

### In VSCodium

**Terminal → Run Task…**: **Compile** (Ctrl+Shift+B), **Upload**, **Serial monitor**, **List boards**, **clangd setup**. Close the serial monitor before uploading.

**Code completion:** install the **clangd** extension (and the `clangd` program), then run the task **clangd setup** (`tools/clangd-setup.sh`) once. It writes `compile_commands.json` (not committed) with the real compiler flags for each sketch; `.vscode/settings.json` treats `.ino` as C++ and lets clangd ask the ESP32 compiler for its system headers. Rerun it after a core update.

---

## Joystick calibration

`JoystickCalibration` is a separate sketch for a gamepad. It measures the stick and prints suggested settings for `HandheldGamepad`.

1. `tools/upload.sh G1 JoystickCalibration` (or `G2`), then open the serial monitor.
2. Confirm each step with the board's **BOOT** button (not the stick's button, which moves the stick): **center** (let go), **range** (circle the stick, then BOOT), **forward** (hold), **right** (hold). Don't hold BOOT during a reset.
3. Copy the suggested `JOYSTICK_X/Y_MIN/MAX` into **that gamepad's row of `STICK_RANGES`** in `HandheldGamepad.ino` (row order = `GAMEPAD_MACS`) and upload it again. Each gamepad picks its row by MAC at boot and prints `Gamepad G1`/`G2`. The tool prints the row ready to paste, and checks the noise against `DEADZONE_PERCENT`.

Last calibrations (sticks on 3V3):

| Gamepad | Center | Noise | Range | Orientation |
|---|---|---|---|---|
| G1 | X=1619 Y=1598 | 20/44 | X 0..3303, Y 0..3307 | OK |
| G2 (2026-12-04) | X=1572 Y=1664 | 12/21 | X 0..3254, Y 0..3256 | OK |

---

## Caveats

1. **The right motor is wired reversed.** `RIGHT_MOTOR_DIRECTION = -1` makes up for it, on both controllers. Both drivers must be wired with the same polarity.
2. **Weak authentication.** Only G1's and G2's MACs are accepted, but a MAC can be faked. Anyone with the Wi-Fi password can use the web page.
3. **PWM on the direction inputs.** PWMA/PWMB are tied to 3V3, so speed is set on AIN/BIN instead. It works, but wiring PWMA/PWMB to GPIOs would allow the usual TB6612 PWM.
4. **Shared settings need all boards uploaded.** After changing `RobotProtocol.h` (channel, MACs, packet format), upload E1, E2, G1 and G2.
5. **Builds need `--libraries libraries`** (the tasks and `tools/upload.sh` pass it).
6. **Let go of the stick at power-on.** Otherwise the gamepad waits (yellow) until it's released.
7. **To replace a board**, put its MAC into `RobotProtocol.h` (`GAMEPAD_MACS`, `PRIMARY_BASE_MAC` / `PRIMARY_RADIO_MAC`, `STANDBY_RADIO_MAC`) and `tools/boards.sh`. Each controller prints its radio MAC at boot. A new gamepad also needs its stick calibrated (`STICK_RANGES`).

### Fixed

- Safety stops ran in `loop()`, which the web server can block for up to 5 s. Everything motor-related now runs in a watched control task.
- A late "forward" could restart the car after "stop". Web requests carry a page id and counter; older ones are ignored.
- The web page could reverse the motors instantly. A wheel now coasts 100 ms before it changes direction.
- The web page was copied onto the stack on every load. It's `static` now.
- The gamepad stopped transmitting for good after a lost send confirmation. It retries now.
