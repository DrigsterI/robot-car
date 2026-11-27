// JoystickCalibration: flash this to the handheld (G1) instead of
// HandheldGamepad to measure the joystick and get suggested settings.
//
// Open the serial monitor at 115200 baud and follow the prompts.
// Press the board's BOOT button (GPIO9) to confirm each step. The joystick's
// own button is not used: pressing it would move the stick.
// Don't hold BOOT while the board resets, or it starts in flashing mode.
//
// Steps: 1. center (let go)          2. range (circle the stick)
//        3. hold forward             4. hold right       -> results
//
// Afterwards, flash HandheldGamepad again and copy the suggested values into it.

// Same wiring as HandheldGamepad.
const uint8_t JOYSTICK_X_PIN = 0;
const uint8_t JOYSTICK_Y_PIN = 1;
const uint8_t BOOT_BUTTON_PIN = 9;  // Built-in BOOT button on the ESP32-C6 board.

// The values HandheldGamepad currently uses, for comparison.
const int CURRENT_MOVE_PERCENT = 45;
const int CURRENT_RELEASE_PERCENT = 25;

const int CENTER_SAMPLES = 200;        // Over about 1 s.
const int DIRECTION_SAMPLES = 40;      // Over about 0.2 s.
const int MAX_CENTER_NOISE = 150;      // Max - min while released; above = stick moved.
const int MIN_DIRECTION_TRAVEL = 600;  // A push must move at least this far from center.
const int SUGGESTED_MOVE_PERCENT = 45;     // Of the travel from center to the end.
const int SUGGESTED_RELEASE_PERCENT = 25;
const unsigned long RANGE_PRINT_MS = 1000;
const unsigned long BUTTON_DEBOUNCE_MS = 25;

enum Step { CENTER, RANGE, FORWARD, RIGHT, DONE };
Step step = CENTER;

int centerX = 0, centerY = 0, noiseX = 0, noiseY = 0;
int minX = 4095, maxX = 0, minY = 4095, maxY = 0;
int forwardDx = 0, forwardDy = 0, rightDx = 0, rightDy = 0;

bool lastButtonReading = false;
bool buttonPressed = false;
unsigned long lastButtonChangeMs = 0;
unsigned long lastRangePrintMs = 0;

// True once per press of BOOT (debounced).
bool bootClicked() {
  unsigned long now = millis();
  bool reading = digitalRead(BOOT_BUTTON_PIN) == LOW;
  if (reading != lastButtonReading) lastButtonChangeMs = now;
  lastButtonReading = reading;
  if (now - lastButtonChangeMs >= BUTTON_DEBOUNCE_MS && reading != buttonPressed) {
    buttonPressed = reading;
    return buttonPressed;
  }
  return false;
}

void readStick(int &x, int &y) {
  x = analogRead(JOYSTICK_X_PIN);
  y = analogRead(JOYSTICK_Y_PIN);
}

void startStep(Step next) {
  step = next;
  Serial.println();
  switch (step) {
    case CENTER:
      Serial.println("STEP 1/4: Let go of the stick, then press BOOT.");
      break;
    case RANGE:
      minX = maxX = centerX;
      minY = maxY = centerY;
      lastRangePrintMs = millis();
      Serial.println("STEP 2/4: Recording. Slowly move the stick around its edge 3 times,");
      Serial.println("          then press BOOT.");
      break;
    case FORWARD:
      Serial.println("STEP 3/4: Push the stick fully FORWARD (towards the front of the car),");
      Serial.println("          hold it and press BOOT.");
      break;
    case RIGHT:
      Serial.println("STEP 4/4: Push the stick fully RIGHT, hold it and press BOOT.");
      break;
    case DONE:
      break;
  }
}

