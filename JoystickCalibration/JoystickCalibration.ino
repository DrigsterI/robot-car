// JoystickCalibration: flash this to the handheld (G1) instead of
// HandheldGamepad to measure the joystick and get suggested settings.
//
// Open the serial monitor at 115200 baud and follow the prompts.
// The relay button (GPIO2) moves to the next step, so nothing has to be typed.
//
// Steps: 1. center (stick released)  2. full range (circle the stick)
//        3. push forward             4. push right       -> results
//
// Afterwards, flash HandheldGamepad again and copy the suggested values into it.

// Same wiring as HandheldGamepad.
const uint8_t JOYSTICK_X_PIN = 0;
const uint8_t JOYSTICK_Y_PIN = 1;
const uint8_t BUTTON_PIN = 2;

// The values HandheldGamepad currently uses, for comparison.
const int CURRENT_MOVE_THRESHOLD = 750;
const int CURRENT_RELEASE_THRESHOLD = 400;

const int CENTER_SAMPLES = 200;          // Over about 1 s.
const int MAX_CENTER_NOISE = 150;        // Max - min while released; above = stick moved.
const int MIN_DIRECTION_TRAVEL = 600;    // Push must move at least this far from center.
const float MOVE_FRACTION = 0.45f;       // Of the shortest travel from center to an edge.
const float RELEASE_FRACTION = 0.25f;
const unsigned long LIVE_PRINT_MS = 250;
const unsigned long BUTTON_DEBOUNCE_MS = 25;

enum Step { WAIT_CENTER, RANGE, FORWARD, RIGHT, DONE };
Step step = WAIT_CENTER;

int centerX = 0, centerY = 0, noiseX = 0, noiseY = 0;
int minX = 4095, maxX = 0, minY = 4095, maxY = 0;
int forwardDx = 0, forwardDy = 0, rightDx = 0, rightDy = 0;

bool lastButtonReading = false;
bool buttonPressed = false;
unsigned long lastButtonChangeMs = 0;
unsigned long lastLivePrintMs = 0;

