#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <RobotProtocol.h>  // Shared with RobotMain: channel, MACs, packet.

// VRX=GPIO0, VRY=GPIO1. Joystick power must be 3V3, never 5V: on 5V the stick
// outputs more than the ESP32's pins can take.
// The stick's push button (SW) isn't used.
const uint8_t JOYSTICK_X_PIN = 0;
const uint8_t JOYSTICK_Y_PIN = 1;
// Every packet goes directly to both car controllers (PRIMARY_RADIO_MAC and
// STANDBY_RADIO_MAC in RobotProtocol.h), so either can drive if the other
// fails. Each controller's radio confirms its copy, and the send callback
// tells us which ones are receiving. A link counts as lost if no packet was
// confirmed for LINK_TIMEOUT_MS (one is sent every SEND_INTERVAL_MS).
// Readings at the ends of each axis, measured with JoystickCalibration
// (joystick powered from 3V3), one row per gamepad in GAMEPAD_MACS order. The
// board picks its row by MAC at boot, so G1 and G2 run the same firmware.
// The two sides of an axis don't have exactly the same travel, so each side
// is scaled separately. The center is measured at every boot.
struct StickRange {
  int xMin, xMax, yMin, yMax;
};
const StickRange STICK_RANGES[GAMEPAD_COUNT] = {
    {0, 3303, 0, 3307},  // G1
    {0, 3254, 0, 3256},  // G2, calibrated 2026-12-04
};
StickRange stick = STICK_RANGES[0];  // Set in setup(); G1's if the MAC is unknown.
const char *gamepadName = "unknown";
// Stick position -> throttle/steering (-100..100), per axis, as a percentage
// of the travel on that side: inside DEADZONE it's 0 (the stick never rests
// exactly in the center), beyond FULL_SCALE it's 100, linear in between.
const int DEADZONE_PERCENT = 12;
const int FULL_SCALE_PERCENT = 95;
// Response curve: 0 = linear, 100 = cubic. Higher = gentler near the center
// with full speed still at full deflection. At 70, half the stick gives 24 %.
const int EXPO_PERCENT = 70;
// Steering at full deflection, so turning isn't as twitchy as driving.
const int STEERING_MAX_PERCENT = 30;
// Boot calibration is only accepted when the stick is at rest: the readings
// must be steady, and their average must lie in the middle part of each axis
// (not pushed). Otherwise it retries, and the radio stays off until then.
const int CENTER_SAMPLES = 20;
const int CENTER_MAX_NOISE = 100;       // Max - min of the samples; at rest ~20-45.
const int CENTER_EDGE_MARGIN_PERCENT = 30;  // Center must be >30 % away from both ends.
// If ESP-NOW won't start, retry a few times, then restart the board.
const int RADIO_START_ATTEMPTS = 3;

// ---- Timing -----------------------------------------------------------------
const unsigned long SAMPLE_INTERVAL_MS = 10;
const unsigned long SEND_INTERVAL_MS = 30;
const unsigned long SEND_CALLBACK_TIMEOUT_MS = 100;  // Resend if no send callback.
const unsigned long LINK_TIMEOUT_MS = 300;
const unsigned long NO_LINK_BLINK_MS = 250;
const unsigned long STATUS_PRINT_MS = 2000;
const unsigned long STARTUP_SERIAL_WAIT_MS = 1500;
const unsigned long CENTER_RETRY_MS = 900;  // Plus the sampling: about one message per second.
const unsigned long RADIO_RETRY_DELAY_MS = 500;
const unsigned long RADIO_FAILED_RESTART_MS = 5000;  // Red LED this long, then restart.

bool radioReady = false;
volatile uint8_t pendingSends = 0;  // Send confirmations still expected.
uint8_t peerCount = 0;
// Last packet each controller confirmed (written by the radio callback).
volatile unsigned long lastDeliveredPrimaryMs = 0;
volatile unsigned long lastDeliveredStandbyMs = 0;
int centerX = 2048;
int centerY = 2048;
uint32_t senderSession = 0;
unsigned long lastSendMs = 0;
unsigned long lastStatusMs = 0;