// Returns false (and explains why) if the stick was not steady.
bool measureCenter() {
  long sumX = 0, sumY = 0;
  int loX = 4095, hiX = 0, loY = 4095, hiY = 0;
  for (int i = 0; i < CENTER_SAMPLES; i++) {
    int x, y;
    readStick(x, y);
    sumX += x;
    sumY += y;
    loX = min(loX, x); hiX = max(hiX, x);
    loY = min(loY, y); hiY = max(hiY, y);
    delay(5);
  }
  centerX = sumX / CENTER_SAMPLES;
  centerY = sumY / CENTER_SAMPLES;
  noiseX = hiX - loX;
  noiseY = hiY - loY;
  Serial.printf("Center: X=%d Y=%d  (noise: X=%d Y=%d)\n", centerX, centerY, noiseX, noiseY);
  if (noiseX > MAX_CENTER_NOISE || noiseY > MAX_CENTER_NOISE) {
    Serial.println("Readings were not steady - the stick probably moved. Try again.");
    return false;
  }
  return true;
}

bool reachedFullRange() {
  return centerX - minX >= MIN_DIRECTION_TRAVEL && maxX - centerX >= MIN_DIRECTION_TRAVEL &&
         centerY - minY >= MIN_DIRECTION_TRAVEL && maxY - centerY >= MIN_DIRECTION_TRAVEL;
}

// Measures the held direction. Returns false if the stick barely moved.
bool measureDirection(int &dx, int &dy) {
  long sumX = 0, sumY = 0;
  for (int i = 0; i < DIRECTION_SAMPLES; i++) {
    int x, y;
    readStick(x, y);
    sumX += x;
    sumY += y;
    delay(5);
  }
  dx = sumX / DIRECTION_SAMPLES - centerX;
  dy = sumY / DIRECTION_SAMPLES - centerY;
  Serial.printf("Offset from center: X=%+d Y=%+d\n", dx, dy);
  if (max(abs(dx), abs(dy)) < MIN_DIRECTION_TRAVEL) {
    Serial.println("The stick barely moved - push it all the way and try again.");
    return false;
  }
  return true;
}

// Describes a direction as e.g. "Y decreasing".
const char *describe(int dx, int dy) {
  if (abs(dy) >= abs(dx)) return dy < 0 ? "Y decreasing" : "Y increasing";
  return dx < 0 ? "X decreasing" : "X increasing";
}

