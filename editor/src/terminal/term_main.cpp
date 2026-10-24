// Terminal machine: the PaperS3 as an e-ink monitor for a Raspberry Pi's
// Linux console.
//
// The keyboard is on the Pi and types into its own console (tty1); the Pi
// mirrors what that console shows (/dev/vcsu + /dev/vcsa) to this board over
// USB serial, one changed row at a time (see term_proto.h and
// terminal-host/eink_term.py). All terminal emulation happens in the Linux
// kernel, so this side is only a character grid, a cursor and a refresh
// policy that suits e-ink.
//
// The USB serial port IS the data channel: nothing in this firmware may print
// logs to it. The project's Logging library redefines `Serial` as a log
// writer (MySerialImpl), so the link goes through the USB-Serial-JTAG CDC
// object itself, `usbLink` below.
//
// Holding a finger on the screen for 3 s returns to the reader in ota_0, the
// same way MicroBASIC's READER button does.

#include <Arduino.h>
#include <BoardConfig.h>
#include <EpdFont.h>
#include <EpdFontFamily.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <InputManager.h>
#include <builtinFonts/unscii_11x22_term.h>
#include <builtinFonts/notosans_14_regular.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>

#include <cstring>

#include "../ota_apps.h"
#include "term_proto.h"

namespace {

constexpr int PANEL_W = 960;
constexpr int PANEL_H = 540;
constexpr int MAX_ROWS = 24;
constexpr int MAX_COLS = 80;
constexpr int CELL_W = 11;
constexpr int CELL_H = 22;
constexpr int GRID_X = (PANEL_W - MAX_COLS * CELL_W) / 2;  // 40
constexpr int GRID_Y = (PANEL_H - MAX_ROWS * CELL_H) / 2;  // 6

constexpr int FONT_TERM = -2000000101;
constexpr int FONT_MSG = -2000000102;

// Refresh policy. A burst of output (a command printing many lines) arrives
// as several batches; waiting for a short quiet gap paints it once instead
// of once per batch, and the minimum interval keeps a scrolling program from
// queuing refreshes faster than the panel can show them. Fast refreshes
// leave ghosting behind, so every FAST_BEFORE_CLEAN of them is followed by
// one HALF refresh, which also happens once the screen has sat idle.
constexpr uint32_t QUIET_MS = 60;
constexpr uint32_t MIN_INTERVAL_MS = 300;
constexpr int FAST_BEFORE_CLEAN = 40;
constexpr uint32_t CLEAN_AFTER_IDLE_MS = 8000;

constexpr uint32_t HELLO_EVERY_MS = 2000;
constexpr uint32_t LINK_SILENT_MS = 15000;  // the Pi sends FLUSH every 5 s
constexpr uint32_t EXIT_HOLD_MS = 3000;

HWCDC& usbLink = HWCDCSerial;
GfxRenderer renderer(display);
InputManager input;
FontDecompressor fontDecompressor;
FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getSdCardFonts());
EpdFont termFont(&unscii_11x22_term);
EpdFontFamily termFamily(&termFont);
EpdFont msgFont(&notosans_14_regular);
EpdFontFamily msgFamily(&msgFont);

struct Cell {
  uint16_t cp;
  uint8_t attr;
};

Cell grid[MAX_ROWS][MAX_COLS];
int rows = MAX_ROWS, cols = MAX_COLS;
int cursorRow = 0, cursorCol = 0;

bool haveScreen = false;   // a SIZE has arrived since boot or since the link went quiet
bool needFull = true;      // the first paint over a message screen is a full refresh
bool dirty = false;
uint32_t lastChangeMs = 0, lastRefreshMs = 0, lastFrameMs = 0, lastHelloMs = 0;
int fastSinceClean = 0;
bool cleanPending = false;

// --- Frames out ---

void sendFrame(uint8_t type, const uint8_t* payload, uint16_t len) {
  uint8_t head[5] = {term_proto::SYNC0, term_proto::SYNC1, type, uint8_t(len & 0xFF), uint8_t(len >> 8)};
  uint8_t sum = type + head[3] + head[4];
  for (uint16_t i = 0; i < len; i++) sum += payload[i];
  usbLink.write(head, sizeof(head));
  if (len) usbLink.write(payload, len);
  usbLink.write(&sum, 1);
}

