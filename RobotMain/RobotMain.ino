#include <WiFi.h>
#include <WebServer.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <RobotProtocol.h>  // Shared with HandheldGamepad: channel, MACs, packet.
#include "web_page.h"       // WEB_PAGE: the control page served at "/".

const char *WIFI_NAME = "Robot-Car";
const char *WIFI_PASSWORD = "robotcar123";
// Only packets from GAMEPAD_MAC (RobotProtocol.h) are accepted. The car logs
// the MAC of every rejected sender, to make a replacement gamepad easy to add.
const unsigned long REJECTED_LOG_INTERVAL_MS = 5000;
const unsigned long STATUS_INTERVAL_MS = 2000;
const unsigned long STARTUP_SERIAL_WAIT_MS = 1500;
const unsigned long REMOTE_TIMEOUT_MS = 450;
const unsigned long WEB_TIMEOUT_MS = 500;

// TB6612FNG: PWMA, PWMB and STBY connect to ESP 3V3 for full speed.
// VCC connects to ESP 3V3. VM connects to the 5V buck converter output.
// AO1/AO2 = right motor, BO1/BO2 = left motor. All grounds are common.
const uint8_t RIGHT_AIN1 = 18;
const uint8_t RIGHT_AIN2 = 19;
const uint8_t LEFT_BIN1 = 20;
const uint8_t LEFT_BIN2 = 21;
const uint8_t RELAY_PIN = 22;
// 1 = normal, -1 = motor wired the other way round. Set so that "forward"
// spins both wheels forward instead of swapping the motor wires.
const int8_t RIGHT_MOTOR_DIRECTION = -1;
const int8_t LEFT_MOTOR_DIRECTION = 1;

// Enforced by driveTask(), independent of loop(): the motors stop if no
// drive command arrived for this long. Handheld repeats every 30 ms and the
// web page every 150 ms, so this only fires when commands really stop.
const unsigned long MOTOR_TIMEOUT_MS = 500;
const unsigned long DRIVE_TASK_PERIOD_MS = 10;
// Every change between two directions reverses at least one motor. Coasting
// this long first avoids the current spike of an instant reversal, which can
// pull the 5 V rail down and reset the ESP.
const unsigned long DIRECTION_CHANGE_PAUSE_MS = 100;

WebServer server(80);
bool remoteActive = false;
unsigned long lastRemotePacketMs = 0;
bool webActive = false;
unsigned long lastWebCommandMs = 0;
uint8_t lastRemoteCommand = 255;
bool relayIsOn = false;
uint32_t lastSenderSession = 0;
uint8_t lastRelayPressCount = 0;
bool radioFailed = false;
bool driveTaskFailed = false;
unsigned long lastSafetyStopMs = 0;
const unsigned long SAFETY_STOP_LED_MS = 1000;

// ---- Battery ----------------------------------------------------------------
// 2S pack through a divider: battery + -> 10 k -> GPIO0 -> 3.3 k -> GND.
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

enum BatteryState : uint8_t { BATTERY_NONE, BATTERY_OK, BATTERY_LOW, BATTERY_EMPTY };
BatteryState batteryState = BATTERY_NONE;
float batteryVolts = 0;
volatile bool batteryEmpty = false;  // Read by driveTask: keeps the motors off.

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
  batteryEmpty = next == BATTERY_EMPTY;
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

// Red = error, magenta = safety stop (1 s), blue = web control,
// green = gamepad connected, yellow = waiting for a controller.
// Blinking red = battery empty, flickering off once a second = battery low.
void updateStatusLed() {
  unsigned long now = millis();
  uint8_t r, g, b;
  if (batteryState == BATTERY_EMPTY) {
    bool on = (now / 250) % 2 == 0;
    r = on ? LED_LEVEL : 0; g = 0; b = 0;
  }
  else if (radioFailed || driveTaskFailed) { r = LED_LEVEL; g = 0; b = 0; }
  else if (lastSafetyStopMs != 0 && now - lastSafetyStopMs < SAFETY_STOP_LED_MS) {
    r = LED_LEVEL; g = 0; b = LED_LEVEL;
  }
  else if (webActive) { r = 0; g = 0; b = LED_LEVEL; }
  else if (remoteActive) { r = 0; g = LED_LEVEL; b = 0; }
  else { r = LED_LEVEL; g = LED_LEVEL * 2 / 3; b = 0; }
  if (batteryState == BATTERY_LOW && now % 1000 < 200) r = g = b = 0;
  setLed(r, g, b);
}

