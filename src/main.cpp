/**
 * tdeck-screenfix — display retention fixer for the LILYGO T-Deck
 *
 * Standalone firmware that keeps the ST7789 panel powered on 24/7 and cycles
 * through burn-in / image-retention clearing patterns forever. Flash it, plug
 * the T-Deck in, and leave it running.
 *
 * Pins from the official LilyGO T-Deck reference (TDECK_PINS.h):
 *   TFT_CS 12, TFT_DC 11, TFT_BACKLIGHT 42, SPI_SCK 40, SPI_MOSI 41,
 *   PERI_POWERON 10 (must be HIGH for the display), RST not connected.
 */

#include <Arduino.h>
#include <Adafruit_ST7789.h>
#include <esp_pm.h>
#include <esp_sleep.h>
#include <esp_task_wdt.h>

// ---------------------------------------------------------------------------
// Configuration — override any of these with build flags if you want
// ---------------------------------------------------------------------------
#ifndef PIN_TFT_CS
  #define PIN_TFT_CS      12
#endif
#ifndef PIN_TFT_DC
  #define PIN_TFT_DC      11
#endif
#ifndef PIN_TFT_BL
  #define PIN_TFT_BL      42
#endif
#ifndef PIN_TFT_RST
  #define PIN_TFT_RST     (-1)   // not connected — software reset only
#endif
#ifndef PIN_TFT_SCLK
  #define PIN_TFT_SCLK    40
#endif
#ifndef PIN_TFT_MOSI
  #define PIN_TFT_MOSI    41
#endif
#ifndef PIN_PERIPH_PWR
  #define PIN_PERIPH_PWR  10     // peripheral power rail (must be HIGH for the display)
#endif

// Phase durations in seconds
#ifndef PHASE_SOLID_S
  #define PHASE_SOLID_S    20    // each solid colour (white/red/green/blue/black)
#endif
#ifndef PHASE_HUE_S
  #define PHASE_HUE_S      30    // scrolling hue gradient
#endif
#ifndef PHASE_BARS_S
  #define PHASE_BARS_S     20    // static colour bars
#endif
#ifndef PHASE_CHECKER_S
  #define PHASE_CHECKER_S  20    // checkerboard, inverting every second
#endif
#ifndef PHASE_SWEEP_S
  #define PHASE_SWEEP_S    30    // bar sweeps (horizontal + vertical)
#endif
#ifndef PHASE_NOISE_S
  #define PHASE_NOISE_S    20    // random colour static
#endif

#define FRAME_INTERVAL_MS 15     // pacing between draw steps (keeps loopTask WDT happy)

// ---------------------------------------------------------------------------

SPIClass displaySPI(FSPI);
Adafruit_ST7789 tft(&displaySPI, PIN_TFT_CS, PIN_TFT_DC, PIN_TFT_RST);

const uint16_t SCREEN_W = 320;   // after setRotation(3): 320 x 240
const uint16_t SCREEN_H = 240;

enum Phase {
  P_WHITE, P_RED, P_GREEN, P_BLUE, P_BLACK,
  P_HUE, P_BARS, P_CHECKER, P_SWEEP_H, P_SWEEP_V, P_NOISE,
  P_COUNT
};

struct PhaseDef {
  const char* name;
  uint32_t seconds;
};

const PhaseDef PHASES[P_COUNT] = {
  { "solid white",      PHASE_SOLID_S   },
  { "solid red",        PHASE_SOLID_S   },
  { "solid green",      PHASE_SOLID_S   },
  { "solid blue",       PHASE_SOLID_S   },
  { "solid black",      PHASE_SOLID_S   },
  { "hue sweep",        PHASE_HUE_S     },
  { "colour bars",      PHASE_BARS_S    },
  { "checkerboard",     PHASE_CHECKER_S },
  { "sweep horizontal", PHASE_SWEEP_S   },
  { "sweep vertical",   PHASE_SWEEP_S   },
  { "colour noise",     PHASE_NOISE_S   },
};

static uint8_t   phaseIdx      = 0;
static uint32_t  phaseStartMs  = 0;
static uint32_t  lastFrameMs   = 0;
static int32_t   frameCount    = 0;
static bool      phaseInitDone = false;
static uint32_t  lastFlipSec   = 0;