int8_t throttle = 0;  // -100..100, + = forward
int8_t steering = 0;  // -100..100, + = right
bool wasMoving = false;
unsigned long lastSampleMs = 0;
int joystickX = 2048;
int joystickY = 2048;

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

bool deliveredRecently(unsigned long delivered, unsigned long now) {
  if (delivered == 0) return false;
  return delivered >= now || now - delivered < LINK_TIMEOUT_MS;
}

bool primaryLinkOk(unsigned long now) { return deliveredRecently(lastDeliveredPrimaryMs, now); }
bool standbyLinkOk(unsigned long now) { return deliveredRecently(lastDeliveredStandbyMs, now); }

// The car can be driven as long as at least one controller receives us.
bool carLinkOk(unsigned long now) {
  return primaryLinkOk(now) || standbyLinkOk(now);
}

bool standbyConfigured() {
  for (uint8_t b : STANDBY_RADIO_MAC) if (b != 0) return true;
  return false;
}

// Red = radio failed, blinking yellow = the car isn't receiving, cyan = car
// receiving, stick pushed, green = car receiving, stick centered.
void updateStatusLed(unsigned long now) {
  if (!radioReady) setLed(LED_LEVEL, 0, 0);
  else if (!carLinkOk(now)) {
    bool on = (now / NO_LINK_BLINK_MS) % 2 == 0;
    setLed(on ? LED_LEVEL : 0, on ? LED_LEVEL * 2 / 3 : 0, 0);
  }
  else if (throttle != 0 || steering != 0) setLed(0, LED_LEVEL, LED_LEVEL);
  else setLed(0, LED_LEVEL, 0);
}

// Called once per controller. For a direct (non-broadcast) send, SUCCESS
// means that controller's radio acknowledged the packet.
void onRadioSent(const esp_now_send_info_t *info, esp_now_send_status_t status) {
  if (status == ESP_NOW_SEND_SUCCESS && info != nullptr && info->des_addr != nullptr) {
    if (memcmp(info->des_addr, PRIMARY_RADIO_MAC, 6) == 0) lastDeliveredPrimaryMs = millis();
    else if (memcmp(info->des_addr, STANDBY_RADIO_MAC, 6) == 0) lastDeliveredStandbyMs = millis();
  }
  if (pendingSends > 0) pendingSends = pendingSends - 1;
}

// -100..100: how far the stick is pushed, as a percentage of the travel
// between the center and the end on that side.
int deflectionPercent(int value, int center, int low, int high) {
  long percent;
  if (value >= center) percent = (long)(value - center) * 100 / max(1, high - center);
  else percent = -(long)(center - value) * 100 / max(1, center - low);
  return constrain(percent, -100, 100);
}

// Deflection -> drive value: 0 inside the dead zone, then along the response
// curve (EXPO_PERCENT) up to 100.
int8_t driveValue(int deflection) {
  int magnitude = abs(deflection);
  if (magnitude <= DEADZONE_PERCENT) return 0;
  float x = (float)(magnitude - DEADZONE_PERCENT) / (FULL_SCALE_PERCENT - DEADZONE_PERCENT);
  x = min(x, 1.0f);
  float expo = EXPO_PERCENT / 100.0f;
  float curved = (1 - expo) * x + expo * x * x * x;  // Linear blended with cubic.
  int value = max(1, (int)lroundf(curved * DRIVE_MAX));  // Past the dead zone: never 0.
  return deflection < 0 ? -value : value;
}

int median3(int a, int b, int c) {
  if (a > b) { int temp = a; a = b; b = temp; }
  if (b > c) { int temp = b; b = c; c = temp; }
  if (a > b) b = a;
  return b;
}

