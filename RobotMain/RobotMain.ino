// RobotMain: firmware for BOTH car controllers.
//
// E1 (primary, PRIMARY_BASE_MAC) drives by default and hosts the web page.
// E2 (standby, any other board) watches E1 over a UART link and takes over
// when E1 fails or loses the gamepad, by switching the driver-select relay.
//
// Only one motor driver can ever be enabled: the relay routes the STBY
// (enable) signal to driver 1 (relay off) OR driver 2 (relay on), never both.
// E2 drives the relay; if E2 is unpowered, resetting or crashed, the relay is
// off and driver 1 / E1 is in charge.
//
// Everything safety-related runs in controlTask(), which a hardware watchdog
// monitors. loop() only serves the web page and prints status, so a slow web
// client can never delay a takeover or a stop.

#include <WiFi.h>
#include <WebServer.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <RobotProtocol.h>  // Shared with HandheldGamepad: channel, MACs, packet.
#include "web_page.h"       // WEB_PAGE: the control page served at "/" (E1 only).
// Wi-Fi name and password: config.h (local, not committed), else the template.
#if __has_include("config.h")
#include "config.h"
#else
#warning "RobotMain/config.h missing: using config.example.h (copy it to config.h)"
#include "config.example.h"
#endif

const char *WIFI_NAME = WIFI_NAME_VALUE;
const char *WIFI_PASSWORD = WIFI_PASSWORD_VALUE;

// ---- Pins -------------------------------------------------------------------
// TB6612FNG (one per controller): PWMA/PWMB and VCC to that ESP's 3V3, VM to
// the battery, STBY from the driver-select relay (see README).
// AO1/AO2 = right motor, BO1/BO2 = left motor; both drivers' outputs are wired
// in parallel to the same two motors.
// Speed: PWMA/PWMB are tied high, so the speed is set by PWM on the direction
// inputs instead (see Wheel::write()).
const uint8_t RIGHT_AIN1 = 18;
const uint8_t RIGHT_AIN2 = 19;
const uint8_t LEFT_BIN1 = 20;
const uint8_t LEFT_BIN2 = 21;
// 1 = normal, -1 = motor wired the other way round. Set so that "forward"
// spins both wheels forward instead of swapping the motor wires.
const int8_t RIGHT_MOTOR_DIRECTION = -1;
const int8_t LEFT_MOTOR_DIRECTION = 1;
const uint32_t MOTOR_PWM_HZ = 20000;  // Above hearing range.
const uint8_t MOTOR_PWM_BITS = 10;
// The motors don't turn below about this duty; any non-zero speed starts here
// so the whole stick travel does something. Tune on the car.
const int MOTOR_MIN_DUTY_PERCENT = 25;

// E2 only: driver-select relay module input. Relay off = driver 1 (E1),
// relay on = driver 2 (E2).
const uint8_t SELECT_RELAY_PIN = 22;
const uint8_t SELECT_RELAY_ON_LEVEL = HIGH;  // Level on S that switches the relay on (Keyes_SR1y: HIGH, measured).

// UART link between E1 and E2: each board's GPIO10 (TX) to the other's GPIO11 (RX).
// Not GPIO16/17 (labelled TX/RX): the on-board CH343 USB-UART chip drives
// GPIO17 and the other board's signal never gets through.
const uint8_t LINK_TX_PIN = 10;
const uint8_t LINK_RX_PIN = 11;
const uint32_t LINK_BAUD = 115200;

// ---- Timing -----------------------------------------------------------------
// Battery timings are with the battery code below.
const unsigned long CONTROL_PERIOD_MS = 10;
const unsigned long REMOTE_TIMEOUT_MS = 450;  // No gamepad packet for this long: gamepad lost.
const unsigned long WEB_TIMEOUT_MS = 500;     // No web command for this long: web stops.
// Backstop: the motors stop if the command they follow is older than this.
const unsigned long MOTOR_TIMEOUT_MS = 500;
// A wheel that changes direction coasts this long first, to avoid the current
// spike of an instant reversal, which can pull the supply down and reset the ESP.
const unsigned long DIRECTION_CHANGE_PAUSE_MS = 100;
// A wheel speeds up from 0 to full in this time (same reason); it slows down
// immediately.
const unsigned long WHEEL_ACCEL_MS = 250;
const unsigned long LINK_SEND_INTERVAL_MS = 20;
const unsigned long PEER_TIMEOUT_MS = 200;      // No frame for this long: peer has failed.
const unsigned long TAKEOVER_CONFIRM_MS = 100;  // A switch condition must hold this long.
const unsigned long SWITCH_HOLD_MS = 1000;      // Minimum time between relay switches.
// Restart the board if controlTask stops running for this long.
const uint32_t WATCHDOG_TIMEOUT_MS = 1000;
const unsigned long STATUS_INTERVAL_MS = 2000;
const unsigned long STARTUP_SERIAL_WAIT_MS = 1500;
// Only packets from GAMEPAD_MACS (RobotProtocol.h) are accepted. The car logs
// the MAC of every rejected sender (at most this often), to make a replacement
// gamepad easy to add.
const unsigned long REJECTED_LOG_INTERVAL_MS = 5000;
// Status LED patterns.
const unsigned long SAFETY_STOP_LED_MS = 1000;   // Magenta this long after a safety stop.
const unsigned long BATTERY_EMPTY_BLINK_MS = 250;
const unsigned long BATTERY_LOW_FLICKER_PERIOD_MS = 1000;  // Off for ..._OFF_MS of each period.
const unsigned long BATTERY_LOW_FLICKER_OFF_MS = 200;

