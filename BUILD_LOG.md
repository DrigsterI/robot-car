# Build log

What was done on the hardware, what was measured, and what is still open.
The design itself is in the README; this file records the state of the real car.

---

## 2026-12-03: second controller (E2) wired

### Done

**E2 and driver 2**
- E2 5V → 5 V rail, E2 GND → GND rail.
- E2 GPIO18 / 19 → driver 2 AIN1 / AIN2.
- E2 GPIO20 → driver 2 **BIN2**, GPIO21 → driver 2 **BIN1**. This copies E1, which is wired the same way (20 → BIN2, 21 → BIN1). Both controllers must be wired identically, otherwise a wheel turns the other way after a takeover.
- E2 3V3 → driver 2 VCC, PWMA, PWMB.
- Driver 2 VM → 5 V rail, driver 2 GND → GND rail.
- **Driver 2 outputs (AO1/AO2/BO1/BO2) are not connected to the motors yet**, on purpose: first check that only one driver is ever enabled.

**Driver-select relay** (Keyes_SR1y module, SRD-05VDC-SL-C relay; control pins labelled `S`, `+`, `−`)
- `S` → E2 GPIO22 (it had been moved to GND for a manual test and was put back).
- `+` → 5 V, `−` → GND.
- COM ← 5 V through 2 × 3.3 kΩ in series (breadboard rows 5 → 10 → 15, row 15 → COM).
- The two outer terminals go to STBY of driver 1 and driver 2. **Which one is NC and which is NO is not verified yet.**
- Each STBY has its own 10 kΩ to GND.

**E1 ↔ E2 link**
- E1 TX (GPIO16) → resistor → E2 RX (GPIO17); E2 TX (GPIO16) → resistor → E1 RX (GPIO17).
- One resistor (1–3.3 kΩ) in series in each line. On these boards GPIO16/17 are labelled TX/RX and may also be connected to the on-board USB-UART chip (CH343, not verified). The resistor keeps two outputs from fighting if that is the case; at 115200 baud it doesn't affect the link.

**Battery divider (E1)**
- Breadboard rows: 10 kΩ between rows 40 and 45, 3.3 kΩ between rows 42 and 45.
- Purple wire: row 40 → buck converter **IN+** (battery +, before the converter).
- Orange wire: row 45 → E1 GPIO0. Brown wire: row 42 → GND.
- Measured earlier: battery 8.03 V, divider output 1.96 V (calculated 1.99 V).

**Power**
- One battery pack: 2 × 18650 in series (2S). One buck converter for everything.
- 5 V and GND distribution as in the README section "Power wiring".

### Problems found and fixed

- **Short circuit:** a battery wire touched the metal of the buck converter (small spark, some heat, no smoke). The buck converter was **replaced**. The new one is adjustable: its output must be set to 5.0 V before it is connected to anything.
- **Wrong wire:** E1 GND was connected to E2 **5V**, which shorts 5 V to GND. Most likely this is why 0.5–12 Ω was measured between 5V and GND earlier. The wire was removed.

### Open

- [x] Measure 5V ↔ GND on E1 again (unpowered, 200 Ω range) now that the wrong wire is gone. Expected: no short.
- [x] Check that the new buck converter outputs 5.0 V.
- [x] Read E2's MAC; put it in `RobotProtocol.h` (`STANDBY_RADIO_MAC`) and `tools/boards.sh`; upload E1, E2 and G1.
- [x] Relay on level: Keyes_SR1y documentation describes a module switched by a **HIGH** level; the firmware assumes LOW (`SELECT_RELAY_ON_LEVEL`). Check on the car (see README, "Checking the relay") and change the constant if needed. With the wrong level the logic is inverted: driver 2 is enabled while E1 drives.
- [x] Check which relay terminal is NC (driver 1) and which is NO (driver 2).
- [x] With power: exactly one STBY at about 3 V, the other at 0 V; they swap on takeover.
- [x] Check the UART link: `Link to E2 OK` / `Link to E1 OK` in the serial output.
- [x] Connect driver 2's outputs to the motors (AO1 to AO1, AO2 to AO2, BO1 to BO1, BO2 to BO2).
- [x] Failover tests (README, "Testing the failover").
- [ ] Battery reading (still open, see TODO 0): the web page showed about 6.6 V under load and about 7.8 V without load; the conditions weren't recorded. Compare with a multimeter at the same moment before changing `BATTERY_CALIBRATION`.

---

## 2026-12-04: E1 replaced, all boards flashed

- E2's MAC is `20:6e:f1:08:64:7c`; put in `RobotProtocol.h` and `tools/boards.sh`.
- **USB brownouts on E2:** with E2 on USB, its 5V pin fed the 5 V rail and through it E1, both drivers and the relay. The serial output showed `Brownout detector was triggered`, then the board dropped off USB. Removing the buck converter and the 5V link between the ESPs fixed it. **Rule:** while a board is on USB, take its 5V wire off the rail. On battery, both E1 and E2 5V must be back on the rail.
- **The old E1 (`20:6e:f1:08:a2:a8`) no longer shows up on USB** (not even a brief connect), probably dead. Replaced by `20:6e:f1:0a:73:9c` (radio `…:9d`); `PRIMARY_BASE_MAC`, `PRIMARY_RADIO_MAC` and `tools/boards.sh` updated.
- E1, E2 and G1 flashed. Over USB (no UART wires between them): E1 `role=E1/primary`, E2 `role=E2/standby`, both `gamepad=connected`; G1 `link=E1+E2`. E2 took over (`peer=lost`), as expected without the UART link.

### Relay check