void updateJoystick() {
  joystickX = median3(analogRead(JOYSTICK_X_PIN), analogRead(JOYSTICK_X_PIN),
                      analogRead(JOYSTICK_X_PIN));
  joystickY = median3(analogRead(JOYSTICK_Y_PIN), analogRead(JOYSTICK_Y_PIN),
                      analogRead(JOYSTICK_Y_PIN));

  // Stick forward lowers Y, stick right raises X.
  throttle = -driveValue(deflectionPercent(joystickY, centerY, stick.yMin, stick.yMax));
  steering = driveValue(deflectionPercent(joystickX, centerX, stick.xMin, stick.xMax)) *
             STEERING_MAX_PERCENT / 100;
}

bool insideMiddle(int value, int low, int high) {
  int margin = (long)(high - low) * CENTER_EDGE_MARGIN_PERCENT / 100;
  return value >= low + margin && value <= high - margin;
}

// One attempt: true (and sets centerX/centerY) if the stick is at rest.
bool tryCalibrateCenter() {
  long sumX = 0, sumY = 0;
  int loX = 4095, hiX = 0, loY = 4095, hiY = 0;
  for (int i = 0; i < CENTER_SAMPLES; i++) {
    int x = analogRead(JOYSTICK_X_PIN);
    int y = analogRead(JOYSTICK_Y_PIN);
    sumX += x;
    sumY += y;
    loX = min(loX, x); hiX = max(hiX, x);
    loY = min(loY, y); hiY = max(hiY, y);
    delay(5);
  }
  int x = sumX / CENTER_SAMPLES;
  int y = sumY / CENTER_SAMPLES;
  bool steady = hiX - loX <= CENTER_MAX_NOISE && hiY - loY <= CENTER_MAX_NOISE;
  bool centered = insideMiddle(x, stick.xMin, stick.xMax) &&
                  insideMiddle(y, stick.yMin, stick.yMax);
  if (!steady || !centered) {
    Serial.printf("Let go of the stick (X=%d Y=%d, noise %d/%d%s%s)\n", x, y,
                  hiX - loX, hiY - loY, steady ? "" : ", moving",
                  centered ? "" : ", not centered");
    return false;
  }
  centerX = x;
  centerY = y;
  return true;
}

unsigned long radioFailedAtMs = 0;

bool addPeer(const uint8_t *mac) {
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = RADIO_CHANNEL;
  peer.ifidx = WIFI_IF_STA;
  esp_err_t result = esp_now_add_peer(&peer);
  if (result != ESP_OK) {
    Serial.printf("ESP-NOW peer failed: %s\n", esp_err_to_name(result));
    return false;
  }
  peerCount++;
  return true;
}

// Starts ESP-NOW and adds both car controllers as peers. Returns false on any failure.
// Build with -DSIMULATE_RADIO_FAILURE to test the failure handling.
bool startRadio() {
#ifdef SIMULATE_RADIO_FAILURE
  return false;
#endif
  esp_err_t result = esp_now_init();
  if (result != ESP_OK) {
    Serial.printf("ESP-NOW init failed: %s\n", esp_err_to_name(result));
    return false;
  }
  esp_now_register_send_cb(onRadioSent);

  peerCount = 0;
  if (!addPeer(PRIMARY_RADIO_MAC)) return false;
  if (standbyConfigured()) {
    if (!addPeer(STANDBY_RADIO_MAC)) return false;
  } else {
    Serial.println("STANDBY_RADIO_MAC not set: sending to E1 only");
  }
  return true;
}

