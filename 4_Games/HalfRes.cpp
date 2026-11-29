#include "HalfRes.h"
#include <string.h>
#include <esp_heap_caps.h>

namespace HalfRes {

static uint16_t *s_rows = nullptr; // 16 portrait rows, in fast internal RAM while a game runs

#ifndef PC_SIM
static Arduino_ESP32QSPI *s_bus = nullptr;
static uint16_t *s_dma[2] = {nullptr, nullptr}; // 8 portrait rows each, panel byte order
static const int DROWS = 8;
void setFastBus(Arduino_ESP32QSPI *bus) { s_bus = bus; }
Arduino_ESP32QSPI *fastBus() { return s_bus; }

// One frame column -> two identical portrait rows, bytes swapped for the bus.
static inline void fillRows(uint16_t *d, const uint16_t *col, bool flipped) {
  uint32_t *o = (uint32_t *)d;
  if (flipped) {
    for (int ly = FH - 1; ly >= 0; ly--) {
      uint32_t p = col[ly * FW];
      p = ((p >> 8) | (p << 8)) & 0xffff;
      *o++ = p | (p << 16);
    }
  } else {
    for (int ly = 0; ly < FH; ly++) {
      uint32_t p = col[ly * FW];
      p = ((p >> 8) | (p << 8)) & 0xffff;
      *o++ = p | (p << 16);
    }
  }
  memcpy(d + H, d, H * 2);
}

static bool presentFast(Arduino_GFX *panel, bool flipped, const uint16_t *frame) {
  if (!s_bus) return false;
  if (!s_dma[0]) {
    for (int k = 0; k < 2; k++) s_dma[k] = (uint16_t *)heap_caps_malloc(DROWS * H * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    // No room this time: the slow way for this frame. The bus itself stays
    // known (other games send through it their own way, and it is tried
    // again next frame).
    if (!s_dma[0] || !s_dma[1]) { heap_caps_free(s_dma[0]); heap_caps_free(s_dma[1]); s_dma[0] = s_dma[1] = nullptr; return false; }
  }
  Arduino_TFT *tft = static_cast<Arduino_TFT *>(panel);
  tft->startWrite();
  tft->writeAddrWindow(0, 0, H, W);
  s_bus->pixelsBegin();
  int k = 0;
  for (int py0 = 0; py0 < W; py0 += DROWS, k ^= 1) {
    uint16_t *rows = s_dma[k];
    for (int r = 0; r < DROWS; r += 2) {
      int py = py0 + r;
      int lx = flipped ? py / 2 : (W - 1 - py) / 2;
      fillRows(rows + r * H, frame + lx, flipped);
    }
    s_bus->pixelsQueue(rows, DROWS * H); // goes out while the next is filled
  }
  s_bus->pixelsEnd();
  tft->endWrite();
  return true;
}
#endif

void release() {
  heap_caps_free(s_rows);
  s_rows = nullptr;
#ifndef PC_SIM
  heap_caps_free(s_dma[0]); heap_caps_free(s_dma[1]);
  s_dma[0] = s_dma[1] = nullptr;
#endif
}

// Each frame column becomes two identical portrait rows of 280 pixels, each
// pixel doubled; rows go out in batches of 16 to keep the bus busy.
void present(Arduino_GFX *panel, bool flipped, const uint16_t *frame) {
#ifndef PC_SIM
  if (presentFast(panel, flipped, frame)) return;
#endif
  if (!s_rows) s_rows = (uint16_t *)heap_caps_malloc(16 * H * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!s_rows) s_rows = (uint16_t *)heap_caps_malloc(16 * H * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_rows) return;
  uint16_t *rows = s_rows;
  const int PW = H; // portrait row length, 280
  for (int py0 = 0; py0 < W; py0 += 16) {
    int n = W - py0 < 16 ? W - py0 : 16; // 456 isn't a multiple of 16: the last batch is 8
    for (int r = 0; r < n; r += 2) {
      int py = py0 + r;
      int lx = flipped ? py / 2 : (W - 1 - py) / 2;
      uint16_t *d = rows + r * PW;
      const uint16_t *col = frame + lx;
      if (flipped) {
        // portrait px -> landscape y = 279 - px
        for (int ly = FH - 1; ly >= 0; ly--) {
          uint16_t p = col[ly * FW];
          *d++ = p;
          *d++ = p;
        }
      } else {
        for (int ly = 0; ly < FH; ly++) {
          uint16_t p = col[ly * FW];
          *d++ = p;
          *d++ = p;
        }
      }
      memcpy(rows + (r + 1) * PW, rows + r * PW, PW * 2);
    }
    panel->draw16bitRGBBitmap(0, py0, rows, PW, n);
  }
}

} // namespace HalfRes
