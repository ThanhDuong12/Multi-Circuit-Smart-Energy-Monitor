// Multi-Circuit Smart Energy Monitor
// Three knobs simulate current demand for Kitchen, HVAC and Lights. The ESP32
// uses those readings to estimate power and cost, switch each simulated relay,
// and show what happened on the OLED. The local controls also work offline.
// Green cycles the three pages. Tap and release red to silence an alarm;
// turn down the overloaded circuit and hold red to request a restart.

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <driver/ledc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

void setup();
void loop();

// Shared readings and actions

namespace energy {

enum class CircuitState { Off, On, Trip };
enum class Tariff { OffPeak, Peak };
enum class Action { None, Acknowledge, Rearm };

struct Circuit {
  float watts;
  double kwh;
  double cost;
  CircuitState state;
};

// One control update supplies all three circuits in Kitchen, HVAC, Lights order.
// watts is instantaneous; kwh and cost accumulate in RAM from startup.
// budgetPercent can exceed 100. Only the drawn progress bar stops at 100%.
struct Snapshot {
  Circuit circuits[3];
  float budgetPercent;
  Tariff tariff;
  bool tierActive;
  bool timeValid;
  bool networkOnline;
  bool budgetWarning;
  bool budgetAlert;
  bool anomaly;
};

}  // namespace energy

// Simulated meter and relay controller

namespace energy {

// This object owns the meter totals and trip history for the running simulation.
// Bits 0, 1 and 2 in audibleEvents_ represent the circuits; bit 3 is the budget.
// Acknowledging clears the sound requests. Relay states live in the snapshot.
class DemoControl {
 public:
  void step(uint32_t nowMs, const float requestedAmps[3], Action action = Action::None);
  void acknowledgeCurrentEvent() { audibleEvents_ = 0; }
  const Snapshot& snapshot() const { return snapshot_; }
  bool buzzerActive() const { return audibleEvents_ != 0; }
  bool overloadAudible() const { return (audibleEvents_ & 0x07u) != 0; }

 private:
  Snapshot snapshot_{};
  uint8_t overloadFrames_[3]{};
  bool cooling_[3]{};
  uint32_t coolSince_[3]{};
  uint8_t audibleEvents_ = 0;
  uint32_t previousMs_ = 0;
  bool started_ = false;
};

}  // namespace energy

// OLED canvas and button interface

namespace energy {

// The caller clears and presents each 128 x 64 frame. Text uses a 6 x 8 cell.
class Canvas {
public:
  virtual ~Canvas() = default;
  virtual void text(int x, int y, const char* value) = 0;
  virtual void line(int x0, int y0, int x1, int y1) = 0;
};

class MonitorUi {
public:
  Action buttons(uint32_t nowMs, bool pagePressed, bool ackPressed);
  void sample(uint32_t nowMs, const Snapshot& snapshot);
  void draw(Canvas& canvas, const Snapshot& snapshot) const;
  uint8_t page() const { return page_; }

private:
  struct Button {
    bool raw = false;
    bool stable = false;
    uint32_t edgeMs = 0;
    bool update(uint32_t nowMs, bool pressed);
  };

  void appendWatts(float watts);
  void drawLive(Canvas& canvas, const Snapshot& snapshot) const;

  Button pageButton_;
  Button ackButton_;
  uint32_t ackStartMs_ = 0;
  bool longPressSent_ = false;
  uint8_t page_ = 0;

  static const uint8_t historySize_ = 60;
  float history_[historySize_] = {};
  uint8_t next_ = 0;
  uint8_t count_ = 0;
  uint32_t lastSampleMs_ = 0;
};

}  // namespace energy

// Current limits, energy accounting and budget alarms