// -- colour helpers ---------------------------------------------------------

static uint16_t hsv565(uint8_t h, uint8_t s, uint8_t v) {
  uint8_t region    = h / 43;
  uint8_t remainder = (h - region * 43) * 6;
  uint8_t p = (uint8_t)((v * (255 - s)) >> 8);
  uint8_t q = (uint8_t)((v * (255 - ((s * remainder) >> 8))) >> 8);
  uint8_t t = (uint8_t)((v * (255 - ((s * (255 - remainder)) >> 8))) >> 8);
  uint8_t r, g, b;
  switch (region) {
    case 0: r = v; g = t; b = p; break;
    case 1: r = q; g = v; b = p; break;
    case 2: r = p; g = v; b = t; break;
    case 3: r = p; g = q; b = v; break;
    case 4: r = t; g = p; b = v; break;
    default: r = v; g = p; b = q; break;
  }
  return tft.color565(r, g, b);
}

// -- phase drawing ----------------------------------------------------------

static void drawSolid(uint16_t color) {
  tft.fillScreen(color);
}

static void drawHueFrame(int32_t frame) {
  const uint16_t step = 8;
  uint8_t offset = (uint8_t)(frame * 2);
  for (uint16_t x = 0; x < SCREEN_W; x += step) {
    uint8_t hue = (uint8_t)((x * 255U / SCREEN_W) + offset);
    tft.fillRect(x, 0, step, SCREEN_H, hsv565(hue, 255, 255));
  }
}

static void drawBars() {
  static const uint16_t colors[8] = {
    ST77XX_WHITE, ST77XX_RED, ST77XX_GREEN, ST77XX_BLUE,
    ST77XX_CYAN,  ST77XX_MAGENTA, ST77XX_YELLOW, ST77XX_BLACK
  };
  const uint16_t barW = SCREEN_W / 8;
  for (uint8_t i = 0; i < 8; i++) {
    tft.fillRect(i * barW, 0, barW, SCREEN_H, colors[i]);
  }
}

static void drawChecker(bool inverted) {
  const uint16_t cw = SCREEN_W / 8, ch = SCREEN_H / 8;
  for (uint8_t r = 0; r < 8; r++) {
    for (uint8_t c = 0; c < 8; c++) {
      bool white = ((r + c) & 1) == 0;
      if (inverted) white = !white;
      tft.fillRect(c * cw, r * ch, cw, ch, white ? ST77XX_WHITE : ST77XX_BLACK);
    }
  }
}

static void drawSweepH(int32_t frame) {
  const int16_t barH = 40, step = 8;
  tft.fillScreen(ST77XX_BLACK);
  int16_t y = (int16_t)(((frame * step) % (SCREEN_H + 2 * barH)) - barH);
  tft.fillRect(0, y, SCREEN_W, barH, ST77XX_WHITE);
}

static void drawSweepV(int32_t frame) {
  const int16_t barW = 40, step = 8;
  tft.fillScreen(ST77XX_BLACK);
  int16_t x = (int16_t)(((frame * step) % (SCREEN_W + 2 * barW)) - barW);
  tft.fillRect(x, 0, barW, SCREEN_H, ST77XX_WHITE);
}

static void drawNoiseFrame() {
  uint16_t x = (uint16_t)random(0, SCREEN_W);
  uint16_t w = (uint16_t)random(4, 17);
  uint16_t y = (uint16_t)random(0, SCREEN_H);
  uint16_t c = tft.color565((uint8_t)random(256), (uint8_t)random(256), (uint8_t)random(256));
  tft.fillRect(x, y, w, 6, c);
}

// -- phase machinery --------------------------------------------------------

static void enterPhase(uint8_t idx) {
  phaseIdx      = idx;
  phaseStartMs  = millis();
  lastFrameMs   = 0;
  frameCount    = 0;
  lastFlipSec   = 0;
  phaseInitDone = false;
  Serial.printf("[screenfix] phase %u/%u: %s (%lus) — uptime %lus\n",
                idx + 1, P_COUNT, PHASES[idx].name,
                (unsigned long)PHASES[idx].seconds,
                (unsigned long)(phaseStartMs / 1000));
}