// Declared before the first function: the Arduino build adds function
// prototypes there, and setBatteryState() needs this type.
enum BatteryState : uint8_t { BATTERY_NONE, BATTERY_OK, BATTERY_LOW, BATTERY_EMPTY };

// ---- Role -------------------------------------------------------------------
bool isPrimary = false;  // Set in setup() from the base MAC.

const char *roleName() {
  return isPrimary ? "E1/primary" : "E2/standby";
}

// ---- Shared state -------------------------------------------------------------
// Written by controlTask, read by loop() for the LED, status line and web page.
volatile bool remoteActive = false;   // A gamepad is in control (packets arriving).
volatile int8_t controllingGamepad = -1;  // 0 = G1, 1 = G2, -1 = none.
volatile bool webInControl = false;   // Web page is driving (E1 only).
volatile bool isActive = false;       // This controller's commands reach the motors.
volatile bool relayEngaged = false;   // E2: relay on, driver 2 enabled.
volatile bool peerAlive = false;      // Link frames arriving from the other controller.
volatile uint8_t peerFlags = 0;
volatile uint32_t safetyStopCount = 0;
volatile uint32_t takeoverCount = 0;
bool radioFailed = false;
bool controlTaskFailed = false;
unsigned long lastSafetyStopMs = 0;

// ---- Battery ----------------------------------------------------------------
// 2S pack through a divider: battery + -> 10 k -> GPIO0 -> 3.3 k -> GND.
// Only E1 has the divider; on E2 the pin reads as "none" and it relies on
// E1's battery flag over the link instead.
const uint8_t BATTERY_PIN = 0;
const float BATTERY_DIVIDER = (10000.0f + 3300.0f) / 3300.0f;  // 8.4 V -> 2.08 V
// Set to (multimeter voltage / shown voltage) if the reading is off.
const float BATTERY_CALIBRATION = 1.000f;
const float BATTERY_ABSENT_V = 3.0f;   // Below: no battery (e.g. USB only).
const float BATTERY_PRESENT_V = 6.6f;  // Seen this long enough: battery present, cutoff armed.
// 3.2 V per cell: motors off until restart. A test build can raise it with
// -DBATTERY_TEST_EMPTY_V=8.6 (above any 2S voltage) to test the cutoff
// without draining the battery. Never use that build for driving.
#ifdef BATTERY_TEST_EMPTY_V
const float BATTERY_EMPTY_V = BATTERY_TEST_EMPTY_V;
#else
const float BATTERY_EMPTY_V = 6.4f;
#endif
const float BATTERY_LOW_V = BATTERY_EMPTY_V + 0.4f;  // 6.8 V (3.4 V per cell): warning.
const float BATTERY_OK_V = BATTERY_EMPTY_V + 0.5f;   // Back above 6.9 V: warning cleared.
const unsigned long BATTERY_SAMPLE_MS = 100;
const unsigned long BATTERY_ARM_MS = 2000;
const unsigned long BATTERY_EMPTY_MS = 3000;  // Ignore short dips when the motors start.

BatteryState batteryState = BATTERY_NONE;
float batteryVolts = 0;
volatile bool batteryEmpty = false;  // Own measurement, or reported by the peer.

const char *batteryStateName() {
  switch (batteryState) {
    case BATTERY_OK: return "ok";
    case BATTERY_LOW: return "low";
    case BATTERY_EMPTY: return "empty";
    default: return "none";
  }
}

void setBatteryState(BatteryState next) {
  if (next == batteryState) return;
  batteryState = next;
  if (next == BATTERY_EMPTY) batteryEmpty = true;
  Serial.printf("Battery %s (%.2f V)%s\n", batteryStateName(), batteryVolts,
                next == BATTERY_EMPTY ? ": motors disabled until restart" : "");
}