void setup() {
  Serial.begin(115200);
  // Give a serial monitor a moment to connect so the boot messages are seen.
  unsigned long serialWaitStart = millis();
  while (!Serial && millis() - serialWaitStart < STARTUP_SERIAL_WAIT_MS) delay(10);

  analogReadResolution(12);

  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_BASE);
  for (int i = 0; i < GAMEPAD_COUNT; i++) {
    if (memcmp(mac, GAMEPAD_MACS[i], 6) == 0) {
      stick = STICK_RANGES[i];
      gamepadName = i == 0 ? "G1" : "G2";
    }
  }
  Serial.printf("Gamepad %s (MAC %02x:%02x:%02x:%02x:%02x:%02x)%s\n", gamepadName, mac[0], mac[1],
                mac[2], mac[3], mac[4], mac[5],
                strcmp(gamepadName, "unknown") == 0
                    ? ": not in GAMEPAD_MACS, the car will ignore it"
                    : "");

  // Yellow until the stick is at rest. Nothing is sent before that, so the
  // car stays stopped.
  setLed(LED_LEVEL, LED_LEVEL * 2 / 3, 0);
  while (!tryCalibrateCenter()) delay(CENTER_RETRY_MS);
  Serial.printf("Stick center: X=%d Y=%d\n", centerX, centerY);

  WiFi.mode(WIFI_STA);
  WiFi.setChannel(RADIO_CHANNEL);
  esp_wifi_set_ps(WIFI_PS_NONE);

  for (int attempt = 1; attempt <= RADIO_START_ATTEMPTS && !radioReady; attempt++) {
    radioReady = startRadio();
    if (!radioReady) {
      Serial.printf("Radio start failed (attempt %d of %d)\n", attempt, RADIO_START_ATTEMPTS);
      esp_now_deinit();
      delay(RADIO_RETRY_DELAY_MS);
    }
  }
  if (!radioReady) {
    // loop() shows red and restarts the board after RADIO_FAILED_RESTART_MS.
    radioFailedAtMs = millis();
    Serial.printf("Radio failed; restarting in %lu s\n", RADIO_FAILED_RESTART_MS / 1000);
    return;
  }

  senderSession = esp_random();
  Serial.println("Handheld ready.");
}

void loop() {
  unsigned long now = millis();
  if (now - lastSampleMs >= SAMPLE_INTERVAL_MS) {
    lastSampleMs = now;
    updateJoystick();
  }
  updateStatusLed(now);
  if (!radioReady && now - radioFailedAtMs >= RADIO_FAILED_RESTART_MS) {
    Serial.println("Restarting to retry the radio");
    Serial.flush();
    ESP.restart();
  }
  // If the send callback never arrives, do not stay silent forever.
  if (pendingSends > 0 && now - lastSendMs >= SEND_CALLBACK_TIMEOUT_MS) pendingSends = 0;
  if (!radioReady || pendingSends > 0 || now - lastSendMs < SEND_INTERVAL_MS) {
    delay(1);
    return;
  }

  ControlPacket packet = {PACKET_MAGIC, PACKET_VERSION, throttle, steering, senderSession};

  pendingSends = peerCount;
  lastSendMs = now;
  // nullptr = send to every peer (E1 and, if configured, E2).
  esp_err_t result = esp_now_send(nullptr, reinterpret_cast<const uint8_t *>(&packet),
                                  sizeof(packet));
  if (result != ESP_OK) {
    pendingSends = 0;
    Serial.printf("Radio send error: %d\n", result);
  }

  bool e1 = primaryLinkOk(now);
  bool e2 = standbyLinkOk(now);
  static bool lastE1 = false, lastE2 = false;
  if (e1 != lastE1) Serial.println(e1 ? "E1 link OK" : "E1 link lost");
  if (e2 != lastE2) Serial.println(e2 ? "E2 link OK" : "E2 link lost");
  lastE1 = e1;
  lastE2 = e2;
  bool moving = throttle != 0 || steering != 0;
  if (moving != wasMoving || now - lastStatusMs >= STATUS_PRINT_MS) {
    Serial.printf("throttle=%d steering=%d  X=%d Y=%d  link=%s\n", throttle, steering, joystickX,
                  joystickY, e1 && e2 ? "E1+E2" : e1 ? "E1" : e2 ? "E2" : "lost");
    wasMoving = moving;
    lastStatusMs = now;
  }
  delay(1);
}
