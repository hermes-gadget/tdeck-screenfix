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
  #define PHASE_BARS_S     20    // scrolling colour bars
#endif
#ifndef PHASE_CHECKER_S
  #define PHASE_CHECKER_S  20    // smoothly scrolling checkerboard
#endif
#ifndef PHASE_SWEEP_S
  #define PHASE_SWEEP_S    30    // bar sweeps (horizontal + vertical)
#endif
#ifndef PHASE_NOISE_S
  #define PHASE_NOISE_S    20    // smoothly scrolling colour noise
#endif

#define FRAME_INTERVAL_MS 40     // 25 fps; a full RGB565 frame needs >= 31 ms at 40 MHz

// ---------------------------------------------------------------------------

SPIClass displaySPI(FSPI);
Adafruit_ST7789 tft(&displaySPI, PIN_TFT_CS, PIN_TFT_DC, PIN_TFT_RST);

const uint16_t SCREEN_W = 320;   // after setRotation(3): 320 x 240
const uint16_t SCREEN_H = 240;

const uint16_t HUE_SCROLL_PX_PER_S = 20;
const uint16_t BARS_SCROLL_PX_PER_S = 32;
const uint16_t CHECKER_SCROLL_X_PX_PER_S = 24;
const uint16_t CHECKER_SCROLL_Y_PX_PER_S = 16;
const uint16_t SWEEP_SPEED_PX_PER_S = 90;
const uint16_t NOISE_SCROLL_X_PX_PER_S = 18;
const uint16_t NOISE_SCROLL_Y_PX_PER_S = 11;

const int16_t SWEEP_BAR_SIZE = 40;
const uint16_t CHECKER_CELL_W = SCREEN_W / 8;
const uint16_t CHECKER_CELL_H = SCREEN_H / 8;
const uint16_t NOISE_CELL_SIZE = 16;
const int16_t INVALID_POSITION = -32768;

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
static bool      phaseInitDone = false;
static int16_t   lastPatternOffset = INVALID_POSITION;
static int16_t   lastSweepPosition = INVALID_POSITION;
static uint32_t  noiseSeed = 0;

static uint16_t scanlineA[SCREEN_W];
static uint16_t scanlineB[SCREEN_W];

// -- colour helpers ---------------------------------------------------------

struct Rgb888 {
  uint8_t r;
  uint8_t g;
  uint8_t b;
};

static Rgb888 hsv888(uint8_t h, uint8_t s, uint8_t v) {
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
  return { r, g, b };
}

static uint16_t rgb565(const Rgb888& rgb) {
  return tft.color565(rgb.r, rgb.g, rgb.b);
}

static uint16_t hsv565(uint8_t h, uint8_t s, uint8_t v) {
  return rgb565(hsv888(h, s, v));
}

static uint8_t lerpChannel(uint8_t a, uint8_t b, uint8_t fraction) {
  uint16_t inverse = 256U - fraction;
  return (uint8_t)(((uint16_t)a * inverse + (uint16_t)b * fraction) >> 8);
}

static Rgb888 lerpRgb(const Rgb888& a, const Rgb888& b, uint8_t fraction) {
  return {
    lerpChannel(a.r, b.r, fraction),
    lerpChannel(a.g, b.g, fraction),
    lerpChannel(a.b, b.b, fraction)
  };
}

static Rgb888 noiseAnchor(uint32_t x, uint32_t y) {
  uint32_t hash = noiseSeed ^ (x * 0x9E3779B1UL) ^ (y * 0x85EBCA77UL);
  hash ^= hash >> 16;
  hash *= 0x7FEB352DUL;
  hash ^= hash >> 15;
  hash *= 0x846CA68BUL;
  hash ^= hash >> 16;
  return hsv888((uint8_t)(hash >> 24), 224, 255);
}

// -- phase drawing ----------------------------------------------------------

static void drawSolid(uint16_t color) {
  tft.fillScreen(color);
}