void updateBattery() {
  static unsigned long lastSampleMs = 0;
  static unsigned long presentSinceMs = 0;
  static unsigned long emptySinceMs = 0;
  unsigned long now = millis();
  if (now - lastSampleMs < BATTERY_SAMPLE_MS) return;
  lastSampleMs = now;

  uint32_t millivolts = 0;
  for (int i = 0; i < 8; i++) millivolts += analogReadMilliVolts(BATTERY_PIN);
  float volts = millivolts / 8 / 1000.0f * BATTERY_DIVIDER * BATTERY_CALIBRATION;
  // Smooth out noise and the dips when the motors switch.
  batteryVolts = batteryVolts == 0 ? volts : batteryVolts * 0.8f + volts * 0.2f;

  if (batteryState == BATTERY_EMPTY) return;  // Latched until restart.

  if (batteryVolts < BATTERY_ABSENT_V) {  // Battery unplugged, e.g. running on USB.
    presentSinceMs = emptySinceMs = 0;
    setBatteryState(BATTERY_NONE);
    return;
  }
  if (batteryState == BATTERY_NONE) {
    // Only arm the cutoff once a real battery was seen, so a floating or
    // half-connected pin can't disable the motors.
    if (batteryVolts < BATTERY_PRESENT_V) presentSinceMs = 0;
    else if (presentSinceMs == 0) presentSinceMs = now;
    else if (now - presentSinceMs >= BATTERY_ARM_MS) setBatteryState(BATTERY_OK);
    return;
  }

  if (batteryVolts >= BATTERY_EMPTY_V) emptySinceMs = 0;
  else if (emptySinceMs == 0) emptySinceMs = now;
  else if (now - emptySinceMs >= BATTERY_EMPTY_MS) {
    setBatteryState(BATTERY_EMPTY);
    return;
  }
  if (batteryVolts < BATTERY_LOW_V) setBatteryState(BATTERY_LOW);
  else if (batteryVolts > BATTERY_OK_V) setBatteryState(BATTERY_OK);
}

// ---- Status LED -------------------------------------------------------------
// Built-in addressable RGB LED (GPIO8 on ESP32-C6 boards). Each write takes a
// moment, so only write when the color changes.
const uint8_t LED_LEVEL = 30;  // Brightness 0-255; the LED is very bright.
uint32_t ledColor = 0xFFFFFFFF;  // Nothing written yet.

void setLed(uint8_t red, uint8_t green, uint8_t blue) {
  uint32_t color = ((uint32_t)red << 16) | ((uint32_t)green << 8) | blue;
  if (color == ledColor) return;
  ledColor = color;
  rgbLedWrite(RGB_BUILTIN, red, green, blue);
}

// Blinking red = battery empty, red = error, magenta = safety stop (1 s),
// white = standing by (the other controller drives), blue = web control,
// green = gamepad connected, yellow = waiting for a controller.
// Flickering off once a second = battery low.
void updateStatusLed() {
  unsigned long now = millis();
  uint8_t r, g, b;
  if (batteryEmpty) {
    bool on = (now / BATTERY_EMPTY_BLINK_MS) % 2 == 0;
    r = on ? LED_LEVEL : 0; g = 0; b = 0;
  }
  else if (radioFailed || controlTaskFailed) { r = LED_LEVEL; g = 0; b = 0; }
  else if (lastSafetyStopMs != 0 && now - lastSafetyStopMs < SAFETY_STOP_LED_MS) {
    r = LED_LEVEL; g = 0; b = LED_LEVEL;
  }
  else if (!isActive) { r = LED_LEVEL / 2; g = LED_LEVEL / 2; b = LED_LEVEL / 2; }
  else if (webInControl) { r = 0; g = 0; b = LED_LEVEL; }
  else if (remoteActive) { r = 0; g = LED_LEVEL; b = 0; }
  else { r = LED_LEVEL; g = LED_LEVEL * 2 / 3; b = 0; }
  if (batteryState == BATTERY_LOW &&
      now % BATTERY_LOW_FLICKER_PERIOD_MS < BATTERY_LOW_FLICKER_OFF_MS) {
    r = g = b = 0;
  }
  setLed(r, g, b);
}

// ---- Gamepad input ------------------------------------------------------------
struct RemotePacket {
  ControlPacket control;
  unsigned long receivedAtMs;
};
QueueHandle_t remoteQueues[GAMEPAD_COUNT];  // Latest packet of each gamepad.

// Written by onRemotePacket (Wi-Fi task), logged by loop().
volatile uint32_t rejectedPacketCount = 0;
uint8_t lastRejectedMac[6] = {};

void onRemotePacket(const esp_now_recv_info_t *info, const uint8_t *data, int length) {
#ifdef IGNORE_GAMEPAD_AFTER_MS
  // Test build: simulate this controller losing the gamepad (radio failure).
  if (millis() > IGNORE_GAMEPAD_AFTER_MS) return;
#endif
  int gamepad = -1;
  for (int i = 0; i < GAMEPAD_COUNT; i++) {
    if (memcmp(info->src_addr, GAMEPAD_MACS[i], 6) == 0) gamepad = i;
  }
  if (gamepad < 0) {
    memcpy(lastRejectedMac, info->src_addr, 6);
    rejectedPacketCount = rejectedPacketCount + 1;
    return;
  }
  if (length != sizeof(ControlPacket)) return;
  RemotePacket packet;
  memcpy(&packet.control, data, sizeof(ControlPacket));
  if (!isValidPacket(packet.control)) return;
  packet.receivedAtMs = millis();
  xQueueOverwrite(remoteQueues[gamepad], &packet);
}

// ---- Web input (E1) -------------------------------------------------------------
// Web handlers run in loop(); they only record the request for controlTask.
// The page's buttons are full throttle or full steering.
portMUX_TYPE webLock = portMUX_INITIALIZER_UNLOCKED;
int8_t webThrottle = 0;
int8_t webSteering = 0;
unsigned long webCommandAtMs = 0;  // 0 = web not in control.

