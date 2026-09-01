// ============================================================
// GrooveS3 — Hardware bring-up test (standalone, single-loop)
//
// Verifies every soldered component on the PCB in isolation from the
// main dual-core firmware:
//   - 16 step buttons + 8 function buttons + SHIFT (via HC165 chain)
//   - 16 step LEDs (via HC595), mirrored live to the button held above it
//   - 2 encoders (direction + push click)
//   - 4 potentiometers (value 0-100)
//   - OLED SH1106 (shows the latest event from each input)
//   - DAC PCM5102A via AMY (each button plays a distinct pitch on press)
//
// Build/flash: pio run -e hwtest --target upload
// Then watch the OLED, listen to the DAC, and open the serial monitor
// (115200 baud) for a press-by-press log.
// ============================================================

#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SH110X.h>
#include <AMY-Arduino.h>

#include "../shared/pinout.h"
#include "../shared/config.h"

// Mirrors the bit layout from core0/input.h — kept local since input.cpp
// (and its gSpiMutex dependency) isn't linked into this build.
#define BTN_SHIFT (1UL << 24)

// ============================================================
// Button table — index == bit position in the 25-bit HC165+SHIFT mask,
// plus two extra virtual slots for the encoder push buttons.
// ============================================================

#define NUM_BUTTONS 27  // 16 step + 8 function + SHIFT + 2 encoder clicks

static const char* kButtonNames[NUM_BUTTONS] = {
    "STEP 1", "STEP 2", "STEP 3", "STEP 4", "STEP 5", "STEP 6", "STEP 7", "STEP 8",
    "STEP 9", "STEP10", "STEP11", "STEP12", "STEP13", "STEP14", "STEP15", "STEP16",
    "FB1 PLAY", "FB2 REC", "FB3 OVR", "FB4 PATN", "FB5 SND", "FB6 NOTE", "FB7 FX", "FB8 MIX",
    "SHIFT",
    "ENC1 BTN", "ENC2 BTN",
};

static const uint32_t kNoteDurationMs = 200;

// ============================================================
// Display
// ============================================================

static Adafruit_SH1106G sDisplay(DISPLAY_WIDTH, DISPLAY_HEIGHT, &Wire, -1);
static uint32_t sLastFrameMs = 0;
static const uint32_t kFrameMinMs = 1000 / DISPLAY_FPS_MAX;

// ============================================================
// Buttons (HC165) + LEDs (HC595)
// ============================================================

static uint32_t sButtonsDebounce = 0;
static uint32_t sDebounceTime    = 0;
static uint32_t sButtonsPrev     = 0;
static uint32_t sButtonsCurrent  = 0;
static uint16_t sLastLedMask     = 0xFFFF;  // force first write

static char sLastButton[16] = "---";

static uint32_t hc165Read() {
    digitalWrite(PIN_HC165_LOAD, LOW);
    delayMicroseconds(1);
    digitalWrite(PIN_HC165_LOAD, HIGH);

    SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));
    uint8_t fbByte = SPI.transfer(0xFF);  // HC165 #3 — function buttons FB1-FB8
    uint8_t hiByte = SPI.transfer(0xFF);  // HC165 #2 — steps 9-16
    uint8_t loByte = SPI.transfer(0xFF);  // HC165 #1 — steps 1-8
    SPI.endTransaction();

    uint16_t steps = ~(((uint16_t)hiByte << 8) | loByte);
    uint8_t  funcs = (uint8_t)~fbByte;

    uint32_t mask = ((uint32_t)funcs << 16) | steps;
    if (!digitalRead(PIN_SHIFT_BTN)) mask |= BTN_SHIFT;
    return mask;
}

static void hc595Write(uint16_t ledMask) {
    SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));
    digitalWrite(PIN_HC595_LATCH, LOW);
    SPI.transfer16(ledMask);
    digitalWrite(PIN_HC595_LATCH, HIGH);
    SPI.endTransaction();
}

// ------------------------------------------------------------
// LED self-test — drives the HC595 chain with a fixed sequence,
// completely independent of the HC165 button read. Isolates a bad
// HC595 write/latch path from a bad HC165 read path.
// Sequence: all off (1s) -> all on (1s) -> single LED walking (200ms each).
// Set to 0 to go back to mirroring button state on the LEDs.
// ------------------------------------------------------------
#define LED_SELF_TEST 1

#if LED_SELF_TEST
static uint16_t ledSelfTestPattern() {
    static uint32_t sPhaseStart = 0;
    static uint8_t  sStep = 0;  // 0=all off, 1=all on, 2+=walking bit (2+bit)
    uint32_t now = millis();
    if (sPhaseStart == 0) sPhaseStart = now;

    if (sStep == 0) {
        if (now - sPhaseStart >= 1000) { sStep = 1; sPhaseStart = now; }
        return 0x0000;
    }
    if (sStep == 1) {
        if (now - sPhaseStart >= 1000) { sStep = 2; sPhaseStart = now; }
        return 0xFFFF;
    }
    uint8_t bit = sStep - 2;
    if (now - sPhaseStart >= 200) {
        sPhaseStart = now;
        bit = (bit + 1) % 16;
        sStep = 2 + bit;
    }
    return (uint16_t)(1U << bit);
}
#endif