namespace energy {
namespace {
constexpr float kVolts = 120.0f;
constexpr double kRate = 0.15;
constexpr double kBudget = 30.0;
constexpr uint8_t kBudgetEvent = 1u << 3;
}

void DemoControl::step(uint32_t nowMs, const float requestedAmps[3], Action action) {
  // There is no previous reading on startup. After that, unsigned subtraction
  // gives the elapsed milliseconds even when the millis() counter wraps.
  const uint32_t elapsedMs = started_ ? nowMs - previousMs_ : 0u;
  previousMs_ = nowMs;
  // A new trip in this frame must still sound if an older event was acknowledged.
  if (action == Action::Acknowledge) acknowledgeCurrentEvent();

  double totalCost = 0.0;
  for (unsigned i = 0; i < 3; ++i) {
    Circuit& circuit = snapshot_.circuits[i];
    // The previous watts applied until this sample. W x ms / 3,600,000,000
    // gives kWh. For example, 120 W for one hour adds 0.12 kWh and $0.018.
    // A trip sets the next interval's power to zero and preserves past usage.
    const double addedKwh = static_cast<double>(circuit.watts) * elapsedMs / 3600000000.0;
    circuit.kwh += addedKwh;
    circuit.cost += addedKwh * kRate;
    totalCost += circuit.cost;

    const uint8_t event = 1u << i;
    const float amps = requestedAmps[i];
    const bool valid = amps >= 0.0f && amps <= 20.0f;
    const bool lowDemand = valid && amps < 14.0f;
    // At power-up a circuit starts ON only with a valid reading below 14 A.
    // A knob already at 14 A or higher therefore shows TRIP immediately.
    if (!started_) circuit.state = lowDemand ? CircuitState::On : CircuitState::Trip;

    if (circuit.state == CircuitState::On) {
      // Once ON, three consecutive samples above 15 A trip this circuit.
      // Exactly 15 A resets the count. An invalid reading trips immediately.
      overloadFrames_[i] = amps > 15.0f ? overloadFrames_[i] + 1 : 0;
      if (!valid || overloadFrames_[i] >= 3) {
        circuit.state = CircuitState::Trip;
        audibleEvents_ |= event;
      }
    }
    if (circuit.state == CircuitState::Trip) {
      if (!started_) audibleEvents_ |= event;
      // Remember when demand first fell below 14 A. Leaving that range
      // restarts the wait. A red-button rearm checks every tripped circuit;
      // each must have stayed below 14 A for at least one second.
      if (lowDemand && !cooling_[i]) coolSince_[i] = nowMs;
      cooling_[i] = lowDemand;
      if (action == Action::Rearm && lowDemand && nowMs - coolSince_[i] >= 1000u) {
        circuit.state = CircuitState::On;
        cooling_[i] = false;
        overloadFrames_[i] = 0;
        audibleEvents_ &= static_cast<uint8_t>(~event);
      }
    }
    // Model each enabled load at 120 V, using P = V x I. The knob still
    // indicates requested current while its relay is tripped.
    circuit.watts = circuit.state == CircuitState::On ? kVolts * amps : 0.0f;
  }

  // This demo charges a fixed $0.15/kWh. At $24 the OLED warns; the first
  // crossing of $30 also sets the budget sound bit. Acknowledging that sound
  // leaves the budget alert visible while the cost remains above the limit.
  snapshot_.tariff = Tariff::OffPeak;
  snapshot_.budgetPercent = static_cast<float>(100.0 * totalCost / kBudget);
  snapshot_.budgetWarning = totalCost >= kBudget * 0.8;
  if (!snapshot_.budgetAlert && totalCost >= kBudget) audibleEvents_ |= kBudgetEvent;
  snapshot_.budgetAlert = totalCost >= kBudget;
  // The display task reads the Wi-Fi status directly from the ESP32.
  started_ = true;
}

}  // namespace energy

// Display pages, button handling and power history