// True once per press (debounced).
bool buttonClicked() {
  unsigned long now = millis();
  bool reading = digitalRead(BUTTON_PIN) == LOW;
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

void printLive(const char *label) {
  if (millis() - lastLivePrintMs < LIVE_PRINT_MS) return;
  lastLivePrintMs = millis();
  int x, y;
  readStick(x, y);
  Serial.printf("  %s X=%4d Y=%4d\n", label, x, y);
}

void prompt(const char *text) {
  Serial.println();
  Serial.println(text);
  Serial.println("Then press the button.");
}

void promptStep() {
  switch (step) {
    case WAIT_CENTER:
      prompt("STEP 1/4: Let go of the stick so it rests in the center.");
      break;
    case RANGE:
      prompt("STEP 2/4: Slowly move the stick around its edge 3 times (full circles).");
      break;
    case FORWARD:
      prompt("STEP 3/4: Push the stick fully FORWARD (towards the front of the car) and hold it.");
      break;
    case RIGHT:
      prompt("STEP 4/4: Push the stick fully RIGHT and hold it.");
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

// Measures the held direction. Returns false if the stick barely moved.
bool measureDirection(int &dx, int &dy) {
  long sumX = 0, sumY = 0;
  for (int i = 0; i < 40; i++) {
    int x, y;
    readStick(x, y);
    sumX += x;
    sumY += y;
    delay(5);
  }
  dx = sumX / 40 - centerX;
  dy = sumY / 40 - centerY;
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
  int travelLeftX = centerX - minX, travelRightX = maxX - centerX;
  int travelLowY = centerY - minY, travelHighY = maxY - centerY;
  int shortest = min(min(travelLeftX, travelRightX), min(travelLowY, travelHighY));
  int noise = max(noiseX, noiseY);

  int move = shortest * MOVE_FRACTION;
  int release = max((int)(shortest * RELEASE_FRACTION), noise * 3);
  if (release >= move) release = move * 2 / 3;

  Serial.println();
  Serial.println("================ RESULTS ================");
  Serial.printf("Center:        X=%d Y=%d (HandheldGamepad measures this itself at boot)\n",
                centerX, centerY);
  Serial.printf("Noise at rest: X=%d Y=%d\n", noiseX, noiseY);
  Serial.printf("Range:         X=%d..%d  Y=%d..%d\n", minX, maxX, minY, maxY);
  Serial.printf("Travel from center: X-%d X+%d  Y-%d Y+%d  (shortest: %d)\n",
                travelLeftX, travelRightX, travelLowY, travelHighY, shortest);
  if (maxX >= 4090 || minX <= 5 || maxY >= 4090 || minY <= 5) {
    Serial.println("Note: an axis reaches the ADC limit (0 or 4095); the stick's end is cut off.");
  }

  Serial.println();
  Serial.printf("Forward is:    %s\n", describe(forwardDx, forwardDy));
  Serial.printf("Right is:      %s\n", describe(rightDx, rightDy));
  bool forwardOk = strcmp(describe(forwardDx, forwardDy), "Y decreasing") == 0;
  bool rightOk = strcmp(describe(rightDx, rightDy), "X increasing") == 0;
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
  Serial.printf("Current settings: MOVE_THRESHOLD=%d RELEASE_THRESHOLD=%d\n",
                CURRENT_MOVE_THRESHOLD, CURRENT_RELEASE_THRESHOLD);
  if (CURRENT_MOVE_THRESHOLD >= shortest) {
    Serial.println("WARNING: the current MOVE_THRESHOLD is larger than the shortest travel,");
    Serial.println("so one direction can never be triggered.");
  }
  Serial.println("Suggested for HandheldGamepad.ino:");
  Serial.printf("  const int MOVE_THRESHOLD = %d;\n", move);
  Serial.printf("  const int RELEASE_THRESHOLD = %d;\n", release);
  Serial.println("=========================================");
  Serial.println();
  Serial.println("Press the button to calibrate again.");
}

void setup() {
  Serial.begin(115200);
  // Give the serial monitor time to connect so the first prompt is not lost.
  unsigned long start = millis();
  while (!Serial && millis() - start < 3000) delay(10);

  pinMode(BUTTON_PIN, INPUT_PULLUP);
  analogReadResolution(12);

  Serial.println();
  Serial.println("=== Joystick calibration ===");
  Serial.println("Live readings are shown while you follow each step.");
  promptStep();
}

void loop() {
  bool clicked = buttonClicked();

  switch (step) {
    case WAIT_CENTER:
      printLive("live");
      if (clicked && measureCenter()) {
        minX = maxX = centerX;
        minY = maxY = centerY;
        step = RANGE;
        promptStep();
      } else if (clicked) {
        promptStep();
      }
      break;

    case RANGE: {
      int x, y;
      readStick(x, y);
      minX = min(minX, x); maxX = max(maxX, x);
      minY = min(minY, y); maxY = max(maxY, y);
      if (millis() - lastLivePrintMs >= LIVE_PRINT_MS) {
        lastLivePrintMs = millis();
        Serial.printf("  range X=%4d..%4d Y=%4d..%4d\n", minX, maxX, minY, maxY);
      }
      if (clicked) {
        step = FORWARD;
        promptStep();
      }
      break;
    }

    case FORWARD:
      printLive("live");
      if (clicked) {
        if (measureDirection(forwardDx, forwardDy)) step = RIGHT;
        promptStep();
      }
      break;

    case RIGHT:
      printLive("live");
      if (clicked) {
        if (measureDirection(rightDx, rightDy)) {
          step = DONE;
          printResults();
        } else {
          promptStep();
        }
      }
      break;

    case DONE:
      if (clicked) {
        step = WAIT_CENTER;
        promptStep();
      }
      break;
  }
  delay(2);
}