void requestWebDrive(int8_t throttle, int8_t steering) {
  unsigned long now = millis();
  bool stop = throttle == 0 && steering == 0;
  portENTER_CRITICAL(&webLock);
  webThrottle = throttle;
  webSteering = steering;
  webCommandAtMs = stop ? 0 : now;  // Stop hands control back.
  portEXIT_CRITICAL(&webLock);
}

// ---- Motor output -------------------------------------------------------------
const uint32_t PWM_FULL = 1u << MOTOR_PWM_BITS;  // Duty for "always high".

// One wheel: its two TB6612FNG inputs, which way its motor is mounted, and
// its ramp. Only controlTask drives it; `applied` is read for the status.
struct Wheel {
  const uint8_t pin1, pin2;
  const int8_t mounting;  // 1 = normal, -1 = motor wired the other way round.
  volatile int applied = 0;  // Speed on the pins now, -100..100 (before `mounting`).

  Wheel(uint8_t in1, uint8_t in2, int8_t mount) : pin1(in1), pin2(in2), mounting(mount) {}

  // Both inputs LOW (coasting), PWM attached. False if the PWM won't start.
  bool begin() {
    bool ok = true;
    for (uint8_t pin : {pin1, pin2}) {
      pinMode(pin, OUTPUT);
      digitalWrite(pin, LOW);
      ok = ledcAttach(pin, MOTOR_PWM_HZ, MOTOR_PWM_BITS) && ok;
      ledcWrite(pin, 0);
    }
    return ok;
  }

  // Called every control period with the requested speed: faster only
  // gradually, slower at once, and a coast pause before reversing.
  void drive(int target, unsigned long now) {
    int8_t targetDirection = (target > 0) - (target < 0);
    if (output != 0 && targetDirection != lastDirection) {
      output = 0;  // Reversing or stopping: coast first.
      stoppedAtMs = now;
    } else if (output == 0 && targetDirection != 0 && targetDirection != lastDirection &&
               now - stoppedAtMs < DIRECTION_CHANGE_PAUSE_MS) {
      // Still in the pause before the reversal.
    } else if (abs(target) <= abs(output)) {
      output = target;  // Slower in the same direction.
    } else {
      const int step = max(1, (int)(DRIVE_MAX * CONTROL_PERIOD_MS / WHEEL_ACCEL_MS));
      output += targetDirection * min(step, abs(target - output));
    }
    if (output != 0) lastDirection = targetDirection;
    write(output);
  }

 private:
  int output = 0;
  int8_t lastDirection = 0;  // Sign of the last non-zero output.
  unsigned long stoppedAtMs = 0;

  // speed -100..100. TB6612FNG inputs: HIGH/LOW drives one way, LOW/HIGH the
  // other, HIGH/HIGH brakes, LOW/LOW coasts. For a partial speed the "drive"
  // input stays HIGH and the other one is PWMed, so the motor alternates
  // between driving and braking: the speed follows the duty almost linearly.
  void write(int speed) {
    applied = speed;
    speed *= mounting;
    if (speed == 0) {
      ledcWrite(pin1, 0);
      ledcWrite(pin2, 0);
      return;
    }
    int magnitude = min(abs(speed), (int)DRIVE_MAX);
    int dutyPercent = MOTOR_MIN_DUTY_PERCENT +
                      (100 - MOTOR_MIN_DUTY_PERCENT) * magnitude / DRIVE_MAX;
    uint32_t brake = PWM_FULL - PWM_FULL * dutyPercent / 100;
    ledcWrite(speed > 0 ? pin1 : pin2, PWM_FULL);
    ledcWrite(speed > 0 ? pin2 : pin1, brake);
  }
};

Wheel rightWheel(RIGHT_AIN1, RIGHT_AIN2, RIGHT_MOTOR_DIRECTION);
Wheel leftWheel(LEFT_BIN1, LEFT_BIN2, LEFT_MOTOR_DIRECTION);

// Throttle + steering -> wheel speeds ("arcade" mixing). Full throttle plus
// full steering would ask one wheel for 200 %, so both are scaled down
// together, which keeps the curve's shape.
void mixDrive(int throttle, int steering, int &left, int &right) {
  left = throttle + steering;
  right = throttle - steering;
  int biggest = max(abs(left), abs(right));
  if (biggest > DRIVE_MAX) {
    left = left * DRIVE_MAX / biggest;
    right = right * DRIVE_MAX / biggest;
  }
}

const char *motorsText() {
  static char text[24];
  int left = leftWheel.applied, right = rightWheel.applied;
  if (left == 0 && right == 0) return "stop";
  snprintf(text, sizeof(text), "L%+d/R%+d", left, right);
  return text;
}

void setSelectRelay(bool on) {
  digitalWrite(SELECT_RELAY_PIN, on ? SELECT_RELAY_ON_LEVEL : !SELECT_RELAY_ON_LEVEL);
}