namespace energy {
namespace {

constexpr int screenWidth = 128;
constexpr int cellWidth = 6;
constexpr uint32_t debounceMs = 30;
constexpr uint32_t holdMs = 2000;
constexpr uint32_t sampleMs = 1000;
const char* const circuitNames[] = {"Kitchen", "HVAC", "Lights"};

float totalWatts(const Snapshot& snapshot);
void rightText(Canvas& canvas, int y, const char* value);
void heading(Canvas& canvas, const char* title, const char* pageNumber);
const char* stateLabel(CircuitState state);
void costText(char* text, size_t capacity, double cost);
void drawCircuits(Canvas& canvas, const Snapshot& snapshot);
void drawCost(Canvas& canvas, const Snapshot& snapshot);
void drawStatus(Canvas& canvas, const Snapshot& snapshot);

float totalWatts(const Snapshot& snapshot) {
  float total = 0;
  for (const Circuit& circuit : snapshot.circuits) total += circuit.watts;
  return total;
}

void rightText(Canvas& canvas, int y, const char* value) {
  canvas.text(screenWidth - cellWidth * static_cast<int>(strlen(value)), y, value);
}

void heading(Canvas& canvas, const char* title, const char* pageNumber) {
  canvas.text(0, 0, title);
  rightText(canvas, 0, pageNumber);
  canvas.line(0, 9, 127, 9);
}

const char* stateLabel(CircuitState state) {
  switch (state) {
    case CircuitState::On: return "ON";
    case CircuitState::Off: return "OFF";
    case CircuitState::Trip: return "TRIP";
  }
  return "?";
}

void costText(char* text, size_t capacity, double cost) {
  if (cost < 1000000.0) {
    snprintf(text, capacity, "$%.2f", cost);
  } else {
    snprintf(text, capacity, "$%.2fM", cost / 1000000.0);
  }
}

void drawCircuits(Canvas& canvas, const Snapshot& snapshot) {
  // Page 2 uses two lines per circuit: state and watts, then energy and cost.
  // Cost rounds to cents here, so a short run can show kWh alongside $0.00.
  heading(canvas, "CIRCUIT TOTALS", "2/3");
  for (unsigned i = 0; i < 3; ++i) {
    const Circuit& circuit = snapshot.circuits[i];
    const int y = 11 + i * 18;
    canvas.text(0, y, circuitNames[i]);
    canvas.text(48, y, stateLabel(circuit.state));
    char value[24];
    snprintf(value, sizeof(value), "%.0f W", static_cast<double>(circuit.watts));
    rightText(canvas, y, value);
    if (circuit.kwh < 1000.0) {
      snprintf(value, sizeof(value), "%.4f kWh", circuit.kwh);
    } else {
      snprintf(value, sizeof(value), "%.2f MWh", circuit.kwh / 1000.0);
    }
    canvas.text(0, y + 8, value);
    costText(value, sizeof(value), circuit.cost);
    rightText(canvas, y + 8, value);
  }
}

void drawCost(Canvas& canvas, const Snapshot& snapshot) {
  heading(canvas, "COST AND BUDGET", "3/3");
  double total = 0;
  for (const Circuit& circuit : snapshot.circuits) total += circuit.cost;
  char value[24];
  canvas.text(0, 12, "Total");
  costText(value, sizeof(value), total);
  rightText(canvas, 12, value);

  canvas.text(0, 22, "Budget");
  snprintf(value, sizeof(value), "%.1f%%", static_cast<double>(snapshot.budgetPercent));
  rightText(canvas, 22, value);
  canvas.line(0, 31, 127, 31);
  canvas.line(0, 35, 127, 35);
  canvas.line(0, 32, 0, 34);
  canvas.line(127, 32, 127, 34);
  // The bar has 126 usable pixels. Its outline stays visible at zero and
  // the numeric percentage above it can continue past a full bar.
  const float percent = snapshot.budgetPercent;
  if (percent > 0) {
    const int pixels = percent >= 100 ? 126 : static_cast<int>(1.26f * percent + 0.5f);
    if (pixels) canvas.line(1, 33, pixels, 33);
  }
  canvas.text(0, 38, "Tariff");
  rightText(canvas, 38, snapshot.tariff == Tariff::Peak ? "Peak" : "Off-peak");
  canvas.text(0, 47, "Tier");
  rightText(canvas, 47, snapshot.tierActive ? "Surcharge" : "Base");
  canvas.text(0, 56, "Time");
  rightText(canvas, 56, snapshot.timeValid ? "Verified" : "Estimated cost");
}

void drawStatus(Canvas& canvas, const Snapshot& snapshot) {
  char trips[24] = "TRIP";
  size_t used = 4;
  for (unsigned i = 0; i < 3; ++i) {
    if (snapshot.circuits[i].state != CircuitState::Trip) continue;
    // The three names fit on one line with a short label for Lights.
    const char* name = i == 2 && used > 13 ? "Lts" : circuitNames[i];
    used += static_cast<size_t>(snprintf(trips + used, sizeof(trips) - used, " %s", name));
  }
  // Give trip names the first status line. The second can still show a budget
  // warning and the current Wi-Fi connection at the same time.
  const bool hasTrip = used > 4;
  const bool hasAdvisory = snapshot.budgetWarning || snapshot.budgetAlert || snapshot.anomaly;
  canvas.text(0, 46, hasTrip ? trips : (hasAdvisory ? "Active alerts" : "No active alarms"));

  char flags[24];
  snprintf(flags, sizeof(flags), "%s%s%s",
           snapshot.budgetAlert ? "BUD100% " : (snapshot.budgetWarning ? "BUD80% " : ""),
           snapshot.anomaly ? "ANOM " : "",
           snapshot.networkOnline ? "NET ON" : "NET OFF");
  canvas.text(0, 56, flags);
}

}  // namespace

bool MonitorUi::Button::update(uint32_t nowMs, bool pressed) {
  // Mechanical contacts can flicker as they close. Restart the timer on each
  // raw transition and report one edge after the input stays steady for 30 ms.
  if (pressed != raw) {
    raw = pressed;
    edgeMs = nowMs;
  }
  if (raw == stable || nowMs - edgeMs < debounceMs) return false;
  stable = raw;
  return true;
}

Action MonitorUi::buttons(uint32_t nowMs, bool pagePressed, bool ackPressed) {
  // The green button advances once per stable press: Live -> Circuits -> Cost.
  if (pageButton_.update(nowMs, pagePressed) && pageButton_.stable) {
    page_ = (page_ + 1) % 3;
  }

  // A short red press becomes ACK on release. Holding for two seconds sends
  // one REARM; releasing after that hold must not send a second command.
  if (ackButton_.update(nowMs, ackPressed)) {
    if (!ackButton_.stable) {
      if (longPressSent_) return Action::None;
      // Handle a full hold even if there was no poll exactly at the threshold.
      return ackButton_.edgeMs - ackStartMs_ >= holdMs ? Action::Rearm : Action::Acknowledge;
    }
    ackStartMs_ = ackButton_.edgeMs;
    longPressSent_ = false;
  }
  if (ackButton_.raw && ackButton_.stable && !longPressSent_ && nowMs - ackStartMs_ >= holdMs) {
    longPressSent_ = true;
    return Action::Rearm;
  }
  return Action::None;
}

void MonitorUi::appendWatts(float watts) {
  // next_ is the next slot to write. After 60 samples it wraps around
  // and overwrites the oldest second without shifting the whole array.
  history_[next_] = watts;
  next_ = (next_ + 1) % historySize_;
  if (count_ < historySize_) ++count_;
}

void MonitorUi::sample(uint32_t nowMs, const Snapshot& snapshot) {
  if (count_ == 0) {
    lastSampleMs_ = nowMs;
  } else {
    // The OLED redraws several times per second; the chart stores one sample
    // per second. A delay spanning the whole chart discards the old window.
    const uint32_t slots = (nowMs - lastSampleMs_) / sampleMs;
    if (!slots) return;
    lastSampleMs_ += slots * sampleMs;
    if (slots >= historySize_) {
      next_ = 0;
      count_ = 0;
    } else {
      // A delayed task must leave a gap rather than invent historical readings.
      for (uint32_t i = 1; i < slots; ++i) appendWatts(-1.0f);
    }
  }
  appendWatts(totalWatts(snapshot));
}

void MonitorUi::drawLive(Canvas& canvas, const Snapshot& snapshot) const {
  heading(canvas, "LIVE POWER", "1/3");
  char label[24];
  snprintf(label, sizeof(label), "%.0f W", static_cast<double>(totalWatts(snapshot)));
  canvas.text(0, 12, label);
  rightText(canvas, 12, "60 s trend");
  canvas.line(3, 22, 3, 42);
  canvas.line(3, 42, 125, 42);

  // Draw in chronological order with the newest point at the right.
  // Scale to the largest visible reading, with a 1 W floor to avoid division by zero.
  const unsigned oldest = (next_ + historySize_ - count_) % historySize_;
  float peak = 1.0f;
  for (unsigned i = 0; i < count_; ++i) {
    const float watts = history_[(oldest + i) % historySize_];
    if (watts > peak) peak = watts;
  }
  int lastX = -1;
  int lastY = 0;
  for (unsigned i = 0; i < count_; ++i) {
    const float watts = history_[(oldest + i) % historySize_];
    // A negative sample marks a missed second. Break the line across that gap.
    if (watts < 0) {
      lastX = -1;
      continue;
    }
    const int x = 124 - 2 * (count_ - 1 - i);
    const int y = 41 - static_cast<int>(19 * watts / peak + 0.5f);
    canvas.line(lastX < 0 ? x : lastX, lastX < 0 ? y : lastY, x, y);
    lastX = x;
    lastY = y;
  }
  drawStatus(canvas, snapshot);
}

void MonitorUi::draw(Canvas& canvas, const Snapshot& snapshot) const {
  switch (page_) {
    case 0: drawLive(canvas, snapshot); break;
    case 1: drawCircuits(canvas, snapshot); break;
    case 2: drawCost(canvas, snapshot); break;
  }
}

}  // namespace energy

