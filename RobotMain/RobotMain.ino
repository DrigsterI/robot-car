#include <WiFi.h>
#include <WebServer.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

const char *WIFI_NAME = "Robot-Car";
const char *WIFI_PASSWORD = "robotcar123";
const uint8_t RADIO_CHANNEL = 6;  // Must match the handheld ESP.
// Only packets from this gamepad (G1) are accepted. To use another gamepad,
// put its MAC here: the car logs the MAC of every rejected sender.
const uint8_t GAMEPAD_MAC[6] = {0x20, 0x6e, 0xf1, 0x09, 0xb1, 0xb4};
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
void updateStatusLed() {
  unsigned long now = millis();
  if (radioFailed || driveTaskFailed) setLed(LED_LEVEL, 0, 0);
  else if (lastSafetyStopMs != 0 && now - lastSafetyStopMs < SAFETY_STOP_LED_MS)
    setLed(LED_LEVEL, 0, LED_LEVEL);
  else if (webActive) setLed(0, 0, LED_LEVEL);
  else if (remoteActive) setLed(0, LED_LEVEL, 0);
  else setLed(LED_LEVEL, LED_LEVEL * 2 / 3, 0);
}

struct ControlPacket {
  uint8_t magic;
  uint8_t version;
  uint8_t command;
  uint8_t relayPressCount;
  uint32_t senderSession;
};

struct RemotePacket {
  ControlPacket control;
  unsigned long receivedAtMs;
};
QueueHandle_t remoteQueue;

// Sent by HandheldGamepad. 0=stop, 1=forward, 2=backward, 3=left, 4=right.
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
  if (packet.control.magic != 0xA5 || packet.control.version != 2 ||
      packet.control.command > 4) return;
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
uint8_t requestedCommand = 0;  // 0=stop, 1=forward, 2=backward, 3=left, 4=right.
unsigned long requestedAtMs = 0;
volatile uint32_t safetyStopCount = 0;  // Incremented by driveTask, logged by loop.
volatile uint8_t appliedCommand = 0;     // What the motors are doing now (driveTask).

const char *commandName(uint8_t command) {
  if (command == 1) return "forward";
  if (command == 2) return "backward";
  if (command == 3) return "left";
  if (command == 4) return "right";
  return "stop";
}

void requestDrive(uint8_t command) {
  unsigned long now = millis();
  portENTER_CRITICAL(&driveLock);
  requestedCommand = command;
  requestedAtMs = now;
  portEXIT_CRITICAL(&driveLock);
}

void stopRobot() {
  requestDrive(0);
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
  if (command == 1) { right = 1; left = 1; }         // forward
  else if (command == 2) { right = -1; left = -1; }  // backward
  else if (command == 3) { right = 1; left = -1; }   // turn left on the spot
  else if (command == 4) { right = -1; left = 1; }   // turn right on the spot
  setMotor(RIGHT_AIN1, RIGHT_AIN2, right * RIGHT_MOTOR_DIRECTION);
  setMotor(LEFT_BIN1, LEFT_BIN2, left * LEFT_MOTOR_DIRECTION);
}