void printResults() {
  int travelLowX = centerX - minX, travelHighX = maxX - centerX;
  int travelLowY = centerY - minY, travelHighY = maxY - centerY;
  int shortest = min(min(travelLowX, travelHighX), min(travelLowY, travelHighY));
  int noise = max(noiseX, noiseY);

  // The release threshold must stay well above the noise at rest.
  int noisePercent = (noise * 3 * 100 + shortest - 1) / shortest;
  int release = max(SUGGESTED_RELEASE_PERCENT, noisePercent);
  int move = max(SUGGESTED_MOVE_PERCENT, release + 15);

  Serial.println();
  Serial.println("================ RESULTS ================");
  Serial.printf("Center:        X=%d Y=%d (HandheldGamepad measures this itself at boot)\n",
                centerX, centerY);
  Serial.printf("Noise at rest: X=%d Y=%d\n", noiseX, noiseY);
  Serial.printf("Range:         X=%d..%d  Y=%d..%d\n", minX, maxX, minY, maxY);
  Serial.printf("Travel from center: X-%d X+%d  Y-%d Y+%d\n",
                travelLowX, travelHighX, travelLowY, travelHighY);
  if (maxX >= 4090 || minX <= 5 || maxY >= 4090 || minY <= 5) {
    Serial.println("Note: an axis reaches the ADC limit (0 or 4095), so the last part of the");
    Serial.println("stick's movement there reads the same. That's fine for driving.");
  }

  Serial.println();
  const char *forward = describe(forwardDx, forwardDy);
  const char *right = describe(rightDx, rightDy);
  Serial.printf("Forward is:    %s\n", forward);
  Serial.printf("Right is:      %s\n", right);
  bool forwardOk = strcmp(forward, "Y decreasing") == 0;
  bool rightOk = strcmp(right, "X increasing") == 0;
  if (forwardOk && rightOk) {
    Serial.println("Orientation matches HandheldGamepad (forward = Y decreasing, right = X increasing).");
  } else {
    Serial.println("Orientation does NOT match HandheldGamepad, which expects");
    Serial.println("forward = Y decreasing and right = X increasing.");
    if (abs(forwardDx) > abs(forwardDy)) {
      Serial.println("- The axes are swapped: exchange JOYSTICK_X_PIN and JOYSTICK_Y_PIN.");
    } else {
      if (!forwardOk) Serial.println("- Forward/backward is inverted: swap commands 1 and 2 in getCommand().");
      if (!rightOk) Serial.println("- Left/right is inverted: swap commands 3 and 4 in getCommand().");
    }
  }

  Serial.println();
  Serial.printf("Current settings: MOVE_PERCENT=%d RELEASE_PERCENT=%d\n",
                CURRENT_MOVE_PERCENT, CURRENT_RELEASE_PERCENT);
  Serial.println("Suggested for HandheldGamepad.ino:");
  Serial.printf("  const int JOYSTICK_X_MIN = %d;\n", minX);
  Serial.printf("  const int JOYSTICK_X_MAX = %d;\n", maxX);
  Serial.printf("  const int JOYSTICK_Y_MIN = %d;\n", minY);
  Serial.printf("  const int JOYSTICK_Y_MAX = %d;\n", maxY);
  Serial.printf("  const int MOVE_PERCENT = %d;\n", move);
  Serial.printf("  const int RELEASE_PERCENT = %d;\n", release);
  Serial.println("=========================================");
  Serial.println();
  Serial.println("Press BOOT to calibrate again.");
}

void setup() {
  Serial.begin(115200);
  // Give the serial monitor time to connect so the first prompt is not lost.
  unsigned long start = millis();
  while (!Serial && millis() - start < 3000) delay(10);

  pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);
  analogReadResolution(12);

  Serial.println();
  Serial.println("=== Joystick calibration ===");
  Serial.println("Press the board's BOOT button to confirm each step.");
  startStep(CENTER);
}

void loop() {
  bool clicked = bootClicked();

  switch (step) {
    case CENTER:
      if (clicked) startStep(measureCenter() ? RANGE : CENTER);
      break;

    case RANGE: {
      int x, y;
      readStick(x, y);
      minX = min(minX, x); maxX = max(maxX, x);
      minY = min(minY, y); maxY = max(maxY, y);
      if (clicked) {
        Serial.printf("Range: X=%d..%d Y=%d..%d\n", minX, maxX, minY, maxY);
        if (reachedFullRange()) {
          startStep(FORWARD);
        } else {
          Serial.println("The stick didn't reach its edge in every direction. Try again.");
          startStep(RANGE);
        }
      } else if (millis() - lastRangePrintMs >= RANGE_PRINT_MS) {
        lastRangePrintMs = millis();
        Serial.printf("  recording: X=%4d..%4d Y=%4d..%4d\n", minX, maxX, minY, maxY);
      }
      break;
    }

    case FORWARD:
      if (clicked) startStep(measureDirection(forwardDx, forwardDy) ? RIGHT : FORWARD);
      break;

    case RIGHT:
      if (clicked) {
        if (!measureDirection(rightDx, rightDy)) {
          startStep(RIGHT);
        } else if (strcmp(describe(rightDx, rightDy), describe(forwardDx, forwardDy)) == 0) {
          Serial.println("That is the same direction as forward - push the stick RIGHT.");
          startStep(RIGHT);
        } else {
          step = DONE;
          printResults();
        }
      }
      break;

    case DONE:
      if (clicked) startStep(CENTER);
      break;
  }
  delay(2);
}