// ESP32 wiring and FreeRTOS tasks

constexpr char kWifiSsid[] = "Wokwi-GUEST";
constexpr int kWifiChannel = 6;
constexpr uint32_t kWifiRetryMs = 15000;
uint32_t lastWifiAttemptMs;

// Each array uses Kitchen, HVAC, Lights order, even though the diagram places
// HVAC on the left, Kitchen in the middle and Lights on the right.
// Kitchen uses input 32 / relay 25, HVAC 33 / 26, and Lights 34 / 27.
constexpr uint8_t kPotPins[] = {32, 33, 34};
constexpr uint8_t kRelayPins[] = {25, 26, 27};
constexpr uint8_t kPagePin = 16, kAckPin = 17, kLedPin = 19, kBuzzerPin = 18;
// These are the logic levels the sketch writes to each relay module's IN pin.
constexpr uint8_t kRelayOn = HIGH, kRelayOff = LOW;

// The display and serial monitor can both peek at this copy of the same frame.
// audible records a pending sound event, including the quiet part of a pulsed alarm.
struct Reading {
  energy::Snapshot display;
  bool audible;
  uint32_t atMs;
};

class OledCanvas : public energy::Canvas {
 public:
  explicit OledCanvas(Adafruit_SSD1306& oled) : oled_(oled) {}
  void text(int x, int y, const char* value) override {
    oled_.setCursor(x, y);
    oled_.print(value);
  }
  void line(int x0, int y0, int x1, int y1) override {
    oled_.drawLine(x0, y0, x1, y1, SSD1306_WHITE);
  }
 private:
  Adafruit_SSD1306& oled_;
};