// ---- E1 <-> E2 link -------------------------------------------------------------
// 4-byte frame every 20 ms: magic, flags, sequence, check byte.
const uint8_t LINK_MAGIC = 0xC3;
enum LinkFlag : uint8_t {
  LINK_HAS_GAMEPAD = 1,    // Gamepad packets arriving at the sender.
  LINK_ACTIVE = 2,         // Sender's commands reach the motors.
  LINK_BATTERY_EMPTY = 4,  // Sender measured an empty battery: nobody may drive.
};

uint8_t linkCheck(uint8_t flags, uint8_t seq) {
  return LINK_MAGIC ^ flags ^ seq ^ 0x5A;
}

void sendLinkFrame(uint8_t flags) {
  static uint8_t seq = 0;
  seq++;
  uint8_t frame[4] = {LINK_MAGIC, flags, seq, linkCheck(flags, seq)};
  Serial1.write(frame, sizeof(frame));
}

// Raw link bytes and valid frames received, shown in STATUS to tell a dead
// wire (no bytes) from a garbled one (bytes but no frames).
volatile uint32_t linkBytesReceived = 0;
volatile uint32_t linkFramesReceived = 0;

// Reads all available bytes; returns true if at least one valid frame arrived.
bool readLinkFrames(uint8_t &flags) {
  static uint8_t buffer[4];
  static uint8_t count = 0;
  bool received = false;
  while (Serial1.available()) {
    uint8_t byte = Serial1.read();
    linkBytesReceived = linkBytesReceived + 1;
    if (count == 0 && byte != LINK_MAGIC) continue;  // Resynchronize on the magic byte.
    buffer[count++] = byte;
    if (count < sizeof(buffer)) continue;
    if (buffer[3] == linkCheck(buffer[1], buffer[2])) {
      flags = buffer[1];
      received = true;
      linkFramesReceived = linkFramesReceived + 1;
      count = 0;
    } else {
      // Bad frame (e.g. boot messages on the UART): drop the first byte and
      // look for the magic byte again in the rest.
      memmove(buffer, buffer + 1, 3);
      count = 3;
      while (count > 0 && buffer[0] != LINK_MAGIC) {
        memmove(buffer, buffer + 1, count - 1);
        count--;
      }
    }
  }
  return received;
}

