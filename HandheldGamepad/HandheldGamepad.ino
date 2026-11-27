#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <RobotProtocol.h>  // Shared with RobotMain: channel, MACs, packet.

// VRX=GPIO0, VRY=GPIO1. Joystick power must be 3V3, never 5V: on 5V the stick
// outputs more than the ESP32's pins can take.
// Joystick SW (press the stick down) goes to GPIO10 and toggles the relay.
// Not GPIO8: that is the built-in RGB LED and a boot strapping pin.
// Not GPIO12/13: those are the built-in USB's data lines.
const uint8_t JOYSTICK_X_PIN = 0;
const uint8_t JOYSTICK_Y_PIN = 1;
const uint8_t BUTTON_PIN = 10;
// Every packet goes directly to both car controllers (PRIMARY_RADIO_MAC and
// STANDBY_RADIO_MAC in RobotProtocol.h), so either can drive if the other
// fails. Each controller's radio confirms its copy, and the send callback
// tells us which ones are receiving. A link counts as lost if no packet was
// confirmed for this long (one is sent every 30 ms).
const unsigned long LINK_TIMEOUT_MS = 300;
const unsigned long NO_LINK_BLINK_MS = 250;
// Readings at the ends of each axis, measured with JoystickCalibration
// (joystick powered from 3V3). The two sides of an axis don't have exactly
// the same travel, so thresholds are a percentage of the travel on the side
// the stick is pushed to. The center is measured at every boot.
const int JOYSTICK_X_MIN = 0;
const int JOYSTICK_X_MAX = 3303;
const int JOYSTICK_Y_MIN = 0;
const int JOYSTICK_Y_MAX = 3307;
const int MOVE_PERCENT = 45;     // Start moving at 45 % of the travel.
const int RELEASE_PERCENT = 25;  // Keep moving until the stick is back under 25 %.
// Boot calibration is only accepted when the stick is at rest: the readings
// must be steady, and their average must lie in the middle part of each axis
// (not pushed). Otherwise it retries, and the radio stays off until then.
const int CENTER_SAMPLES = 20;
const int CENTER_MAX_NOISE = 100;       // Max - min of the samples; at rest ~20-45.
const int CENTER_EDGE_MARGIN_PERCENT = 30;  // Center must be >30 % away from both ends.
const unsigned long STARTUP_SERIAL_WAIT_MS = 1500;
// If ESP-NOW won't start, retry a few times, then restart the board.
const int RADIO_START_ATTEMPTS = 3;
const unsigned long RADIO_RETRY_DELAY_MS = 500;
const unsigned long RADIO_FAILED_RESTART_MS = 5000;  // Red LED this long, then restart.
const unsigned long SAMPLE_INTERVAL_MS = 10;
const uint8_t REQUIRED_SAMPLES = 4; // About 40 ms of the same direction.
const unsigned long SEND_INTERVAL_MS = 30;
const unsigned long BUTTON_DEBOUNCE_MS = 25;
const unsigned long SEND_CALLBACK_TIMEOUT_MS = 100;  // Resend if no send callback.

bool radioReady = false;
volatile uint8_t pendingSends = 0;  // Send confirmations still expected.
uint8_t peerCount = 0;
// Last packet each controller confirmed (written by the radio callback).
volatile unsigned long lastDeliveredPrimaryMs = 0;
volatile unsigned long lastDeliveredStandbyMs = 0;
int centerX = 2048;
int centerY = 2048;
uint8_t relayPressCount = 0;
uint32_t senderSession = 0;
bool lastButtonReading = false;
bool buttonPressed = false;
unsigned long lastButtonChangeMs = 0;
unsigned long lastSendMs = 0;
unsigned long lastStatusMs = 0;
unsigned long lastRelayPressMs = 0;
const unsigned long RELAY_FLASH_MS = 150;

uint8_t lastCommand = 255;
uint8_t stableCommand = CMD_STOP;
uint8_t candidateCommand = CMD_STOP;
uint8_t candidateSamples = 0;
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

// Red = radio failed, white flash = relay button, cyan = sending a drive
// command, green = ready with the stick centered.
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