Adafruit_SSD1306 display(128, 64, &Wire, -1);
OledCanvas canvas(display);
energy::MonitorUi ui;
QueueHandle_t actions;
QueueHandle_t latestReading;
SemaphoreHandle_t uiLock;
bool displayReady;
bool running;

static void controlTask(void*);
static void buttonTask(void*);
static void displayTask(void*);
static bool configureBuzzer();
static const char* serialStateLabel(energy::CircuitState state);

static bool configureBuzzer() {
  // ESP32 hardware PWM generates the 1 kHz buzzer tone. On a 10-bit scale,
  // duty 0 is silent and duty 512 gives a square wave at about 50% duty.
  ledc_timer_config_t timer{};
  timer.speed_mode = LEDC_LOW_SPEED_MODE;
  timer.duty_resolution = LEDC_TIMER_10_BIT;
  timer.timer_num = LEDC_TIMER_0;
  timer.freq_hz = 1000;
  timer.clk_cfg = LEDC_AUTO_CLK;
  if (ledc_timer_config(&timer) != ESP_OK) return false;
  ledc_channel_config_t channel{};
  channel.gpio_num = kBuzzerPin;
  channel.speed_mode = LEDC_LOW_SPEED_MODE;
  channel.channel = LEDC_CHANNEL_0;
  channel.timer_sel = LEDC_TIMER_0;
  channel.duty = 0;
  return ledc_channel_config(&channel) == ESP_OK;
}