// ---- Control task -------------------------------------------------------------
// Decides who drives, switches the relay (E2), follows the gamepad or web
// page, and writes the motor pins. Runs every 10 ms, watched by the watchdog.
void controlTask(void *) {
  esp_task_wdt_add(nullptr);

  struct Gamepad {
    bool alive = false;            // Packets arriving.
    unsigned long lastPacketMs = 0;
    int8_t throttle = 0;
    int8_t steering = 0;
  } gamepads[GAMEPAD_COUNT];
  int8_t remoteThrottle = 0;
  int8_t remoteSteering = 0;
  unsigned long lastRemotePacketMs = 0;
  unsigned long lastPeerFrameMs = 0;
  unsigned long lastLinkSendMs = 0;
  unsigned long switchWantedSinceMs = 0;
  unsigned long lastSwitchMs = 0;
  bool wasWebInControl = false;

  for (;;) {
    esp_task_wdt_reset();
    unsigned long now = millis();

    // -- Gamepads
    for (int i = 0; i < GAMEPAD_COUNT; i++) {
      Gamepad &pad = gamepads[i];
      RemotePacket packet;
      if (remoteQueues[i] != nullptr && xQueueReceive(remoteQueues[i], &packet, 0) == pdTRUE &&
          now - packet.receivedAtMs <= REMOTE_TIMEOUT_MS) {
        if (!pad.alive) Serial.printf("Gamepad G%d connected\n", i + 1);
        pad.alive = true;
        pad.lastPacketMs = packet.receivedAtMs;
        pad.throttle = packet.control.throttle;
        pad.steering = packet.control.steering;
      }
      if (pad.alive && now - pad.lastPacketMs > REMOTE_TIMEOUT_MS) {
        pad.alive = false;
        if (i == controllingGamepad && (pad.throttle != 0 || pad.steering != 0) && isActive) {
          safetyStopCount = safetyStopCount + 1;
        }
        pad.throttle = pad.steering = 0;
        Serial.printf("Gamepad G%d signal lost\n", i + 1);
      }
    }

    // The gamepad in control keeps it until its own packets stop: G2 takes
    // over when G1 is lost and stays in control when G1 comes back (and the
    // other way round). With neither in control, G1 is preferred.
    int8_t controller = controllingGamepad;
    if (controller >= 0 && !gamepads[controller].alive) controller = -1;
    if (controller < 0) controller = gamepads[0].alive ? 0 : gamepads[1].alive ? 1 : -1;
    if (controller != controllingGamepad) {
      if (controller < 0) Serial.println("No gamepad in control");
      else Serial.printf("Gamepad G%d in control\n", controller + 1);
      controllingGamepad = controller;
    }
    remoteActive = controller >= 0;
    if (remoteActive) {
      remoteThrottle = gamepads[controller].throttle;
      remoteSteering = gamepads[controller].steering;
      lastRemotePacketMs = gamepads[controller].lastPacketMs;
    } else {
      remoteThrottle = remoteSteering = 0;
    }

    // -- Link to the other controller
    uint8_t flags;
    if (readLinkFrames(flags)) {
      if (!peerAlive) Serial.printf("Link to %s OK\n", isPrimary ? "E2" : "E1");
      peerAlive = true;
      peerFlags = flags;
      lastPeerFrameMs = now;
      if (flags & LINK_BATTERY_EMPTY) {
        if (!batteryEmpty) Serial.println("Peer reports battery empty: motors disabled");
        batteryEmpty = true;
      }
    }
    if (peerAlive && now - lastPeerFrameMs > PEER_TIMEOUT_MS) {
      peerAlive = false;
      peerFlags = 0;
      Serial.printf("Link to %s LOST\n", isPrimary ? "E2" : "E1");
    }
    bool peerHasGamepad = peerAlive && (peerFlags & LINK_HAS_GAMEPAD);
    bool peerIsActive = peerAlive && (peerFlags & LINK_ACTIVE);

    // -- Who drives
    if (isPrimary) {
      // E1 drives unless E2 says it has taken over. If E2 is silent, E1 keeps
      // driving: a dead E2 can't hold the relay on.
      isActive = !peerIsActive;
    } else {
      // E2 takes over when E1 is silent or has lost the gamepad, as long as E2
      // itself hears the gamepad. It hands back only if it loses the gamepad
      // while E1 still has it.
      bool wantEngaged = relayEngaged ? !(!remoteActive && peerHasGamepad)
                                      : remoteActive && !peerHasGamepad;
      if (wantEngaged == relayEngaged) {
        switchWantedSinceMs = 0;
      } else if (switchWantedSinceMs == 0) {
        switchWantedSinceMs = now;
      } else if (now - switchWantedSinceMs >= TAKEOVER_CONFIRM_MS &&
                 now - lastSwitchMs >= SWITCH_HOLD_MS) {
        relayEngaged = wantEngaged;
        setSelectRelay(relayEngaged);
        lastSwitchMs = now;
        switchWantedSinceMs = 0;
        if (relayEngaged) {
          takeoverCount = takeoverCount + 1;
          Serial.printf("TAKEOVER: E2 drives (E1 %s)\n",
                        peerAlive ? "lost the gamepad" : "not responding");
        } else {
          Serial.println("HANDBACK: E1 drives (E2 lost the gamepad)");
        }
      }
      isActive = relayEngaged;
    }

    // -- Tell the other controller how we are
    if (now - lastLinkSendMs >= LINK_SEND_INTERVAL_MS) {
      lastLinkSendMs = now;
      sendLinkFrame((remoteActive ? LINK_HAS_GAMEPAD : 0) | (isActive ? LINK_ACTIVE : 0) |
                    (batteryEmpty ? LINK_BATTERY_EMPTY : 0));
    }

    // -- What to drive
    portENTER_CRITICAL(&webLock);
    int8_t webT = webThrottle;
    int8_t webS = webSteering;
    unsigned long webAt = webCommandAtMs;
    portEXIT_CRITICAL(&webLock);
    bool webNow = webAt != 0 && now - webAt <= WEB_TIMEOUT_MS;
    if (wasWebInControl && !webNow && webAt != 0 && isActive) {
      safetyStopCount = safetyStopCount + 1;  // Web commands stopped arriving.
    }
    wasWebInControl = webNow;
    webInControl = webNow;

    int throttle = 0, steering = 0;
    unsigned long commandAt = now;
    if (webNow) { throttle = webT; steering = webS; commandAt = webAt; }
    else if (remoteActive) {
      throttle = remoteThrottle;
      steering = remoteSteering;
      commandAt = lastRemotePacketMs;
    }
    if (!isActive || batteryEmpty) throttle = steering = 0;  // Standby, or protect the cells.
    if ((throttle != 0 || steering != 0) && now - commandAt > MOTOR_TIMEOUT_MS) {
      safetyStopCount = safetyStopCount + 1;
      throttle = steering = 0;
    }

    // -- Motor pins: mix, then ramp each wheel
    int left, right;
    mixDrive(throttle, steering, left, right);
    leftWheel.drive(left, now);
    rightWheel.drive(right, now);
    vTaskDelay(pdMS_TO_TICKS(CONTROL_PERIOD_MS));
  }
}

// ---- Web server (E1) -------------------------------------------------------------
WebServer server(80);

void sendOk() {
  server.send(204);
}

// Every request from the web page carries the page's random id (sid) and an
// increasing counter (seq). Requests use separate connections and can arrive
// out of order, so a late "forward" could otherwise restart the car after
// "stop".
String lastWebSession;
uint32_t lastDriveSeq = 0;

bool isFreshWebRequest() {
  String session = server.arg("sid");
  if (session.isEmpty()) return true;  // Manual request (e.g. curl): no ordering.
  uint32_t seq = strtoul(server.arg("seq").c_str(), nullptr, 10);
  if (session != lastWebSession) {  // Page reloaded or another device.
    lastWebSession = session;
    lastDriveSeq = 0;
  }
  if (seq <= lastDriveSeq) return false;
  lastDriveSeq = seq;
  return true;
}