struct RemotePacket {
  ControlPacket control;
  unsigned long receivedAtMs;
};
QueueHandle_t remoteQueue;

// Sent by HandheldGamepad (ControlPacket in RobotProtocol.h).
// Written by onRemotePacket (Wi-Fi task), logged by loop().
volatile uint32_t rejectedPacketCount = 0;
uint8_t lastRejectedMac[6] = {};

void onRemotePacket(const esp_now_recv_info_t *info, const uint8_t *data, int length) {
  if (memcmp(info->src_addr, GAMEPAD_MAC, 6) != 0) {
    memcpy(lastRejectedMac, info->src_addr, 6);
    rejectedPacketCount = rejectedPacketCount + 1;
    return;
  }
  if (length != sizeof(ControlPacket)) return;
  RemotePacket packet;
  memcpy(&packet.control, data, sizeof(ControlPacket));
  if (!isValidPacket(packet.control)) return;
  packet.receivedAtMs = millis();
  xQueueOverwrite(remoteQueue, &packet);
}

// ---- Drive control --------------------------------------------------------
// Only driveTask() writes the motor pins. Everything else calls requestDrive(),
// which records the wanted command and when it was asked for. Because
// driveTask() runs on its own, the safety timeout still works while loop() is
// blocked, e.g. for up to 5 s while the web server reads a request that
// stalls halfway or sends a response to a client that stopped answering.
portMUX_TYPE driveLock = portMUX_INITIALIZER_UNLOCKED;
uint8_t requestedCommand = CMD_STOP;
unsigned long requestedAtMs = 0;
volatile uint32_t safetyStopCount = 0;  // Incremented by driveTask, logged by loop.
volatile uint8_t appliedCommand = CMD_STOP;  // What the motors are doing now (driveTask).


void requestDrive(uint8_t command) {
  unsigned long now = millis();
  portENTER_CRITICAL(&driveLock);
  requestedCommand = command;
  requestedAtMs = now;
  portEXIT_CRITICAL(&driveLock);
}

void stopRobot() {
  requestDrive(CMD_STOP);
}

// TB6612FNG direction inputs: HIGH/LOW and LOW/HIGH spin opposite ways.
// Both LOW lets the wheel coast to a stop.
void setMotor(uint8_t pin1, uint8_t pin2, int8_t direction) {
  digitalWrite(pin1, direction > 0 ? HIGH : LOW);
  digitalWrite(pin2, direction < 0 ? HIGH : LOW);
}

void writeMotors(uint8_t command) {
  int8_t right = 0;
  int8_t left = 0;
  if (command == CMD_FORWARD) { right = 1; left = 1; }
  else if (command == CMD_BACKWARD) { right = -1; left = -1; }
  else if (command == CMD_LEFT) { right = 1; left = -1; }   // turn on the spot
  else if (command == CMD_RIGHT) { right = -1; left = 1; }  // turn on the spot
  setMotor(RIGHT_AIN1, RIGHT_AIN2, right * RIGHT_MOTOR_DIRECTION);
  setMotor(LEFT_BIN1, LEFT_BIN2, left * LEFT_MOTOR_DIRECTION);
}