void setup() {
  Serial.begin(115200);
  for (uint8_t pin : kRelayPins) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, kRelayOff);
  }
  // Each button connects its input to ground. The internal pull-up makes
  // an idle button read HIGH and a pressed button read LOW.
  pinMode(kPagePin, INPUT_PULLUP);
  pinMode(kAckPin, INPUT_PULLUP);
  pinMode(kLedPin, OUTPUT);
  pinMode(kBuzzerPin, OUTPUT);
  digitalWrite(kLedPin, LOW);
  digitalWrite(kBuzzerPin, LOW);
  if (!configureBuzzer()) {
    Serial.println("Buzzer setup failed; relay outputs remain disabled.");
    return;
  }
  analogReadResolution(12);
  // Probe the OLED at I2C address 0x3C on SDA 21 / SCL 22. If it is absent,
  // the control task can still drive the relays and report readings over serial.
  if (Wire.begin(21, 22)) {
    Wire.beginTransmission(0x3C);
    displayReady = Wire.endTransmission() == 0 &&
        display.begin(SSD1306_SWITCHCAPVCC, 0x3C, false, false);
  }
  if (displayReady) {
    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setTextWrap(false);
    display.display();
  } else {
    Serial.println("OLED unavailable; control and serial trace remain active.");
  }

  // Readers need the latest frame, so one queue slot is sufficient for data.
  // Button requests use a separate eight-slot queue; uiLock protects shared UI state.
  latestReading = xQueueCreate(1, sizeof(Reading));
  actions = xQueueCreate(8, sizeof(energy::Action));
  uiLock = xSemaphoreCreateMutex();
  // Start the control owner last. Failed setup leaves all outputs disabled.
  running = latestReading && actions && uiLock &&
      xTaskCreate(buttonTask, "buttons", 3072, nullptr, 2, nullptr) == pdPASS &&
      (!displayReady || xTaskCreate(displayTask, "display", 6144, nullptr, 1, nullptr) == pdPASS) &&
      xTaskCreate(controlTask, "control", 4096, nullptr, 3, nullptr) == pdPASS;
  if (!running) Serial.println("Task setup failed; relay outputs remain disabled.");
  else {
    Serial.println("ENERGY MONITOR | 120 V | $0.15/kWh");
    // Start joining the simulator's open network on channel 6. The control
    // tasks can already run, so startup does not wait for an IP address.
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(false);
    Serial.println("Connecting to Wokwi-GUEST...");
    WiFi.begin(kWifiSsid, "", kWifiChannel);
    lastWifiAttemptMs = millis();
  }
}

static void controlTask(void*) {
  energy::DemoControl control;
  bool buzzerOn = false;
  TickType_t previousWake = xTaskGetTickCount();
  for (;;) {
    const uint32_t now = millis();
    float amps[3];
    // Map the 12-bit ADC range 0..4095 to 0..20 A of requested load.
    // Half scale is about 10 A, or 1,200 W on an enabled circuit.
    for (unsigned i = 0; i < 3; ++i) amps[i] = analogRead(kPotPins[i]) * (20.0f / 4095.0f);

    // Buttons only enqueue requests. All relay, alarm, and billing changes occur here.
    energy::Action incoming;
    energy::Action requested = energy::Action::None;
    while (xQueueReceive(actions, &incoming, 0) == pdTRUE) {
      if (incoming == energy::Action::Acknowledge) control.acknowledgeCurrentEvent();
      if (incoming == energy::Action::Rearm) requested = incoming;
    }
    control.step(now, amps, requested);
    const energy::Snapshot& snapshot = control.snapshot();
    bool trip = false;
    for (unsigned i = 0; i < 3; ++i) {
      const auto state = snapshot.circuits[i].state;
      digitalWrite(kRelayPins[i], state == energy::CircuitState::On ? kRelayOn : kRelayOff);
      trip |= state == energy::CircuitState::Trip;
    }
    // Any trip holds the red LED on. Otherwise the 100% budget alert toggles
    // it every 200 ms; an 80% warning or anomaly toggles it every 500 ms.
    const bool fastBlink = (now / 200u) % 2u == 0;
    const bool slowBlink = (now / 500u) % 2u == 0;
    const bool ledOn = trip || (snapshot.budgetAlert ? fastBlink :
        (snapshot.budgetWarning || snapshot.anomaly) && slowBlink);
    digitalWrite(kLedPin, ledOn ? HIGH : LOW);
    // An unacknowledged trip sounds continuously. A budget-only alarm pulses.
    // Update the PWM duty only when the desired sound switches on or off.
    const bool sound = control.buzzerActive() && (control.overloadAudible() || fastBlink);
    if (sound != buzzerOn) {
      ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, sound ? 512u : 0u);
      ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
      buzzerOn = sound;
    }
    const Reading reading{snapshot, control.buzzerActive(), now};
    xQueueOverwrite(latestReading, &reading);
    // Do not count immediate catch-up iterations as separate overload frames.
    const TickType_t finished = xTaskGetTickCount();
    if (finished - previousWake >= pdMS_TO_TICKS(100)) previousWake = finished;
    vTaskDelayUntil(&previousWake, pdMS_TO_TICKS(100));
  }
}