void driveTask(void *) {
  uint8_t current = 0;
  unsigned long stoppedAtMs = 0;
  for (;;) {
    portENTER_CRITICAL(&driveLock);
    uint8_t command = requestedCommand;
    unsigned long requestedAt = requestedAtMs;
    portEXIT_CRITICAL(&driveLock);

    if (command != 0 && millis() - requestedAt > MOTOR_TIMEOUT_MS) {
      if (current != 0) safetyStopCount = safetyStopCount + 1;
      command = 0;
    }
    unsigned long now = millis();
    if (command != current) {
      if (current != 0) {
        // Stopping, or changing direction: stop first. A new direction is
        // applied on a later tick, once the pause has passed.
        writeMotors(0);
        current = 0;
        appliedCommand = 0;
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
  // static: keeps the page in flash instead of copying ~4.7 KB onto the stack.
  static const char page[] PROGMEM = R"HTML(
<!doctype html>
<html>
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>Robot car</title>
  <style>
    * { box-sizing: border-box; }
    body {
      margin: 0;
      min-height: 100vh;
      display: grid;
      place-items: center;
      background: #0f172a;
      color: #e2e8f0;
      font-family: Arial, sans-serif;
    }
    main {
      width: min(92vw, 410px);
      padding: 24px;
      text-align: center;
      background: #1e293b;
      border-radius: 20px;
      box-shadow: 0 18px 45px #020617;
    }
    h1 { margin: 0 0 6px; font-size: 28px; }
    .sub { margin: 0 0 20px; color: #94a3b8; }
    .pad {
      display: grid;
      grid-template-columns: repeat(3, 1fr);
      gap: 12px;
    }
    .move, #stop {
      min-height: 84px;
      border: 0;
      border-radius: 16px;
      color: white;
      font-size: 31px;
      font-weight: bold;
      cursor: pointer;
      touch-action: none;
    }
    .move { background: #2563eb; box-shadow: 0 4px #1d4ed8; }
    #stop { background: #dc2626; font-size: 17px; box-shadow: 0 4px #991b1b; }
    .move:active, #stop:active { transform: translateY(3px); box-shadow: 0 1px currentColor; }
    .empty { visibility: hidden; }
    .key { margin-left: 5px; font-size: 12px; color: #bfdbfe; }
    .relay { margin-top: 18px; display: flex; gap: 10px; }
    .relay button { flex: 1; min-height: 46px; border: 0; border-radius: 12px; color: white; font-weight: bold; cursor: pointer; }
    #relay-on { background: #16a34a; }
    #relay-off { background: #475569; }
    .help { margin: 20px 0 0; font-size: 14px; color: #cbd5e1; }
    .status { display: flex; flex-wrap: wrap; gap: 6px; justify-content: center; margin: 0 0 18px; }
    .pill { padding: 5px 10px; border-radius: 999px; background: #334155; color: #cbd5e1; font-size: 13px; }
    .pill.ok { background: #14532d; color: #bbf7d0; }
    .pill.bad { background: #7f1d1d; color: #fecaca; }
    .pill.on { background: #166534; color: #dcfce7; }
    body.offline .pad, body.offline .relay { opacity: 0.4; }
  </style>
</head>
<body>
  <main>
    <h1>Robot car</h1>
    <p class="sub">Hold button to move</p>
    <div class="status" aria-live="polite">
      <span id="st-conn" class="pill">Connecting&hellip;</span>
      <span id="st-control" class="pill">Control: &ndash;</span>
      <span id="st-motors" class="pill">Motors: &ndash;</span>
      <span id="st-gamepad" class="pill">Gamepad: &ndash;</span>
      <span id="st-relay" class="pill">Relay: &ndash;</span>
    </div>
    <div class="pad">
      <div class="empty"></div>
      <button class="move" data-command="forward" aria-label="Forward">&uarr;<span class="key">W</span></button>
      <div class="empty"></div>
      <button class="move" data-command="left" aria-label="Turn left">&larr;<span class="key">A</span></button>
      <button id="stop" type="button">STOP</button>
      <button class="move" data-command="right" aria-label="Turn right">&rarr;<span class="key">D</span></button>
      <div class="empty"></div>
      <button class="move" data-command="backward" aria-label="Backward">&darr;<span class="key">S</span></button>
      <div class="empty"></div>
    </div>
    <div class="relay">
      <button id="relay-on" type="button">RELAY ON</button>
      <button id="relay-off" type="button">RELAY OFF</button>
    </div>
    <p class="help">Release button to stop. Space also stops.</p>
  </main>
  <script>
    let activeCommand = null;
    let repeatTimer = null;
    // sid + seq let the car ignore requests that arrive out of order.
    const sid = Math.random().toString(36).slice(2, 10);
    let seq = 0;
    const send = command =>
      fetch('/' + command + '?sid=' + sid + '&seq=' + (++seq), { cache: 'no-store' }).catch(() => {});

    function start(command) {
      if (activeCommand === command) return;
      activeCommand = command;
      clearInterval(repeatTimer);
      send(command);
      repeatTimer = setInterval(() => send(command), 150);
    }

    function stop() {
      activeCommand = null;
      clearInterval(repeatTimer);
      repeatTimer = null;
      send('stop');
    }

    document.querySelectorAll('[data-command]').forEach(button => {
      button.addEventListener('pointerdown', event => {
        event.preventDefault();
        if (button.setPointerCapture) button.setPointerCapture(event.pointerId);
        start(button.dataset.command);
      });
      button.addEventListener('pointerup', stop);
      button.addEventListener('pointercancel', stop);
      button.addEventListener('lostpointercapture', stop);
      button.addEventListener('contextmenu', event => event.preventDefault());
    });

    document.getElementById('stop').addEventListener('pointerdown', event => {
      event.preventDefault();
      stop();
    });

    document.getElementById('relay-on').addEventListener('click', () => send('relay-on'));
    document.getElementById('relay-off').addEventListener('click', () => send('relay-off'));

    const keys = { KeyW: 'forward', KeyA: 'left', KeyS: 'backward', KeyD: 'right' };
    window.addEventListener('keydown', event => {
      if (event.code === 'Space') {
        event.preventDefault();
        stop();
        return;
      }
      const command = keys[event.code];
      if (!command) return;
      event.preventDefault();
      start(command);
    });
    window.addEventListener('keyup', event => {
      const command = keys[event.code];
      if (command && activeCommand === command) {
        event.preventDefault();
        stop();
      }
    });
    window.addEventListener('blur', stop);

    // Status bar: poll /status; show "Disconnected" if no answer for 1.5 s.
    const el = id => document.getElementById(id);
    let lastStatusOkMs = 0;

    async function pollStatus() {
      const abort = new AbortController();
      const timer = setTimeout(() => abort.abort(), 1000);
      try {
        const response = await fetch('/status', { cache: 'no-store', signal: abort.signal });
        const s = await response.json();
        lastStatusOkMs = Date.now();
        el('st-control').textContent = 'Control: ' + s.control;
        el('st-motors').textContent = 'Motors: ' + s.motors;
        el('st-gamepad').textContent = 'Gamepad: ' + (s.gamepad ? 'connected' : 'none');
        el('st-relay').textContent = 'Relay: ' + (s.relay ? 'ON' : 'OFF');
        el('st-relay').classList.toggle('on', s.relay);
      } catch (error) {
        // Timed out or failed; the connection check below handles it.
      }
      clearTimeout(timer);
      setTimeout(pollStatus, 500);
    }

    function updateConnection() {
      const online = Date.now() - lastStatusOkMs < 1500;
      el('st-conn').textContent = online ? 'Connected' : 'Disconnected';
      el('st-conn').className = 'pill ' + (online ? 'ok' : 'bad');
      document.body.classList.toggle('offline', !online);
    }

    pollStatus();
    setInterval(updateConnection, 500);
  </script>
</body>
</html>
)HTML";

  server.send_P(200, "text/html; charset=utf-8", page);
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
  Serial.printf("STATUS control=%s motors=%s relay=%s gamepad=%s safetyStops=%lu rejected=%lu uptime=%lus\n",
                controlSource(), commandName(appliedCommand), relayIsOn ? "on" : "off",
                remoteActive ? "connected" : "none", (unsigned long)safetyStopCount,
                (unsigned long)rejectedPacketCount, millis() / 1000);
}

// JSON for the web page's status bar. Same fields as the serial status line.
void handleStatus() {
  char json[220];
  snprintf(json, sizeof(json),
           "{\"control\":\"%s\",\"motors\":\"%s\",\"relay\":%s,\"gamepad\":%s,"
           "\"safetyStops\":%lu,\"rejected\":%lu,\"uptime\":%lu}",
           controlSource(), commandName(appliedCommand), relayIsOn ? "true" : "false",
           remoteActive ? "true" : "false", (unsigned long)safetyStopCount,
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
  writeMotors(0);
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
  } else {
    Serial.println("Handheld receiver failed to start");
    radioFailed = true;
  }

  server.on("/", handleRoot);
  server.on("/status", handleStatus);
  server.on("/forward", []() { webMove(1); });
  server.on("/backward", []() { webMove(2); });
  server.on("/left", []() { webMove(3); });
  server.on("/right", []() { webMove(4); });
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

  // The gamepad sends to this address (its CAR_MAC must match).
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

  updateStatusLed();
  printStatus();
  server.handleClient();
  delay(1);
}