static void drawHueFrame(uint32_t elapsedMs) {
  uint16_t offset = (uint16_t)(((uint64_t)elapsedMs * HUE_SCROLL_PX_PER_S /
                                1000U) % SCREEN_W);
  for (uint16_t x = 0; x < SCREEN_W; x++) {
    uint8_t hue = (uint8_t)((((uint32_t)x + offset) * 256U / SCREEN_W) & 0xFFU);
    scanlineA[x] = hsv565(hue, 255, 255);
  }

  tft.startWrite();
  tft.setAddrWindow(0, 0, SCREEN_W, SCREEN_H);
  for (uint16_t y = 0; y < SCREEN_H; y++) {
    tft.writePixels(scanlineA, SCREEN_W);
  }
  tft.endWrite();
}

static const uint16_t BAR_COLORS[8] = {
  ST77XX_WHITE, ST77XX_RED, ST77XX_GREEN, ST77XX_BLUE,
  ST77XX_CYAN,  ST77XX_MAGENTA, ST77XX_YELLOW, ST77XX_BLACK
};

static uint8_t barColorIndexAt(uint16_t x, uint16_t offset) {
  const uint16_t barW = SCREEN_W / 8;
  uint16_t patternX = (uint16_t)((x + SCREEN_W - offset) % SCREEN_W);
  return (uint8_t)(patternX / barW);
}

static void drawBars(uint16_t offset, bool fullRedraw) {
  if (!fullRedraw && offset == (uint16_t)lastPatternOffset) return;

  int16_t runStart = -1;
  uint16_t runColor = 0;

  tft.startWrite();
  for (uint16_t x = 0; x <= SCREEN_W; x++) {
    bool changed = false;
    uint16_t newColor = 0;
    if (x < SCREEN_W) {
      uint8_t newIndex = barColorIndexAt(x, offset);
      newColor = BAR_COLORS[newIndex];
      changed = fullRedraw ||
                newIndex != barColorIndexAt(x, (uint16_t)lastPatternOffset);
    }

    if (runStart >= 0 && (!changed || newColor != runColor)) {
      tft.writeFillRect(runStart, 0, (int16_t)x - runStart, SCREEN_H, runColor);
      runStart = -1;
    }
    if (changed && runStart < 0) {
      runStart = (int16_t)x;
      runColor = newColor;
    }
  }
  tft.endWrite();
  lastPatternOffset = (int16_t)offset;
}

static void drawChecker(uint32_t elapsedMs) {
  uint16_t offsetX = (uint16_t)(((uint64_t)elapsedMs * CHECKER_SCROLL_X_PX_PER_S /
                                 1000U) % (2U * CHECKER_CELL_W));
  uint16_t offsetY = (uint16_t)(((uint64_t)elapsedMs * CHECKER_SCROLL_Y_PX_PER_S /
                                 1000U) % (2U * CHECKER_CELL_H));

  for (uint16_t x = 0; x < SCREEN_W; x++) {
    bool oddColumn = (((x + offsetX) / CHECKER_CELL_W) & 1U) != 0;
    scanlineA[x] = oddColumn ? ST77XX_BLACK : ST77XX_WHITE;
    scanlineB[x] = oddColumn ? ST77XX_WHITE : ST77XX_BLACK;
  }

  tft.startWrite();
  tft.setAddrWindow(0, 0, SCREEN_W, SCREEN_H);
  for (uint16_t y = 0; y < SCREEN_H; y++) {
    bool oddRow = (((y + offsetY) / CHECKER_CELL_H) & 1U) != 0;
    tft.writePixels(oddRow ? scanlineB : scanlineA, SCREEN_W);
  }
  tft.endWrite();
}

static int16_t sweepPosition(uint32_t elapsedMs, uint16_t screenExtent) {
  uint32_t distance = (uint32_t)(((uint64_t)elapsedMs * SWEEP_SPEED_PX_PER_S) /
                                 1000U);
  return (int16_t)(distance % (screenExtent + SWEEP_BAR_SIZE)) - SWEEP_BAR_SIZE;
}