void webMove(int8_t throttle, int8_t steering) {
  if (isFreshWebRequest()) requestWebDrive(throttle, steering);
  sendOk();
}

void handleRoot() {
  server.send_P(200, "text/html; charset=utf-8", WEB_PAGE);
}

const char *gamepadName() {
  int8_t pad = controllingGamepad;
  return pad == 0 ? "G1" : pad == 1 ? "G2" : "none";
}

const char *controlSource() {
  if (!isActive) return "standby";
  if (webInControl) return "web";
  if (remoteActive) return "gamepad";
  return "none";
}

// Which driver is enabled, as far as this controller knows.
const char *enabledDriver() {
  if (isPrimary) return isActive ? "E1" : "E2";
  return relayEngaged ? "E2" : "E1";
}

const char *peerState() {
  if (!peerAlive) return "lost";
  if (peerFlags & LINK_ACTIVE) return (peerFlags & LINK_HAS_GAMEPAD) ? "active,gamepad" : "active";
  return (peerFlags & LINK_HAS_GAMEPAD) ? "standby,gamepad" : "standby";
}

// One line every STATUS_INTERVAL_MS, so the state can be checked at any time.
void printStatus() {
  static unsigned long lastStatusMs = 0;
  if (millis() - lastStatusMs < STATUS_INTERVAL_MS) return;
  lastStatusMs = millis();
  Serial.printf("STATUS role=%s driver=%s peer=%s control=%s motors=%s gamepad=%s "
                "link=%lub/%luf battery=%.2fV(%s) takeovers=%lu safetyStops=%lu rejected=%lu "
                "uptime=%lus\n",
                roleName(), enabledDriver(), peerState(), controlSource(),
                motorsText(), gamepadName(),
                (unsigned long)linkBytesReceived, (unsigned long)linkFramesReceived, batteryVolts, batteryEmpty ? "empty" : batteryStateName(),
                (unsigned long)takeoverCount, (unsigned long)safetyStopCount,
                (unsigned long)rejectedPacketCount, millis() / 1000);
}