void sendHello() {
  const uint8_t p[3] = {MAX_ROWS, MAX_COLS, term_proto::VERSION};
  sendFrame(term_proto::HELLO, p, sizeof(p));
  lastHelloMs = millis();
}

// --- Frames in ---

void clearGrid() {
  for (auto& row : grid)
    for (auto& c : row) c = {' ', 0x07};
}

void onFrame(uint8_t type, const uint8_t* p, uint16_t len) {
  lastFrameMs = millis();
  switch (type) {
    case term_proto::SIZE:
      if (len < 2) return;
      rows = min<int>(p[0], MAX_ROWS);
      cols = min<int>(p[1], MAX_COLS);
      clearGrid();
      haveScreen = true;
      break;
    case term_proto::ROW: {
      if (len < 1 || p[0] >= rows) return;
      Cell* row = grid[p[0]];
      const int n = min<int>((len - 1) / term_proto::CELL_BYTES, cols);
      for (int c = 0; c < n; c++) {
        const uint8_t* q = p + 1 + c * term_proto::CELL_BYTES;
        row[c] = {uint16_t(q[0] | (q[1] << 8)), q[2]};
      }
      break;
    }
    case term_proto::CURSOR:
      if (len < 2) return;
      cursorRow = min<int>(p[0], rows - 1);
      cursorCol = min<int>(p[1], cols - 1);
      break;
    case term_proto::FLUSH:
      return;  // keepalive or end of batch; the quiet gap does the rest
    default:
      return;
  }
  dirty = true;
  lastChangeMs = millis();
}

// Byte-at-a-time parser: hunts SYNC0 SYNC1, then reads type, length, payload
// and checksum. Anything that does not add up is dropped and the hunt resumes.
void pollSerial() {
  static enum { S0, S1, TYPE, LEN0, LEN1, BODY, SUM } st = S0;
  static uint8_t type, sum;
  static uint16_t len, got;
  static uint8_t buf[term_proto::MAX_PAYLOAD];

  while (usbLink.available() > 0) {
    const uint8_t b = usbLink.read();
    switch (st) {
      case S0: if (b == term_proto::SYNC0) st = S1; break;
      case S1: st = (b == term_proto::SYNC1) ? TYPE : (b == term_proto::SYNC0 ? S1 : S0); break;
      case TYPE: type = b; sum = b; st = LEN0; break;
      case LEN0: len = b; sum += b; st = LEN1; break;
      case LEN1:
        len |= uint16_t(b) << 8;
        sum += b;
        got = 0;
        st = len > sizeof(buf) ? S0 : (len ? BODY : SUM);
        break;
      case BODY:
        buf[got++] = b;
        sum += b;
        if (got == len) st = SUM;
        break;
      case SUM:
        if (b == sum) onFrame(type, buf, len);
        st = S0;
        break;
    }
  }
}

// --- Painting ---

// Reverse video in the Linux console swaps the colours, so a cell is drawn
// inverted when its background is brighter than its foreground. Colour on
// black (ls --color, syntax highlighting) stays normal black on white.
int luma(int vga) {
  static const uint8_t base[8] = {0, 11, 59, 70, 30, 41, 60, 85};  // black blue green cyan red magenta brown grey
  return base[vga & 7] + ((vga & 8) ? 15 : 0);
}

bool inverted(uint8_t attr) { return luma((attr >> 4) & 7) > luma(attr & 0x0F); }

int putUtf8(uint16_t cp, char* out) {
  if (cp < 0x20) cp = ' ';
  if (cp < 0x80) { out[0] = char(cp); return 1; }
  if (cp < 0x800) { out[0] = char(0xC0 | (cp >> 6)); out[1] = char(0x80 | (cp & 0x3F)); return 2; }
  out[0] = char(0xE0 | (cp >> 12));
  out[1] = char(0x80 | ((cp >> 6) & 0x3F));
  out[2] = char(0x80 | (cp & 0x3F));
  return 3;
}