static void drawSweepH(uint32_t elapsedMs, bool initialise) {
  int16_t y = sweepPosition(elapsedMs, SCREEN_H);

  tft.startWrite();
  if (initialise) {
    tft.writeFillRect(0, 0, SCREEN_W, SCREEN_H, ST77XX_BLACK);
    tft.writeFillRect(0, y, SCREEN_W, SWEEP_BAR_SIZE, ST77XX_WHITE);
  } else if (y != lastSweepPosition) {
    int16_t delta = y - lastSweepPosition;
    if (delta > 0 && delta < SWEEP_BAR_SIZE) {
      tft.writeFillRect(0, lastSweepPosition, SCREEN_W, delta, ST77XX_BLACK);
      tft.writeFillRect(0, lastSweepPosition + SWEEP_BAR_SIZE,
                        SCREEN_W, delta, ST77XX_WHITE);
    } else {
      tft.writeFillRect(0, lastSweepPosition, SCREEN_W,
                        SWEEP_BAR_SIZE, ST77XX_BLACK);
      tft.writeFillRect(0, y, SCREEN_W, SWEEP_BAR_SIZE, ST77XX_WHITE);
    }
  }
  tft.endWrite();
  lastSweepPosition = y;
}

static void drawSweepV(uint32_t elapsedMs, bool initialise) {
  int16_t x = sweepPosition(elapsedMs, SCREEN_W);

  tft.startWrite();
  if (initialise) {
    tft.writeFillRect(0, 0, SCREEN_W, SCREEN_H, ST77XX_BLACK);
    tft.writeFillRect(x, 0, SWEEP_BAR_SIZE, SCREEN_H, ST77XX_WHITE);
  } else if (x != lastSweepPosition) {
    int16_t delta = x - lastSweepPosition;
    if (delta > 0 && delta < SWEEP_BAR_SIZE) {
      tft.writeFillRect(lastSweepPosition, 0, delta, SCREEN_H, ST77XX_BLACK);
      tft.writeFillRect(lastSweepPosition + SWEEP_BAR_SIZE, 0,
                        delta, SCREEN_H, ST77XX_WHITE);
    } else {
      tft.writeFillRect(lastSweepPosition, 0, SWEEP_BAR_SIZE,
                        SCREEN_H, ST77XX_BLACK);
      tft.writeFillRect(x, 0, SWEEP_BAR_SIZE, SCREEN_H, ST77XX_WHITE);
    }
  }
  tft.endWrite();
  lastSweepPosition = x;
}

static void drawNoiseFrame(uint32_t elapsedMs) {
  const uint32_t cellSizeFp = (uint32_t)NOISE_CELL_SIZE << 8;
  uint64_t scrollXFp = (uint64_t)elapsedMs * NOISE_SCROLL_X_PX_PER_S * 256U /
                       1000U;
  uint64_t scrollYFp = (uint64_t)elapsedMs * NOISE_SCROLL_Y_PX_PER_S * 256U /
                       1000U;

  tft.startWrite();
  tft.setAddrWindow(0, 0, SCREEN_W, SCREEN_H);
  for (uint16_t y = 0; y < SCREEN_H; y++) {
    uint64_t worldYFp = ((uint64_t)y << 8) + scrollYFp;
    uint32_t cellY = (uint32_t)(worldYFp / cellSizeFp);
    uint8_t fractionY = (uint8_t)((worldYFp % cellSizeFp) / NOISE_CELL_SIZE);
    uint32_t cachedCellX = 0xFFFFFFFFUL;
    Rgb888 topLeft = { 0, 0, 0 };
    Rgb888 topRight = { 0, 0, 0 };
    Rgb888 bottomLeft = { 0, 0, 0 };
    Rgb888 bottomRight = { 0, 0, 0 };

    for (uint16_t x = 0; x < SCREEN_W; x++) {
      uint64_t worldXFp = ((uint64_t)x << 8) + scrollXFp;
      uint32_t cellX = (uint32_t)(worldXFp / cellSizeFp);
      if (cellX != cachedCellX) {
        cachedCellX = cellX;
        topLeft = noiseAnchor(cellX, cellY);
        topRight = noiseAnchor(cellX + 1U, cellY);
        bottomLeft = noiseAnchor(cellX, cellY + 1U);
        bottomRight = noiseAnchor(cellX + 1U, cellY + 1U);
      }

      uint8_t fractionX = (uint8_t)((worldXFp % cellSizeFp) / NOISE_CELL_SIZE);
      Rgb888 top = lerpRgb(topLeft, topRight, fractionX);
      Rgb888 bottom = lerpRgb(bottomLeft, bottomRight, fractionX);
      scanlineA[x] = rgb565(lerpRgb(top, bottom, fractionY));
    }
    tft.writePixels(scanlineA, SCREEN_W);
  }
  tft.endWrite();
}