// Red = radio failed, white flash = relay button, blinking yellow = the car
// isn't receiving, cyan = car receiving a drive command, green = car
// receiving, stick centered.
void updateStatusLed(unsigned long now) {
  if (!radioReady) setLed(LED_LEVEL, 0, 0);
  else if (lastRelayPressMs != 0 && now - lastRelayPressMs < RELAY_FLASH_MS)
    setLed(LED_LEVEL, LED_LEVEL, LED_LEVEL);
  else if (!carLinkOk(now)) {
    bool on = (now / NO_LINK_BLINK_MS) % 2 == 0;
    setLed(on ? LED_LEVEL : 0, on ? LED_LEVEL * 2 / 3 : 0, 0);
  }
  else if (stableCommand != CMD_STOP) setLed(0, LED_LEVEL, LED_LEVEL);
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

void readButton(unsigned long now) {
  bool reading = digitalRead(BUTTON_PIN) == LOW;
  if (reading != lastButtonReading) lastButtonChangeMs = now;
  if (now - lastButtonChangeMs >= BUTTON_DEBOUNCE_MS && reading != buttonPressed) {
    buttonPressed = reading;
    if (buttonPressed) {
      relayPressCount++;  // One count per press, not while button is held.
      lastRelayPressMs = now;
      Serial.println("Relay button pressed");
    }
  }
  lastButtonReading = reading;
}

// -100..100: how far the stick is pushed, as a percentage of the travel
// between the center and the end on that side.
int deflectionPercent(int value, int center, int low, int high) {
  long percent;
  if (value >= center) percent = (long)(value - center) * 100 / max(1, high - center);
  else percent = -(long)(center - value) * 100 / max(1, center - low);
  return constrain(percent, -100, 100);
}

// Returns a Command (RobotProtocol.h) for the stick position.
uint8_t getCommand(int x, int y, int thresholdPercent) {
  int dx = deflectionPercent(x, centerX, JOYSTICK_X_MIN, JOYSTICK_X_MAX);
  int dy = deflectionPercent(y, centerY, JOYSTICK_Y_MIN, JOYSTICK_Y_MAX);
  if (dy < -thresholdPercent) return CMD_FORWARD;
  if (dy > thresholdPercent) return CMD_BACKWARD;
  if (dx < -thresholdPercent) return CMD_LEFT;
  if (dx > thresholdPercent) return CMD_RIGHT;
  return CMD_STOP;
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

  uint8_t reading = getCommand(joystickX, joystickY, MOVE_PERCENT);
  if (stableCommand != CMD_STOP && reading == CMD_STOP &&
      getCommand(joystickX, joystickY, RELEASE_PERCENT) == stableCommand) {
    reading = stableCommand;
  }

  if (reading == stableCommand) {
    candidateSamples = 0;
  } else if (reading == CMD_STOP) {
    stableCommand = CMD_STOP;  // Stop immediately when stick returns to center.
    candidateSamples = 0;
  } else {
    stableCommand = CMD_STOP;  // Stop before changing to another direction.
    if (reading == candidateCommand) candidateSamples++;
    else {
      candidateCommand = reading;
      candidateSamples = 1;
    }
    if (candidateSamples >= REQUIRED_SAMPLES) {
      stableCommand = reading;
      candidateSamples = 0;
    }
  }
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
  bool centered = insideMiddle(x, JOYSTICK_X_MIN, JOYSTICK_X_MAX) &&
                  insideMiddle(y, JOYSTICK_Y_MIN, JOYSTICK_Y_MAX);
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

  pinMode(BUTTON_PIN, INPUT_PULLUP);
  analogReadResolution(12);

  // Yellow until the stick is at rest. Nothing is sent before that, so the
  // car stays stopped.
  setLed(LED_LEVEL, LED_LEVEL * 2 / 3, 0);
  while (!tryCalibrateCenter()) delay(900);  // About one message per second.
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
  readButton(now);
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

  uint8_t command = stableCommand;
  ControlPacket packet = {PACKET_MAGIC, PACKET_VERSION, command, relayPressCount, senderSession};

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
  if (command != lastCommand || now - lastStatusMs >= 2000) {
    Serial.printf("%s  X=%d Y=%d  link=%s\n", commandName(command), joystickX, joystickY,
                  e1 && e2 ? "E1+E2" : e1 ? "E1" : e2 ? "E2" : "lost");
    lastCommand = command;
    lastStatusMs = now;
  }
  delay(1);
}