static void pollButtons() {
    uint32_t raw = hc165Read();
    uint32_t now = millis();
    if (raw != sButtonsDebounce) {
        // Raw mask dump BEFORE debounce — shows exactly what's on the wire,
        // regardless of the name lookup table below. bit0-15=steps 1-16,
        // bit16-23=FB1-8, bit24=SHIFT.
        Serial.printf("[HWTEST] raw mask = 0x%07lX\n", (unsigned long)raw);
        sButtonsDebounce = raw;
        sDebounceTime = now;
    }
    if ((now - sDebounceTime) >= DEBOUNCE_MS) {
        sButtonsPrev    = sButtonsCurrent;
        sButtonsCurrent = sButtonsDebounce;
    }
}

// ============================================================
// Encoders
// ============================================================

static const uint8_t kEncAPins[2]   = { PIN_ENC1_A, PIN_ENC2_A };
static const uint8_t kEncBPins[2]   = { PIN_ENC1_B, PIN_ENC2_B };
static const uint8_t kEncBtnPins[2] = { PIN_ENC1_BTN, PIN_ENC2_BTN };
static const char*   kEncNames[2]   = { "ENC1", "ENC2" };

static volatile int32_t sEncPos[2] = {};
static bool sEncBtnPressed[2] = {};
static bool sEncBtnClicked[2] = {};
static const char* sEncDir[2] = { "--", "--" };

static void IRAM_ATTR isrEnc(int idx) {
    bool a = digitalRead(kEncAPins[idx]);
    bool b = digitalRead(kEncBPins[idx]);
    if (a != b) sEncPos[idx]++;
    else        sEncPos[idx]--;
}
static void IRAM_ATTR isrEnc0() { isrEnc(0); }
static void IRAM_ATTR isrEnc1() { isrEnc(1); }

static int32_t readEncDelta(uint8_t idx) {
    portDISABLE_INTERRUPTS();
    int32_t d = sEncPos[idx];
    sEncPos[idx] = 0;
    portENABLE_INTERRUPTS();
    return d;
}

static void pollEncoderButtons() {
    for (int i = 0; i < 2; i++) {
        bool pressed = !digitalRead(kEncBtnPins[i]);
        if (pressed && !sEncBtnPressed[i]) sEncBtnClicked[i] = true;
        sEncBtnPressed[i] = pressed;
    }
}

// ============================================================
// Potentiometers
// ============================================================

static const uint8_t kPotPins[4]  = { 1, 2, 3, 4 };  // POT1-4, per docs/pinout.md
static const char*   kPotNames[4] = { "P1", "P2", "P3", "P4" };
static uint16_t sAdcBuf[4][ADC_SAMPLES] = {};
static uint8_t  sAdcIdx[4] = {};
static uint8_t  sPotPercent[4] = {};

static uint16_t adcRead(uint8_t pot) {
    uint16_t raw = (uint16_t)analogRead(kPotPins[pot]);
    sAdcBuf[pot][sAdcIdx[pot]] = raw;
    sAdcIdx[pot] = (sAdcIdx[pot] + 1) % ADC_SAMPLES;
    uint32_t sum = 0;
    for (int i = 0; i < ADC_SAMPLES; i++) sum += sAdcBuf[pot][i];
    return (uint16_t)(sum / ADC_SAMPLES);
}

// ============================================================
// Sound — one AMY oscillator per button, distinct pitch, auto note-off
// ============================================================

static uint32_t sNoteOffAt[NUM_BUTTONS] = {};

static void triggerNote(uint8_t idx) {
    amy_event e = amy_default_event();
    e.osc       = idx;
    e.wave      = SINE;
    e.midi_note = 48.0f + idx;  // C3..D5, one distinct pitch per button
    e.velocity  = 1.0f;
    amy_add_event(&e);

    sNoteOffAt[idx] = millis() + kNoteDurationMs;

    strncpy(sLastButton, kButtonNames[idx], sizeof(sLastButton) - 1);
    sLastButton[sizeof(sLastButton) - 1] = '\0';
    Serial.printf("[HWTEST] %s pressed (osc %u, note %u)\n", kButtonNames[idx], idx, 48 + idx);
}

static void updateNoteOffs() {
    uint32_t now = millis();
    for (uint8_t i = 0; i < NUM_BUTTONS; i++) {
        if (sNoteOffAt[i] && now >= sNoteOffAt[i]) {
            amy_event e = amy_default_event();
            e.osc      = i;
            e.velocity = 0.0f;
            amy_add_event(&e);
            sNoteOffAt[i] = 0;
        }
    }
}

static void handleButtonEdges() {
    uint32_t changed = sButtonsCurrent & ~sButtonsPrev;  // rising edges only
    for (uint8_t i = 0; i < 25; i++) {
        if (changed & (1UL << i)) triggerNote(i);
    }
    for (uint8_t i = 0; i < 2; i++) {
        if (sEncBtnClicked[i]) {
            sEncBtnClicked[i] = false;
            triggerNote(25 + i);
        }
    }
}