// -- phase machinery --------------------------------------------------------

static void enterPhase(uint8_t idx, uint32_t now) {
  phaseIdx      = idx;
  phaseStartMs  = now;
  lastFrameMs   = now - FRAME_INTERVAL_MS;  // draw the first frame immediately
  phaseInitDone = false;
  lastPatternOffset = INVALID_POSITION;
  lastSweepPosition = INVALID_POSITION;
  Serial.printf("[screenfix] phase %u/%u: %s (%lus) — uptime %lus\n",
                idx + 1, P_COUNT, PHASES[idx].name,
                (unsigned long)PHASES[idx].seconds,
                (unsigned long)(phaseStartMs / 1000));
}

static void runPhaseFrame(uint32_t elapsedMs) {
  switch (phaseIdx) {
    case P_WHITE: if (!phaseInitDone) { drawSolid(ST77XX_WHITE); phaseInitDone = true; } break;
    case P_RED:   if (!phaseInitDone) { drawSolid(ST77XX_RED);   phaseInitDone = true; } break;
    case P_GREEN: if (!phaseInitDone) { drawSolid(ST77XX_GREEN); phaseInitDone = true; } break;
    case P_BLUE:  if (!phaseInitDone) { drawSolid(ST77XX_BLUE);  phaseInitDone = true; } break;
    case P_BLACK: if (!phaseInitDone) { drawSolid(ST77XX_BLACK); phaseInitDone = true; } break;

    case P_HUE:
      drawHueFrame(elapsedMs);
      phaseInitDone = true;
      break;

    case P_BARS: {
      uint16_t offset = (uint16_t)(((uint64_t)elapsedMs * BARS_SCROLL_PX_PER_S /
                                    1000U) % SCREEN_W);
      drawBars(offset, !phaseInitDone);
      phaseInitDone = true;
      break;
    }

    case P_CHECKER:
      drawChecker(elapsedMs);
      phaseInitDone = true;
      break;

    case P_SWEEP_H:
      drawSweepH(elapsedMs, !phaseInitDone);
      phaseInitDone = true;
      break;

    case P_SWEEP_V:
      drawSweepV(elapsedMs, !phaseInitDone);
      phaseInitDone = true;
      break;

    case P_NOISE:
      drawNoiseFrame(elapsedMs);
      phaseInitDone = true;
      break;
  }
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

  noiseSeed = esp_random();
  enterPhase(0, millis());
}

void loop() {
  esp_task_wdt_reset();

  uint32_t now = millis();
  uint32_t elapsedMs = now - phaseStartMs;  // unsigned subtraction is wrap-safe
  if (elapsedMs >= PHASES[phaseIdx].seconds * 1000UL) {
    uint8_t next = (phaseIdx + 1) % P_COUNT;
    if (next == 0) {
      Serial.printf("[screenfix] full cycle complete (%lus) — repeating\n",
                    (unsigned long)(PHASES[phaseIdx].seconds));
    }
    enterPhase(next, now);
    return;
  }

  if (now - lastFrameMs >= FRAME_INTERVAL_MS) {
    lastFrameMs = now;
    runPhaseFrame(elapsedMs);
  }
}