static void runPhaseFrame() {
  uint32_t elapsed = millis() - phaseStartMs;

  switch (phaseIdx) {
    case P_WHITE: if (!phaseInitDone) { drawSolid(ST77XX_WHITE); phaseInitDone = true; } break;
    case P_RED:   if (!phaseInitDone) { drawSolid(ST77XX_RED);   phaseInitDone = true; } break;
    case P_GREEN: if (!phaseInitDone) { drawSolid(ST77XX_GREEN); phaseInitDone = true; } break;
    case P_BLUE:  if (!phaseInitDone) { drawSolid(ST77XX_BLUE);  phaseInitDone = true; } break;
    case P_BLACK: if (!phaseInitDone) { drawSolid(ST77XX_BLACK); phaseInitDone = true; } break;

    case P_HUE:
      if (!phaseInitDone) phaseInitDone = true;
      drawHueFrame(frameCount);
      break;

    case P_BARS:
      if (!phaseInitDone) { drawBars(); phaseInitDone = true; }
      break;

    case P_CHECKER: {
      // flip black/white every second so no static image lingers
      uint32_t flipSec = elapsed / 1000UL;
      if (!phaseInitDone || flipSec != lastFlipSec) {
        drawChecker((flipSec & 1) == 1);
        lastFlipSec = flipSec;
      }
      phaseInitDone = true;
      break;
    }

    case P_SWEEP_H:
      if (!phaseInitDone) phaseInitDone = true;
      drawSweepH(frameCount);
      break;

    case P_SWEEP_V:
      if (!phaseInitDone) phaseInitDone = true;
      drawSweepV(frameCount);
      break;

    case P_NOISE:
      if (!phaseInitDone) phaseInitDone = true;
      drawNoiseFrame();
      break;
  }
  frameCount++;
}

// -- boot -------------------------------------------------------------------

void setup() {
  Serial.begin(115200);
  for (int i = 0; i < 10 && !Serial; i++) delay(100);  // wait briefly for USB CDC

  // Peripheral power rail — must be HIGH for the display panel/backlight
  pinMode(PIN_PERIPH_PWR, OUTPUT);
  digitalWrite(PIN_PERIPH_PWR, HIGH);

  // Backlight: on, full brightness, forever
  pinMode(PIN_TFT_BL, OUTPUT);
  digitalWrite(PIN_TFT_BL, HIGH);

  // Never sleep: display must stay on 24/7
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  esp_pm_config_esp32s3_t pm = {
    .max_freq_mhz       = 240,
    .min_freq_mhz       = 240,
    .light_sleep_enable = false
  };
  esp_pm_configure(&pm);

  // Display init — identical to the proven MeshCore T-Deck bring-up
  displaySPI.begin(PIN_TFT_SCLK, -1, PIN_TFT_MOSI, PIN_TFT_CS);
  tft.init(240, 320);          // ST7789 native portrait panel
  tft.setRotation(3);          // landscape 320x240
  tft.setSPISpeed(40e6);

  Serial.println("tdeck-screenfix v1.0.0 — display retention fixer");
  Serial.printf("panel %ux%u, backlight on, sleep disabled\n", SCREEN_W, SCREEN_H);

  // Quick sanity flash so you can see it's alive
  tft.fillScreen(ST77XX_WHITE);
  delay(400);
  tft.fillScreen(ST77XX_BLACK);
  delay(400);

  randomSeed(esp_random());
  enterPhase(0);
}

void loop() {
  esp_task_wdt_reset();

  uint32_t now = millis();
  if (now - phaseStartMs >= PHASES[phaseIdx].seconds * 1000UL) {
    uint8_t next = (phaseIdx + 1) % P_COUNT;
    if (next == 0) {
      Serial.printf("[screenfix] full cycle complete (%lus) — repeating\n",
                    (unsigned long)(PHASES[phaseIdx].seconds));
    }
    enterPhase(next);
    return;
  }

  if (now - lastFrameMs >= FRAME_INTERVAL_MS) {
    lastFrameMs = now;
    runPhaseFrame();
  }
}