// JSON for the web page's status bar. Same fields as the serial status line.
void handleStatus() {
  char json[360];
  snprintf(json, sizeof(json),
           "{\"role\":\"%s\",\"driver\":\"%s\",\"peer\":\"%s\",\"control\":\"%s\","
           "\"motors\":\"%s\",\"gamepad\":\"%s\",\"battery\":%.2f,\"batteryState\":\"%s\","
           "\"takeovers\":%lu,\"safetyStops\":%lu,\"rejected\":%lu,\"uptime\":%lu}",
           roleName(), enabledDriver(), peerState(), controlSource(),
           motorsText(), gamepadName(), batteryVolts,
           batteryEmpty ? "empty" : batteryStateName(), (unsigned long)takeoverCount,
           (unsigned long)safetyStopCount, (unsigned long)rejectedPacketCount, millis() / 1000);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

// ---- Wi-Fi ----------------------------------------------------------------------
const int WIFI_START_ATTEMPTS = 3;

// E1: soft AP for the web page. E2: station mode, no network of its own.
// Both receive ESP-NOW on RADIO_CHANNEL. Once E1 booted with the radio deaf
// (the gamepads got no acknowledgement until a reset), so the result is
// checked and retried, and a failure shows on the LED and serial output.
bool startWifi() {
  for (int attempt = 1; attempt <= WIFI_START_ATTEMPTS; attempt++) {
    bool started;
    if (isPrimary) {
      started = WiFi.mode(WIFI_AP) && WiFi.softAP(WIFI_NAME, WIFI_PASSWORD, RADIO_CHANNEL);
    } else {
      started = WiFi.mode(WIFI_STA) && WiFi.setChannel(RADIO_CHANNEL) == ESP_OK;
    }
    uint8_t channel = 0;
    wifi_second_chan_t secondary;
    esp_wifi_get_channel(&channel, &secondary);
    if (started && channel == RADIO_CHANNEL) return true;
    Serial.printf("Wi-Fi start failed (attempt %d of %d): %s, channel %u\n", attempt,
                  WIFI_START_ATTEMPTS, started ? "started" : "not started", channel);
    WiFi.mode(WIFI_OFF);
    delay(200);
  }
  return false;
}

// ---- Setup / loop -------------------------------------------------------------
void setup() {
  // Motor pins low and the relay off before anything else. (A pin made an
  // output starts LOW for a few microseconds - far too short for the relay.)
  bool motorsReady = rightWheel.begin() & leftWheel.begin();  // & so both run.

  uint8_t baseMac[6];
  esp_read_mac(baseMac, ESP_MAC_BASE);
  isPrimary = memcmp(baseMac, PRIMARY_BASE_MAC, 6) == 0;
  if (!isPrimary) {
    pinMode(SELECT_RELAY_PIN, OUTPUT);
    setSelectRelay(false);
  }

  Serial.begin(115200);
  // Give a serial monitor a moment to connect so the boot messages are seen.
  // Without USB this just delays startup by STARTUP_SERIAL_WAIT_MS.
  unsigned long serialWaitStart = millis();
  while (!Serial && millis() - serialWaitStart < STARTUP_SERIAL_WAIT_MS) delay(10);
  Serial.printf("Role: %s (base MAC %02x:%02x:%02x:%02x:%02x:%02x)\n", roleName(),
                baseMac[0], baseMac[1], baseMac[2], baseMac[3], baseMac[4], baseMac[5]);
#ifdef BATTERY_TEST_EMPTY_V
  Serial.printf("TEST BUILD: battery cutoff at %.2f V - not for driving\n", BATTERY_EMPTY_V);
#endif
#ifdef IGNORE_GAMEPAD_AFTER_MS
  Serial.printf("TEST BUILD: ignoring the gamepad after %lu s\n",
                (unsigned long)(IGNORE_GAMEPAD_AFTER_MS / 1000));
#endif

  Serial1.begin(LINK_BAUD, SERIAL_8N1, LINK_RX_PIN, LINK_TX_PIN);

  if (!startWifi()) radioFailed = true;  // Red LED; E2 takes over if E1 hears no gamepad.
  esp_wifi_set_ps(WIFI_PS_NONE);

  bool queuesReady = true;
  for (int i = 0; i < GAMEPAD_COUNT; i++) {
    remoteQueues[i] = xQueueCreate(1, sizeof(RemotePacket));
    queuesReady = queuesReady && remoteQueues[i] != nullptr;
  }
  if (queuesReady && esp_now_init() == ESP_OK) {
    esp_now_register_recv_cb(onRemotePacket);
    Serial.println("Gamepad receiver ready");
  } else {
    Serial.println("Gamepad receiver failed to start");
    radioFailed = true;
  }
  // The gamepad sends to this address: PRIMARY_RADIO_MAC / STANDBY_RADIO_MAC
  // in RobotProtocol.h must match.
  String radioMac = isPrimary ? WiFi.softAPmacAddress() : WiFi.macAddress();
  const uint8_t *expected = isPrimary ? PRIMARY_RADIO_MAC : STANDBY_RADIO_MAC;
  char expectedText[18];
  snprintf(expectedText, sizeof(expectedText), "%02X:%02X:%02X:%02X:%02X:%02X", expected[0],
           expected[1], expected[2], expected[3], expected[4], expected[5]);
  Serial.printf("Radio MAC (gamepad sends here): %s%s\n", radioMac.c_str(),
                radioMac.equalsIgnoreCase(expectedText)
                    ? ""
                    : " - does NOT match RobotProtocol.h, the gamepads can't reach this board");

  // Restart the board if controlTask hangs. Only controlTask is watched: loop()
  // can legitimately block for seconds in the web server.
  esp_task_wdt_config_t watchdog = {WATCHDOG_TIMEOUT_MS, 0, true};
  if (esp_task_wdt_reconfigure(&watchdog) != ESP_OK) esp_task_wdt_init(&watchdog);

  // Priority 2: above loop() (1), below the Wi-Fi stack.
  if (!motorsReady) {
    // No control task means no link frames, so E2 takes over.
    Serial.println("Motor PWM failed to start; this controller can't drive");
    controlTaskFailed = true;
  } else if (xTaskCreate(controlTask, "control", 4096, nullptr, 2, nullptr) != pdPASS) {
    // No link frames are sent, so E2 takes over; this board's pins stay low.
    Serial.println("Control task failed to start; this controller can't drive");
    controlTaskFailed = true;
  }

  if (isPrimary) {
    server.on("/", handleRoot);
    server.on("/status", handleStatus);
    server.on("/forward", []() { webMove(DRIVE_MAX, 0); });
    server.on("/backward", []() { webMove(-DRIVE_MAX, 0); });
    server.on("/left", []() { webMove(0, -DRIVE_MAX); });  // turn on the spot
    server.on("/right", []() { webMove(0, DRIVE_MAX); });
    server.on("/stop", []() { webMove(0, 0); });
    server.begin();
    Serial.print("Open: http://");
    Serial.println(WiFi.softAPIP());
  }
}

void loop() {
  static uint32_t loggedSafetyStops = 0;
  if (safetyStopCount != loggedSafetyStops) {
    loggedSafetyStops = safetyStopCount;
    Serial.println("Safety stop: drive commands stopped arriving");
    lastSafetyStopMs = millis();
  }

  static uint32_t loggedRejected = 0;
  static unsigned long lastRejectedLogMs = 0;
  if (rejectedPacketCount != loggedRejected &&
      millis() - lastRejectedLogMs >= REJECTED_LOG_INTERVAL_MS) {
    const uint8_t *mac = lastRejectedMac;
    Serial.printf("Ignored %lu ESP-NOW packet(s) from unknown sender, last: "
                  "%02x:%02x:%02x:%02x:%02x:%02x\n",
                  (unsigned long)(rejectedPacketCount - loggedRejected),
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    loggedRejected = rejectedPacketCount;
    lastRejectedLogMs = millis();
  }

  updateBattery();
  updateStatusLed();
  printStatus();
  if (isPrimary) server.handleClient();
  delay(1);
}