// ============================================================
// OLED
// ============================================================

static void draw() {
    char line[24];

    sDisplay.clearDisplay();

    sDisplay.setCursor(0, 0);
    sDisplay.print("GrooveS3 HW TEST");

    sDisplay.setCursor(0, 10);
    sDisplay.print("BTN:");
    sDisplay.print(sLastButton);

    snprintf(line, sizeof(line), "%s:%3u   %s:%3u", kPotNames[0], sPotPercent[0], kPotNames[1], sPotPercent[1]);
    sDisplay.setCursor(0, 22);
    sDisplay.print(line);

    snprintf(line, sizeof(line), "%s:%3u   %s:%3u", kPotNames[2], sPotPercent[2], kPotNames[3], sPotPercent[3]);
    sDisplay.setCursor(0, 32);
    sDisplay.print(line);

    snprintf(line, sizeof(line), "%s: %-4s%s", kEncNames[0], sEncDir[0], sEncBtnPressed[0] ? " CLK" : "");
    sDisplay.setCursor(0, 44);
    sDisplay.print(line);

    snprintf(line, sizeof(line), "%s: %-4s%s", kEncNames[1], sEncDir[1], sEncBtnPressed[1] ? " CLK" : "");
    sDisplay.setCursor(0, 54);
    sDisplay.print(line);

    sDisplay.display();
}

// ============================================================
// Setup / loop
// ============================================================

void setup() {
    Serial.begin(115200);
    Serial.println("[HWTEST] Boot");

    // HC165 / HC595 shared SPI bus
    pinMode(PIN_HC165_LOAD, OUTPUT);
    digitalWrite(PIN_HC165_LOAD, HIGH);
    pinMode(PIN_HC595_LATCH, OUTPUT);
    digitalWrite(PIN_HC595_LATCH, LOW);
    SPI.begin(PIN_SPI_SCK, PIN_SPI_MISO, PIN_SPI_MOSI);

    // SHIFT + encoders
    pinMode(PIN_SHIFT_BTN, INPUT_PULLUP);
    for (int i = 0; i < 2; i++) {
        pinMode(kEncAPins[i], INPUT_PULLUP);
        pinMode(kEncBPins[i], INPUT_PULLUP);
        pinMode(kEncBtnPins[i], INPUT_PULLUP);
    }
    attachInterrupt(digitalPinToInterrupt(PIN_ENC1_A), isrEnc0, CHANGE);
    attachInterrupt(digitalPinToInterrupt(PIN_ENC2_A), isrEnc1, CHANGE);

    // Pre-fill ADC moving-average buffers
    for (int p = 0; p < 4; p++) {
        uint16_t v = analogRead(kPotPins[p]);
        for (int s = 0; s < ADC_SAMPLES; s++) sAdcBuf[p][s] = v;
    }

    // OLED
    Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
    sDisplay.begin(DISPLAY_I2C_ADDR, true);
    sDisplay.setTextSize(1);
    sDisplay.setTextColor(SH110X_WHITE);
    sDisplay.clearDisplay();
    sDisplay.display();

    // DAC via AMY
    amy_config_t c = amy_default_config();
    c.audio    = AMY_AUDIO_IS_I2S;
    c.i2s_dout = PIN_I2S_DIN;
    c.i2s_bclk = PIN_I2S_BCLK;
    c.i2s_lrc  = PIN_I2S_LRCK;
    amy_start(c);

    Serial.println("[HWTEST] Ready — press buttons, turn pots/encoders");
}

void loop() {
    amy_update();  // called every pass, independent of the 5ms input throttle below

    static uint32_t sLastPollMs = 0;
    uint32_t now = millis();
    if ((now - sLastPollMs) < 5) return;
    sLastPollMs = now;

    pollButtons();
    pollEncoderButtons();
    handleButtonEdges();

    for (int p = 0; p < 4; p++) {
        // Wiper wired so raw ADC decreases as the knob turns up — invert.
        sPotPercent[p] = (uint8_t)(100UL - ((adcRead(p) * 100UL) / 4095UL));
    }

    for (int i = 0; i < 2; i++) {
        int32_t d = readEncDelta(i);
        if (d > 0)      sEncDir[i] = "CW";
        else if (d < 0) sEncDir[i] = "CCW";
    }

    // LED mirror: only the 16 step buttons have a correlated LED
#if LED_SELF_TEST
    uint16_t ledMask = ledSelfTestPattern();
#else
    uint16_t ledMask = (uint16_t)(sButtonsCurrent & 0xFFFF);
#endif
    if (ledMask != sLastLedMask) {
        hc595Write(ledMask);
        sLastLedMask = ledMask;
#if LED_SELF_TEST
        Serial.printf("[HWTEST] LED self-test pattern = 0x%04X\n", ledMask);
#endif
    }

    updateNoteOffs();

    if ((now - sLastFrameMs) >= kFrameMinMs) {
        sLastFrameMs = now;
        draw();
    }
}
