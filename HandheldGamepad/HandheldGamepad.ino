#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>

// VRX=GPIO0, VRY=GPIO1. Joystick power must be 3V3, never 5V: on 5V the stick
// outputs more than the ESP32's pins can take.
// Joystick SW (press the stick down) goes to GPIO10 and toggles the relay.
// Not GPIO8: that is the built-in RGB LED and a boot strapping pin.
// Not GPIO12/13: those are the built-in USB's data lines.
const uint8_t JOYSTICK_X_PIN = 0;
const uint8_t JOYSTICK_Y_PIN = 1;
const uint8_t BUTTON_PIN = 10;
const uint8_t RADIO_CHANNEL = 6;  // Same as RobotMain.
const uint8_t BROADCAST_ADDRESS[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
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
const unsigned long SAMPLE_INTERVAL_MS = 10;
const uint8_t REQUIRED_SAMPLES = 4; // About 40 ms of the same direction.
const unsigned long SEND_INTERVAL_MS = 30;
const unsigned long BUTTON_DEBOUNCE_MS = 25;
const unsigned long SEND_CALLBACK_TIMEOUT_MS = 100;  // Resend if no send callback.

struct ControlPacket {
  uint8_t magic;
  uint8_t version;
  uint8_t command;
  uint8_t relayPressCount;
  uint32_t senderSession;
};

bool radioReady = false;
volatile bool sendReady = true;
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
uint8_t stableCommand = 0;
uint8_t candidateCommand = 0;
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
void updateStatusLed(unsigned long now) {
  if (!radioReady) setLed(LED_LEVEL, 0, 0);
  else if (lastRelayPressMs != 0 && now - lastRelayPressMs < RELAY_FLASH_MS)
    setLed(LED_LEVEL, LED_LEVEL, LED_LEVEL);
  else if (stableCommand != 0) setLed(0, LED_LEVEL, LED_LEVEL);
  else setLed(0, LED_LEVEL, 0);
}

void onRadioSent(const esp_now_send_info_t *info, esp_now_send_status_t status) {
  sendReady = true;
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

// 0=stop, 1=forward, 2=backward, 3=left, 4=right.
// -100..100: how far the stick is pushed, as a percentage of the travel
// between the center and the end on that side.
int deflectionPercent(int value, int center, int low, int high) {
  long percent;
  if (value >= center) percent = (long)(value - center) * 100 / max(1, high - center);
  else percent = -(long)(center - value) * 100 / max(1, center - low);
  return constrain(percent, -100, 100);
}

uint8_t getCommand(int x, int y, int thresholdPercent) {
  int dx = deflectionPercent(x, centerX, JOYSTICK_X_MIN, JOYSTICK_X_MAX);
  int dy = deflectionPercent(y, centerY, JOYSTICK_Y_MIN, JOYSTICK_Y_MAX);
  if (dy < -thresholdPercent) return 1;
  if (dy > thresholdPercent) return 2;
  if (dx < -thresholdPercent) return 3;
  if (dx > thresholdPercent) return 4;
  return 0;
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
  if (stableCommand != 0 && reading == 0 &&
      getCommand(joystickX, joystickY, RELEASE_PERCENT) == stableCommand) {
    reading = stableCommand;
  }

  if (reading == stableCommand) {
    candidateSamples = 0;
  } else if (reading == 0) {
    stableCommand = 0;  // Stop immediately when stick returns to center.
    candidateSamples = 0;
  } else {
    stableCommand = 0;  // Stop before changing to another direction.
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

const char *commandName(uint8_t command) {
  if (command == 1) return "FORWARD";
  if (command == 2) return "BACKWARD";
  if (command == 3) return "LEFT";
  if (command == 4) return "RIGHT";
  return "STOP";
}

void setup() {
  Serial.begin(115200);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  analogReadResolution(12);

  // Keep the stick centered while the controller starts.
  long sumX = 0;
  long sumY = 0;
  for (int i = 0; i < 20; i++) {
    sumX += analogRead(JOYSTICK_X_PIN);
    sumY += analogRead(JOYSTICK_Y_PIN);
    delay(5);
  }
  centerX = sumX / 20;
  centerY = sumY / 20;
  Serial.printf("Stick center: X=%d Y=%d\n", centerX, centerY);

  WiFi.mode(WIFI_STA);
  WiFi.setChannel(RADIO_CHANNEL);
  esp_wifi_set_ps(WIFI_PS_NONE);
  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW start failed");
    return;
  }
  esp_now_register_send_cb(onRadioSent);

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, BROADCAST_ADDRESS, 6);
  peer.channel = RADIO_CHANNEL;
  peer.ifidx = WIFI_IF_STA;
  if (esp_now_add_peer(&peer) != ESP_OK) {
    Serial.println("ESP-NOW peer failed");
    return;
  }

  senderSession = esp_random();
  radioReady = true;
  Serial.println("Handheld ready. Button toggles relay.");
}

void loop() {
  unsigned long now = millis();
  readButton(now);
  if (now - lastSampleMs >= SAMPLE_INTERVAL_MS) {
    lastSampleMs = now;
    updateJoystick();
  }
  updateStatusLed(now);
  // If the send callback never arrives, do not stay silent forever.
  if (!sendReady && now - lastSendMs >= SEND_CALLBACK_TIMEOUT_MS) sendReady = true;
  if (!radioReady || !sendReady || now - lastSendMs < SEND_INTERVAL_MS) {
    delay(1);
    return;
  }

  uint8_t command = stableCommand;
  ControlPacket packet = {0xA5, 2, command, relayPressCount, senderSession};

  sendReady = false;
  lastSendMs = now;
  esp_err_t result = esp_now_send(BROADCAST_ADDRESS,
                                  reinterpret_cast<const uint8_t *>(&packet),
                                  sizeof(packet));
  if (result != ESP_OK) {
    sendReady = true;
    Serial.printf("Radio send error: %d\n", result);
  }

  if (command != lastCommand || now - lastStatusMs >= 2000) {
    Serial.printf("%s  X=%d Y=%d\n", commandName(command), joystickX, joystickY);
    lastCommand = command;
    lastStatusMs = now;
  }
  delay(1);
}