static void buttonTask(void*) {
  TickType_t previousWake = xTaskGetTickCount();
  for (;;) {
    const uint32_t now = millis();
    const bool page = digitalRead(kPagePin) == LOW;
    const bool ack = digitalRead(kAckPin) == LOW;
    xSemaphoreTake(uiLock, portMAX_DELAY);
    const energy::Action action = ui.buttons(now, page, ack);
    xSemaphoreGive(uiLock);
    // Poll every 10 ms. The send has zero wait; if the queue is full the
    // request is dropped and button polling continues.
    if (action != energy::Action::None) xQueueSend(actions, &action, 0);
    vTaskDelayUntil(&previousWake, pdMS_TO_TICKS(10));
  }
}

static void displayTask(void*) {
  TickType_t previousWake = xTaskGetTickCount();
  for (;;) {
    Reading reading;
    if (xQueuePeek(latestReading, &reading, 0) == pdTRUE) {
      // NET ON means the ESP32 is associated with Wi-Fi. It says nothing
      // about cloud uploads or clock synchronization. Only this display copy is updated.
      reading.display.networkOnline = WiFi.status() == WL_CONNECTED;
      display.clearDisplay();
      xSemaphoreTake(uiLock, portMAX_DELAY);
      ui.sample(reading.atMs, reading.display);
      ui.draw(canvas, reading.display);
      xSemaphoreGive(uiLock);
      // Transfer over I2C outside the lock and independently of button polling.
      display.display();
    }
    vTaskDelayUntil(&previousWake, pdMS_TO_TICKS(200));
  }
}

static const char* serialStateLabel(energy::CircuitState state) {
  switch (state) {
    case energy::CircuitState::On: return "ON";
    case energy::CircuitState::Trip: return "TRIP";
    default: return "OFF";
  }
}

static void serviceWifi() {
  static bool wasConnected = false;
  const bool connected = WiFi.status() == WL_CONNECTED;
  const uint32_t now = millis();
  if (connected && !wasConnected) {
    Serial.print("Wi-Fi connected to Wokwi-GUEST, IP ");
    Serial.println(WiFi.localIP());
  } else if (!connected && wasConnected) {
    Serial.println("Wi-Fi disconnected.");
  }
  // Retry on the first observed disconnect, then every 15 seconds while
  // offline. Log the assigned IP once each time a connection is established.
  if (!connected && (wasConnected || now - lastWifiAttemptMs >= kWifiRetryMs)) {
    Serial.println("Reconnecting to Wokwi-GUEST...");
    WiFi.begin(kWifiSsid, "", kWifiChannel);
    lastWifiAttemptMs = now;
  }
  wasConnected = connected;
}

void loop() {
  // About once per second, print the latest control frame without consuming it.
  // Extra decimal places make small kWh and dollar increments visible during a demo.
  if (running) serviceWifi();
  Reading reading;
  if (running && xQueuePeek(latestReading, &reading, 0) == pdTRUE) {
    const char* names[] = {"Kitchen", "HVAC", "Lights"};
    Serial.printf("t=%lu ms audible_alarm=%d", static_cast<unsigned long>(reading.atMs),
                  static_cast<int>(reading.audible));
    for (unsigned i = 0; i < 3; ++i) {
      const auto& circuit = reading.display.circuits[i];
      Serial.printf(" | %s %s %.1f W %.8f kWh $%.8f", names[i], serialStateLabel(circuit.state),
                    circuit.watts, circuit.kwh, circuit.cost);
    }
    Serial.println();
  }
  delay(1000);
}