void driveTask(void *) {
  uint8_t current = CMD_STOP;
  unsigned long stoppedAtMs = 0;
  for (;;) {
    portENTER_CRITICAL(&driveLock);
    uint8_t command = requestedCommand;
    unsigned long requestedAt = requestedAtMs;
    portEXIT_CRITICAL(&driveLock);

    if (batteryEmpty) command = CMD_STOP;  // Protect the cells.
    if (command != CMD_STOP && millis() - requestedAt > MOTOR_TIMEOUT_MS) {
      if (current != CMD_STOP) safetyStopCount = safetyStopCount + 1;
      command = CMD_STOP;
    }
    unsigned long now = millis();
    if (command != current) {
      if (current != CMD_STOP) {
        // Stopping, or changing direction: stop first. A new direction is
        // applied on a later tick, once the pause has passed.
        writeMotors(CMD_STOP);
        current = CMD_STOP;
        appliedCommand = CMD_STOP;
        stoppedAtMs = now;
      } else if (now - stoppedAtMs >= DIRECTION_CHANGE_PAUSE_MS) {
        writeMotors(command);
        current = command;
        appliedCommand = command;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(DRIVE_TASK_PERIOD_MS));
  }
}

// This relay module is active LOW: LOW = relay ON, HIGH = relay OFF.
void relayOn() {
  digitalWrite(RELAY_PIN, LOW);
  relayIsOn = true;
}

void relayOff() {
  digitalWrite(RELAY_PIN, HIGH);
  relayIsOn = false;
}

void sendOk() {
  server.send(204);
}

// Every request from the web page carries the page's random id (sid) and an
// increasing counter (seq). Requests use separate connections and can arrive
// out of order, so a late "forward" could otherwise restart the car after
// "stop". Drive and relay commands are ordered separately, so a relay click
// can never cause an older stop to be ignored.
String lastWebSession;
uint32_t lastDriveSeq = 0;
uint32_t lastRelaySeq = 0;

bool isFreshWebRequest(uint32_t &lastSeq) {
  String session = server.arg("sid");
  if (session.isEmpty()) return true;  // Manual request (e.g. curl): no ordering.
  uint32_t seq = strtoul(server.arg("seq").c_str(), nullptr, 10);
  if (session != lastWebSession) {  // Page reloaded or another device.
    lastWebSession = session;
    lastDriveSeq = 0;
    lastRelaySeq = 0;
  }
  if (seq <= lastSeq) return false;
  lastSeq = seq;
  return true;
}

void webMove(uint8_t command) {
  if (!isFreshWebRequest(lastDriveSeq)) {
    sendOk();
    return;
  }
  webActive = true;
  lastWebCommandMs = millis();
  requestDrive(command);
  sendOk();
}

void handleRoot() {
  server.send_P(200, "text/html; charset=utf-8", WEB_PAGE);
}

const char *controlSource() {
  if (webActive) return "web";
  if (remoteActive) return "gamepad";
  return "none";
}

// One line every STATUS_INTERVAL_MS, so the state can be checked at any time.
void printStatus() {
  static unsigned long lastStatusMs = 0;
  if (millis() - lastStatusMs < STATUS_INTERVAL_MS) return;
  lastStatusMs = millis();
  Serial.printf("STATUS control=%s motors=%s relay=%s gamepad=%s battery=%.2fV(%s) "
                "safetyStops=%lu rejected=%lu uptime=%lus\n",
                controlSource(), commandName(appliedCommand), relayIsOn ? "on" : "off",
                remoteActive ? "connected" : "none", batteryVolts, batteryStateName(),
                (unsigned long)safetyStopCount,
                (unsigned long)rejectedPacketCount, millis() / 1000);
}

// JSON for the web page's status bar. Same fields as the serial status line.
void handleStatus() {
  char json[300];
  snprintf(json, sizeof(json),
           "{\"control\":\"%s\",\"motors\":\"%s\",\"relay\":%s,\"gamepad\":%s,"
           "\"battery\":%.2f,\"batteryState\":\"%s\","
           "\"safetyStops\":%lu,\"rejected\":%lu,\"uptime\":%lu}",
           controlSource(), commandName(appliedCommand), relayIsOn ? "true" : "false",
           remoteActive ? "true" : "false", batteryVolts, batteryStateName(),
           (unsigned long)safetyStopCount,
           (unsigned long)rejectedPacketCount, millis() / 1000);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

void setup() {
  Serial.begin(115200);
  // Give a serial monitor a moment to connect so the boot messages are seen.
  // Without USB this just delays startup by STARTUP_SERIAL_WAIT_MS.
  unsigned long serialWaitStart = millis();
  while (!Serial && millis() - serialWaitStart < STARTUP_SERIAL_WAIT_MS) delay(10);

  pinMode(RIGHT_AIN1, OUTPUT);
  pinMode(RIGHT_AIN2, OUTPUT);
  pinMode(LEFT_BIN1, OUTPUT);
  pinMode(LEFT_BIN2, OUTPUT);
  pinMode(RELAY_PIN, OUTPUT);
  writeMotors(CMD_STOP);
  relayOff();

  // Priority 2: above loop() (1), below the Wi-Fi stack.
  if (xTaskCreate(driveTask, "drive", 2048, nullptr, 2, nullptr) != pdPASS) {
    // Motors stay off: nothing else writes the motor pins.
    Serial.println("Drive task failed to start; motors disabled");
    driveTaskFailed = true;
  }

  // The car hosts the web page and receives ESP-NOW on this same channel.
  WiFi.mode(WIFI_AP);
  WiFi.softAP(WIFI_NAME, WIFI_PASSWORD, RADIO_CHANNEL);

  remoteQueue = xQueueCreate(1, sizeof(RemotePacket));
  if (remoteQueue != nullptr && esp_now_init() == ESP_OK) {
    esp_now_register_recv_cb(onRemotePacket);
    Serial.println("Handheld receiver ready");
#ifdef BATTERY_TEST_EMPTY_V
  Serial.printf("TEST BUILD: battery cutoff at %.2f V - not for driving\n", BATTERY_EMPTY_V);
#endif
  } else {
    Serial.println("Handheld receiver failed to start");
    radioFailed = true;
  }

  server.on("/", handleRoot);
  server.on("/status", handleStatus);
  server.on("/forward", []() { webMove(CMD_FORWARD); });
  server.on("/backward", []() { webMove(CMD_BACKWARD); });
  server.on("/left", []() { webMove(CMD_LEFT); });
  server.on("/right", []() { webMove(CMD_RIGHT); });
  server.on("/stop", []() {
    if (isFreshWebRequest(lastDriveSeq)) {
      webActive = false;
      stopRobot();
    }
    sendOk();
  });
  server.on("/relay-on", []() {
    if (isFreshWebRequest(lastRelaySeq)) relayOn();
    sendOk();
  });
  server.on("/relay-off", []() {
    if (isFreshWebRequest(lastRelaySeq)) relayOff();
    sendOk();
  });
  server.begin();

  // The gamepad sends to this address: CAR_MAC in RobotProtocol.h must match.
  Serial.printf("Car radio MAC (soft AP): %s\n", WiFi.softAPmacAddress().c_str());
  Serial.print("Open: http://");
  Serial.println(WiFi.softAPIP());
}

void loop() {
  RemotePacket packet;
  if (remoteQueue != nullptr && xQueueReceive(remoteQueue, &packet, 0) == pdTRUE &&
      millis() - packet.receivedAtMs <= REMOTE_TIMEOUT_MS) {
    if (!remoteActive) Serial.println("Handheld connected");
    remoteActive = true;
    lastRemotePacketMs = packet.receivedAtMs;

    if (packet.control.senderSession != lastSenderSession) {
      // New handheld (or this car rebooted): adopt its current count so
      // presses made before we heard it do not toggle the relay.
      lastSenderSession = packet.control.senderSession;
      lastRelayPressCount = packet.control.relayPressCount;
    }
    uint8_t newPresses = packet.control.relayPressCount - lastRelayPressCount;
    if (newPresses != 0) {
      if (newPresses % 2 == 1) {
        if (relayIsOn) relayOff();
        else relayOn();
        Serial.println(relayIsOn ? "Relay ON" : "Relay OFF");
      }
      lastRelayPressCount = packet.control.relayPressCount;
    }

    if (packet.control.command != lastRemoteCommand) {
      Serial.print("Handheld command: ");
      Serial.println(packet.control.command);
      lastRemoteCommand = packet.control.command;
    }
    if (!webActive) requestDrive(packet.control.command);
  }

  if (remoteActive && millis() - lastRemotePacketMs > REMOTE_TIMEOUT_MS) {
    if (!webActive) stopRobot();
    remoteActive = false;
    lastRemoteCommand = 255;
    Serial.println("Handheld signal lost; stopped");
  }

  if (webActive && millis() - lastWebCommandMs > WEB_TIMEOUT_MS) {
    stopRobot();
    webActive = false;
  }

  static uint32_t loggedSafetyStops = 0;
  if (safetyStopCount != loggedSafetyStops) {
    loggedSafetyStops = safetyStopCount;
    Serial.println("Safety stop: no drive command in time");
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
  server.handleClient();
  delay(1);
}