- 5V ↔ GND unpowered: open (`1` on the 200 Ω range). No short.
- **NC and NO were swapped:** relay off (LED dark), yet driver 2 STBY read 2.77 V. Swapped the two outer terminals.
- **On level was wrong:** E2's serial output showed `TAKEOVER: E2 drives (E1 not responding)` while the relay stayed off. The Keyes_SR1y switches on **HIGH**; `SELECT_RELAY_ON_LEVEL` changed to HIGH. After that, with E2 driving: relay on, driver 1 STBY 0 V, driver 2 STBY ≈ 2.8 V.
- Lesson: the first relay reading looked right only because E2 had taken over *and* the on level was inverted. Check E2's serial output (who drives) before trusting STBY readings.
- **UART link not working:** E1 runs (Wi-Fi up) but E2 shows `peer=lost`, so E2 takes over 2 s after boot.

### UART link: GPIO16/17 unusable

- With the new `link=` counter E2 showed `link=0b/0f`: not a single byte arrived.
- Loopback on E2 (jumper GPIO16 → GPIO17, test sketch): GPIO17 read HIGH even with GPIO16 LOW and the internal pull-down on. The board has a second USB-C port with a **CH343** USB-UART chip, which drives GPIO17 (UART0 RX).
- Loopback GPIO10 → GPIO11: `HELLO` received, GPIO levels correct. Link moved to **GPIO10 (TX) / GPIO11 (RX)** in the firmware. With the jumper, E2 receives its own frames (`link=1277b/319f`).

### Open
- [x] Wire the new E1 onto the car exactly like the old one.
- [x] Rewire the link to GPIO10/11 on both boards (crossed, resistors kept), flash E1, check `Link to E1 OK`.

### Link and first takeover

- Link rewired to GPIO10/11 and E1 flashed. Frames arrive in both directions (`link=…b/…f` rising on both boards).
- E2 had taken over while E1 was being flashed and kept driving (by design: it hands back only if it loses the gamepad). After a reset of E2: E1 `driver=E1 control=gamepad`, E2 `control=standby takeovers=0`.
- **E1 unplugged** (it ran on USB only): E2 `driver=E2 peer=lost control=gamepad takeovers=1`, relay on, driver 1 STBY 0 V, driver 2 STBY ≈ 2.8 V.

### Unpowered E2

- E2 unplugged: E1 took over (green), relay off, but **the car didn't drive** and both STBY read 0 V. With E2 back on USB, the car drove with E1.
- Cause: the buck's VO+ (5.0 V measured at the module) **wasn't connected to the 5 V rail**. The rail, and with it the relay COM chain and coil, was powered only through E2's 5V pin from USB. Fixed by wiring VO+ to the rail.
- After the fix: E2 unplugged → relay off, E1 drives on driver 1.
- Found on the car: **driver VM is on the battery (7.8 V)**, not on the 5 V buck as the README says. Fine for the TB6612 (2.5–13.5 V); the motors get more voltage than with 5 V. Decide which to keep, then update the README.

### Open
- [x] Check that unpowered E2 = relay off.
- [x] Connect driver 2's outputs to the motors (AO1 to AO1, AO2 to AO2, BO1 to BO1, BO2 to BO2).
- [x] VM stays on the battery; README updated.
- [x] Full failover tests on battery (README, "Testing the failover"), incl. simulated radio loss.

### On battery

- Driver 2's outputs connected to the motors, in parallel with driver 1.
- Tested on battery (no USB, both 5V on the rail): normal driving with the gamepad; E1 fails while driving → E2 takes over and the car keeps responding, wheels turn the same way; multimeter: exactly one STBY high in each state.
- **E1 loses the gamepad while driving** (test build `-DIGNORE_GAMEPAD_AFTER_MS=60000`, then RST on E2 so E1 drives): at uptime 60 s E1 printed `Gamepad signal lost`, stopped, and E2 took over (`driver=E2 peer=active,gamepad`). Normal build back on E1. The first try with 10 s didn't count: E2 had already taken over while E1 was being flashed.
- **Battery reading under load:** 7.6 V standing, **6.3–6.8 V while the motors run**, flapping between `low` and `ok`. The cutoff (6.4 V for 3 s, latched, also stops E2 via the link) could trigger on a long drive. Not yet checked with a multimeter under load.

---

## 2026-12-04: proportional driving, backup gamepad G2

- **Proportional driving:** the gamepad sends throttle + steering; the car PWMs the TB6612 direction inputs (no rewiring) and mixes them, so it can turn while driving. Tested on the car with the wheels lifted.
- **G2** (`20:6e:f1:08:66:b4`, the unknown board seen on 2026-12-03) flashed with `HandheldGamepad`. Calibrated: center X=1572 Y=1664, range X 0..3254, Y 0..3256, orientation OK.
- **Gamepad failover:** G1 unplugged → `Gamepad G2 in control`, the car follows G2. G1 back → G2 keeps control (sticky; at first G1 got control back after 1 s, changed on request).
- **E2 died** (no longer usable) and was replaced by `20:6e:f1:09:69:3c`; `STANDBY_RADIO_MAC` and `tools/boards.sh` updated, the gamepads reflashed. New E2: role E2, radio MAC matches, `Link to E1 OK`, G1 shows `link=E1+E2`.
- **E1 once booted with its radio deaf:** the gamepads got `Radio send error: 12394` (`ESP_ERR_ESPNOW_INTERNAL`) and `link=E2` only; E1 showed `gamepad=none` and E2 took over (as designed). A reset fixed it. The firmware now checks the Wi-Fi start and the radio MAC at boot (see next commit).