void drawGrid() {
  renderer.clearScreen();
  char text[MAX_COLS * 3 + 1];
  for (int r = 0; r < rows; r++) {
    const int y = GRID_Y + r * CELL_H;
    int c = 0;
    // Draw runs of cells that share the same normal/inverted state, so a
    // whole plain row is one drawText call.
    while (c < cols) {
      const bool inv = inverted(grid[r][c].attr) != (r == cursorRow && c == cursorCol);
      int end = c, n = 0;
      while (end < cols && (inverted(grid[r][end].attr) != (r == cursorRow && end == cursorCol)) == inv) {
        n += putUtf8(grid[r][end].cp, text + n);
        end++;
      }
      text[n] = '\0';
      const int x = GRID_X + c * CELL_W;
      if (inv) renderer.fillRect(x, y, (end - c) * CELL_W, CELL_H, true);
      renderer.drawText(FONT_TERM, x, y, text, !inv);
      c = end;
    }
  }
}

void paint(HalDisplay::RefreshMode mode) {
  drawGrid();
  renderer.displayBuffer(mode);
  lastRefreshMs = millis();
  dirty = false;
}

void showMessage(const char* line1, const char* line2) {
  renderer.clearScreen();
  renderer.drawText(FONT_MSG, 60, 200, line1);
  if (line2) renderer.drawText(FONT_MSG, 60, 250, line2);
  renderer.drawText(FONT_MSG, 60, 440, "Hold a finger on the screen for 3 s to return to the reader.");
  renderer.displayBuffer(HalDisplay::FULL_REFRESH);
}

void maybeRefresh() {
  const uint32_t now = millis();
  if (dirty && now - lastChangeMs >= QUIET_MS && now - lastRefreshMs >= MIN_INTERVAL_MS) {
    if (needFull) {
      paint(HalDisplay::FULL_REFRESH);
      needFull = false;
      fastSinceClean = 0;
      cleanPending = false;
    } else if (fastSinceClean >= FAST_BEFORE_CLEAN) {
      paint(HalDisplay::HALF_REFRESH);
      fastSinceClean = 0;
      cleanPending = false;
    } else {
      paint(HalDisplay::FAST_REFRESH);
      fastSinceClean++;
      cleanPending = true;
    }
  } else if (!dirty && cleanPending && now - lastRefreshMs >= CLEAN_AFTER_IDLE_MS) {
    paint(HalDisplay::HALF_REFRESH);
    fastSinceClean = 0;
    cleanPending = false;
  }
}

// --- Leaving ---

void pollExitGesture() {
  input.update();
  float nx, ny;
  unsigned long heldMs = 0;
  if (!input.isTouchTapCandidate(nx, ny, heldMs) || heldMs < EXIT_HOLD_MS) return;

  OtaAppEntry apps[MAX_OTA_APPS];
  if (detectOtaApps(apps, MAX_OTA_APPS) == 0) {
    showMessage("No reader found in ota_0.", "Staying in the terminal.");
    delay(2000);
    if (haveScreen) {
      paint(HalDisplay::FULL_REFRESH);
    } else {
      showMessage("Terminal: waiting for the Pi.", nullptr);
    }
    return;
  }
  showMessage("Returning to the reader...", nullptr);
  switchToOtaApp(apps[0].partitionSubtype);
}

}  // namespace

void setup() {
  usbLink.setRxBufferSize(8192);
  usbLink.begin(115200);

  BoardConfig::holdPowerRails();
  gpio.begin();
  powerManager.begin();
  display.begin();
  renderer.begin();
  renderer.setOrientation(GfxRenderer::LandscapeCounterClockwise);

  fontDecompressor.init();
  fontCacheManager.setFontDecompressor(&fontDecompressor);
  renderer.setFontCacheManager(&fontCacheManager);
  renderer.insertFont(FONT_TERM, termFamily);
  renderer.insertFont(FONT_MSG, msgFamily);

  input.begin();
  registerOtaAppName("Terminal");

  clearGrid();
  showMessage("Terminal: waiting for the Pi.", "Connect it with USB; the Pi runs the fsp-terminal service.");
  sendHello();
}

void loop() {
  pollSerial();

  const uint32_t now = millis();
  if (haveScreen && now - lastFrameMs > LINK_SILENT_MS) {
    haveScreen = false;  // the Pi went away; ask again until it answers
    needFull = true;
    showMessage("Terminal: lost the Pi.", "Waiting for it to come back...");
  }
  if (!haveScreen && now - lastHelloMs >= HELLO_EVERY_MS) sendHello();

  if (haveScreen) maybeRefresh();
  pollExitGesture();
  delay(5);
}
