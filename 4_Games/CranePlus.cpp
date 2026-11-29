// Speed matters more than size here: every pixel of the screen goes through
// the equations below (the Arduino build compiles for size).
#pragma GCC optimize("O2")
#include "CranePlus.h"
#include "Raster.h"
#include "RunAudio.h"
#include "HalfRes.h"
#include <Arduino.h>
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <math.h>
#include <string.h>
#include <font/glcdfont.h>
#ifndef PC_SIM
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <soc/spi_struct.h>
#endif

using namespace Raster;

// Hot loops are kept as small functions of their own: inlined into one big
// one, the processor runs out of registers and spends most of every pixel
// moving values to and from the stack.
#define NOINL __attribute__((noinline))

namespace CranePlus {

// ---------------------------------------------------------------------------
// The frame, the camera, the world
// ---------------------------------------------------------------------------

// Everything in 3D draws straight into the half-resolution frame, in its
// own pixels (228 x 140).
static const int FW = HalfRes::FW, FH = HalfRes::FH;
static const float PI_F = 3.14159265f;

// The world: a 512 x 512 heightmap that wraps, one texel per world unit.
// Each texel packs its baked colour (RGB565, low 16 bits) and height
// (bits 16-23, 0..255).
static const int N = 512, MASK = N - 1;

// Scratch for making a world, the water's ripple table and the heron's
// vertices: on the heap only while the game is open (see enter), not in
// fast RAM all the time.
struct Mem {
  uint32_t hist[256];
  float line[N];
  uint16_t col[N];
  uint8_t ripple[64 * 64];
  uint8_t cshadow[64 * 64]; // cloud shadows drifting over the land
  uint8_t strata[64 * 64];
  uint8_t detail[64 * 64];
  int8_t rel[64 * 64];
  uint8_t hmax[64 * 64];    // highest ground in each 8 x 8 block and the blocks round it (whole units, rounded up)      // fine relief: the grain lit by the sun, added per pixel at full resolution  // fine grain on near ground, a quarter texel per cell  // rock layers on cliff faces: rows by height, columns by place
  float heronV[64][3];
};
static Mem *s_mem = nullptr;
static const int SEA = 72;           // the water level, in height units
static const float ZFAR = 520;       // draw distance
static const float TANF = 0.78f;     // tan of half the field of view (~76 degrees)
static const float SCALE = (FW / 2) / TANF;
static const float NEAR = 1.5f;

enum class Mode : uint8_t { Title, Story, Play, Paused, Dying, Over, Clear, Ending };

static bool s_active = false, s_exit = false;
static LandscapeGFX *s_gfx = nullptr;
static Arduino_GFX *s_panel = nullptr;
// No frame: the screen is made a band at a time and sent (see "Bands").
static const int SW = 456, SH = 280; // the screen, full resolution
static uint32_t *s_map = nullptr;
static uint32_t *s_mip1 = nullptr, *s_mip2 = nullptr; // 256 and 128 square: the map, averaged
static Preferences s_prefs;

static Mode s_mode = Mode::Title;
static float s_t = 0, s_modeT = 0, s_clock = 0;
static bool s_storySeen = false, s_auto = false;
static bool s_benchFix = false; // the bench pilot: a fixed world, seed and time step, so every build draws the same frames
static int s_wishes = 0, s_rings = 0;
static uint32_t s_best[4];
static bool s_newBest = false;
static const char *s_why = "";
static char s_note[48];
static float s_noteT = 0;
static int s_world = 0; // the world made

// The crane.
static float s_x, s_y, s_alt, s_yaw, s_bank = 0, s_vz = 0, s_speed, s_wind, s_flap = 0, s_dist = 0;
static float s_steer = 0, s_wheelSteer = 0;
static bool s_up = false, s_down = false;

// The camera (chases the crane).
struct Cam { float x, y, h, yaw, roll, horizon; };
static Cam s_cam;

// --- numbers and noise -------------------------------------------------------------

static uint32_t s_rng = 1;
static uint32_t rnd() { s_rng ^= s_rng << 13; s_rng ^= s_rng >> 17; s_rng ^= s_rng << 5; return s_rng; }
static float frand() { return (rnd() >> 8) / 16777216.0f; }
static float frange(float a, float b) { return a + (b - a) * frand(); }
static float clampf(float v, float a, float b) { return v < a ? a : v > b ? b : v; }
static float lerpf(float a, float b, float t) { return a + (b - a) * t; }
static float smooth(float a, float b, float x) { float t = clampf((x - a) / (b - a), 0, 1); return t * t * (3 - 2 * t); }
static float wrapAng(float a) { while (a > PI_F) a -= 2 * PI_F; while (a < -PI_F) a += 2 * PI_F; return a; }

static uint32_t s_seed = 1;
static float lattice(int x, int y, int salt) {
  uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + (uint32_t)salt * 2246822519u + s_seed * 3266489917u;
  h = (h ^ (h >> 13)) * 1274126177u;
  return ((h ^ (h >> 16)) & 0xffff) / 65535.0f;
}
// Value noise that tiles with the given period (a power of two, in lattice
// cells), so the map wraps seamlessly at its edges.
static float noiseP(float x, float y, int period, int salt) {
  float fx = floorf(x), fy = floorf(y);
  int x0 = (int)fx, y0 = (int)fy, m = period - 1;
  float u = x - fx, v = y - fy;
  u = u * u * (3 - 2 * u); v = v * v * (3 - 2 * v);
  int xa = x0 & m, ya = y0 & m, xb = (xa + 1) & m, yb = (ya + 1) & m;
  float a = lattice(xa, ya, salt), b = lattice(xb, ya, salt), c = lattice(xa, yb, salt), d = lattice(xb, yb, salt);
  return lerpf(lerpf(a, b, u), lerpf(c, d, u), v);
}
// Fractal sum, fbm(p) = sum 0.5^i n(2^i p) / sum 0.5^i, at map coordinates
// u, v in [0, 1).
static float fbmP(float u, float v, int cells, int oct, int salt) {
  float s = 0, amp = 0.5f, norm = 0;
  for (int i = 0; i < oct; i++) {
    s += amp * noiseP(u * cells, v * cells, cells, salt + i);
    norm += amp;
    cells *= 2;
    amp *= 0.5f;
  }
  return s / norm;
}
// Ridged multifractal (Musgrave): r = (1 - |2n - 1|)^2 per octave, each
// octave weighted by the last - sharp crests, smooth valleys.
static float ridgedP(float u, float v, int cells, int oct, int salt) {
  float s = 0, amp = 0.5f, norm = 0, w = 1;
  for (int i = 0; i < oct; i++) {
    float n = 1 - fabsf(2 * noiseP(u * cells, v * cells, cells, salt + i) - 1);
    n *= n;
    s += n * amp * w;
    norm += amp;
    w = clampf(n * 1.6f, 0, 1);
    cells *= 2;
    amp *= 0.5f;
  }
  return s / norm;
}

static inline uint16_t rgb565(float r, float g, float b) {
  int R = r > 255 ? 255 : r < 0 ? 0 : (int)r, G = g > 255 ? 255 : g < 0 ? 0 : (int)g, B = b > 255 ? 255 : b < 0 ? 0 : (int)b;
  return (uint16_t)(((R & 0xf8) << 8) | ((G & 0xfc) << 3) | (B >> 3));
}
static void unhex(uint32_t c, float &r, float &g, float &b) { r = (c >> 16) & 255; g = (c >> 8) & 255; b = c & 255; }

// --- text ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// The picture as a list
// ---------------------------------------------------------------------------
//
// White Heron+ keeps no frame. Everything drawn over the land - the heron,
// rings, lanterns, motes, boats, text - is recorded once a frame, in the
// game's half-resolution coordinates, and replayed at full resolution with
// smooth edges into each band of the screen as the band is made. These
// shadow Raster's drawing calls, so the drawing code records unchanged.

enum : uint8_t { OP_POLY, OP_LINE, OP_ELLIPSE, OP_ELLROT, OP_RECT, OP_RRECT, OP_TEXT };
struct Op { uint8_t kind, n, a, size; uint16_t c, str; int16_t x0, x1; uint32_t at; }; // x0, x1: the full-resolution columns it may touch
static const int MAXOPS = 3000, MAXF = 24000, MAXCH = 2048;
static Op *s_ops = nullptr;
static float *s_fpool = nullptr;
static char *s_cpool = nullptr;
static int s_nOps = 0, s_nF = 0, s_nCh = 0;

static void listReset() { s_nOps = s_nF = s_nCh = 0; }
static uint8_t s_hardEdges = 0; // 1: polygons keep hard edges (a mesh, whose smoothed edges would show seams)

// A new op with nf numbers, covering half-resolution [xlo, xhi] x [ylo, yhi].
static float *addOp(uint8_t kind, int nf, uint16_t c, uint8_t a, float xlo, float xhi, float ylo, float yhi) {
  if (!s_ops || s_nOps >= MAXOPS || s_nF + nf > MAXF) return nullptr;
  if (yhi < -2 || ylo > FH + 2 || xhi < -2 || xlo > FW + 2) return nullptr;
  Op &o = s_ops[s_nOps++];
  o.kind = kind; o.n = 0; o.a = a; o.size = 0; o.c = c; o.str = 0; o.at = (uint32_t)s_nF;
  o.x0 = (int16_t)clampf(floorf(xlo * 2) - 3, -1000, 1000);
  o.x1 = (int16_t)clampf(ceilf(xhi * 2) + 3, -1000, 1000);
  float *f = s_fpool + s_nF;
  s_nF += nf;
  return f;
}
static void poly(const float *xy, int n, uint16_t c, uint8_t a = 255) {
  if (n < 3 || n > 16 || !a) return;
  float lo = xy[1], hi = xy[1], xl = xy[0], xh = xy[0];
  for (int i = 1; i < n; i++) {
    lo = fminf(lo, xy[i * 2 + 1]); hi = fmaxf(hi, xy[i * 2 + 1]);
    xl = fminf(xl, xy[i * 2]); xh = fmaxf(xh, xy[i * 2]);
  }
  float *f = addOp(OP_POLY, n * 2, c, a, xl, xh, lo, hi);
  if (!f) return;
  s_ops[s_nOps - 1].n = (uint8_t)n;
  s_ops[s_nOps - 1].size = s_hardEdges;
  memcpy(f, xy, sizeof(float) * n * 2);
}
static void line(float x0, float y0, float x1, float y1, float w, uint16_t c, uint8_t a = 255) {
  if (!a) return;
  float *f = addOp(OP_LINE, 5, c, a, fminf(x0, x1) - w, fmaxf(x0, x1) + w, fminf(y0, y1) - w, fmaxf(y0, y1) + w);
  if (!f) return;
  f[0] = x0; f[1] = y0; f[2] = x1; f[3] = y1; f[4] = w;
}
static void ellipse(float cx, float cy, float rx, float ry, uint16_t c, uint8_t a = 255) {
  if (!a) return;
  float *f = addOp(OP_ELLIPSE, 4, c, a, cx - rx, cx + rx, cy - ry, cy + ry);
  if (!f) return;
  f[0] = cx; f[1] = cy; f[2] = rx; f[3] = ry;
}
static void circle(float cx, float cy, float r, uint16_t c, uint8_t a = 255) { ellipse(cx, cy, r, r, c, a); }
static void ellipseRot(float cx, float cy, float rx, float ry, float ang, uint16_t c, uint8_t a = 255) {
  if (!a) return;
  float m = fmaxf(rx, ry);
  float *f = addOp(OP_ELLROT, 5, c, a, cx - m, cx + m, cy - m, cy + m);
  if (!f) return;
  f[0] = cx; f[1] = cy; f[2] = rx; f[3] = ry; f[4] = ang;
}
static void rect(float x, float y, float w, float h, uint16_t c, uint8_t a = 255) {
  if (!a || w <= 0 || h <= 0) return;
  float *f = addOp(OP_RECT, 4, c, a, x, x + w, y, y + h);
  if (!f) return;
  f[0] = x; f[1] = y; f[2] = w; f[3] = h;
}
static void roundRect(float x, float y, float w, float h, float r, uint16_t c, uint8_t a = 255) {
  if (!a || w <= 0 || h <= 0) return;
  float *f = addOp(OP_RRECT, 5, c, a, x, x + w, y, y + h);
  if (!f) return;
  f[0] = x; f[1] = y; f[2] = w; f[3] = h; f[4] = r;
}
static int textW(const char *s, int size) { return (int)strlen(s) * 6 * size; }
// Text keeps its string; each band draws the glyph rows that fall in it.
static void txt(int x, int y, const char *s, int size, uint16_t col, bool shadow = true) {
  int len = (int)strlen(s);
  if (!s_cpool || s_nCh + len + 1 > MAXCH) return;
  float *f = addOp(OP_TEXT, 2, col, 255, (float)x, (float)(x + len * 6 * size + 1), (float)y, (float)(y + 8 * size + 1));
  if (!f) return;
  Op &o = s_ops[s_nOps - 1];
  o.size = (uint8_t)size;
  o.n = shadow ? 1 : 0;
  o.str = (uint16_t)s_nCh;
  f[0] = (float)x; f[1] = (float)y;
  memcpy(s_cpool + s_nCh, s, len + 1);
  s_nCh += len + 1;
}
static void txtC(int cx, int y, const char *s, int size, uint16_t col, bool shadow = true) { txt(cx - textW(s, size) / 2, y, s, size, col, shadow); }
static int wrapC(int cx, int y, const char *s, int maxChars, uint16_t col) {
  char line[48];
  while (*s) {
    int n = (int)strlen(s);
    if (n > maxChars) {
      n = maxChars;
      while (n > 0 && s[n] != ' ') n--;
      if (n == 0) n = maxChars;
    }
    memcpy(line, s, n);
    line[n] = 0;
    txtC(cx, y, line, 1, col);
    y += 10;
    s += n;
    while (*s == ' ') s++;
  }
  return y;
}
static void note(const char *t) { strlcpy(s_note, t, sizeof(s_note)); s_noteT = 1.8f; }

// ---------------------------------------------------------------------------
// The four worlds
// ---------------------------------------------------------------------------
//
// Each world is a seed for the same generator: how the land is shaped, what
// grows on it, what people built, and the light and air it is seen in.

struct World {
  const char *name, *line;
  // Shape: island mask threshold, fraction under water, hills, mountains,
  // terrace step (0 = none).
  float landAt, waterPct, hills, mountains, terrace;
  bool river, path, town, poplars, boats, sails;
  // Ground.
  uint32_t grassA, grassB, rockA, rockB, sand, shallow, deep, snow;
  float snowLine; // fraction of land height; above 1 = none
  // Trees: six crown colours, how thick, how big, cones or domes.
  uint32_t tree[6];
  float treeDensity, treeR, treeH;
  bool conifers;
  // Light and air.
  uint32_t skyTop, skyHorizon, haze, sun, shade, mist, cloud;
  float mistAmt, fogDensity, sunEl, sunAz, cloudAmt, reflect, ripple, lightK;
};

static const World WORLDS[4] = {
    {"Maple Hollow", "Autumn woods, a winding path",
     0.36f, 0.16f, 0.62f, 0.25f, 0, false, true, false, false, false, false,
     0x8a8a3a, 0xb09a48, 0x8a7a68, 0x6a5e52, 0xd8c8a0, 0x5a8a8a, 0x1a3a4a, 0xffffff, 9,
     {0xe8741c, 0xd8401e, 0xf2b22a, 0xb8321e, 0xf0d050, 0x7a8a30}, 0.82f, 3.0f, 2.6f, false,
     0x6c96cc, 0xe8e4dc, 0xe8dccc, 0xffd8a0, 0x5a4a6a, 0xf4ecdc, 0xffffff,
     0.14f, 1.6f, 0.22f, 2.6f, 0.35f, 0.45f, 0.5f, 1.0f},
    {"River Citadel", "A river town under its fortress",
     0.40f, 0.10f, 0.45f, 0.42f, 0, true, false, true, false, true, false,
     0x4a7630, 0x6e8a3a, 0x6a6a66, 0x505456, 0xc8c0a8, 0x6a9a9a, 0x2a4a5a, 0xffffff, 9,
     {0x355a26, 0x4a6e2c, 0x5e7a32, 0x8a7a2a, 0xa8742c, 0x2e4a24}, 0.45f, 2.8f, 2.4f, false,
     0x4a7ac8, 0xd0e2f4, 0xb8cadc, 0xfff6e0, 0x46506a, 0xdce6f0, 0xffffff,
     0.10f, 1.8f, 0.45f, 2.2f, 0.62f, 0.55f, 0.7f, 1.05f},
    {"Snow Lake", "Still water under snowy peaks",
     0.50f, 0.46f, 0.20f, 0.78f, 0, false, false, false, true, true, false,
     0x4a5a46, 0x66705a, 0x3a3e46, 0x2a2e36, 0xa8a8a0, 0x6a8098, 0x2a3a52, 0xf2f6fc, 0.18f,
     {0x1e3428, 0x24402e, 0x2a3a2c, 0x1a2a24, 0x34443a, 0x283a30}, 0.55f, 2.2f, 3.2f, true,
     0x7a90ac, 0xc8d2de, 0xb4c2d2, 0xf0f4ff, 0x3a4a6a, 0xd6dee8, 0xe8eef4,
     0.3f, 2.2f, 0.30f, 2.0f, 0.75f, 0.85f, 0.15f, 0.92f},
    {"White Cliffs", "Limestone, turquoise sea, sails",
     0.46f, 0.55f, 0.35f, 0.35f, 0.085f, false, false, false, false, false, true,
     0x6e7a40, 0x8a8a52, 0xece2c8, 0xcdbf9e, 0xf2dfb2, 0x40d4cc, 0x0a3a86, 0xffffff, 9,
     {0x4e5e30, 0x5e6a36, 0x6a6a3a, 0x445428, 0x7a7444, 0x56602e}, 0.35f, 1.6f, 1.2f, false,
     0x2e6ec0, 0xbcd8ee, 0xaecce6, 0xfffbe8, 0x4a5a80, 0xe4f0f8, 0xffffff,
     0.05f, 1.6f, 0.55f, 2.4f, 0.25f, 0.4f, 0.6f, 1.08f},
};
// The time of day relights a world: its sky, sun, shade and air. The land's
// light is baked when it is made, so each time of day is its own making.
enum Tod : uint8_t { T_DAY, T_DAWN, T_DUSK, T_NIGHT };
static const char *TOD_NAME[4] = {"midday", "dawn", "dusk", "night"};
static World s_W = WORLDS[0];
static void applyTodLight(World &w, int tod);
static const World *W = &s_W;
static uint8_t s_tod = T_DAY;

static void applyTod(World &w, int tod) {
  applyTodLight(w, tod);
  // Aerial perspective: far land takes the colour of the sky at the horizon,
  // so it meets the sky without a pale wall; low mist leans the same way.
  w.haze = mixHex(w.skyHorizon, w.skyTop, 0.12f);
  w.mist = mixHex(w.mist, w.skyHorizon, 0.45f);
}

static void applyTodLight(World &w, int tod) {
  switch (tod) {
    case T_DAWN:
      w.skyTop = mixHex(w.skyTop, 0x5a6aaa, 0.6f); w.skyHorizon = mixHex(w.skyHorizon, 0xffc4a0, 0.65f);
      w.haze = mixHex(w.haze, 0xf2c8b4, 0.55f); w.sun = 0xffcc98; w.sunEl = 0.17f;
      w.shade = mixHex(w.shade, 0x4a4880, 0.5f); w.mist = mixHex(w.mist, 0xfae2dc, 0.5f);
      w.mistAmt = fmaxf(w.mistAmt, 0.25f); w.fogDensity *= 0.75f; w.cloud = mixHex(w.cloud, 0xffd8c4, 0.6f); w.lightK *= 0.95f;
      break;
    case T_DUSK:
      w.skyTop = mixHex(w.skyTop, 0x2e3a7a, 0.7f); w.skyHorizon = mixHex(w.skyHorizon, 0xff9458, 0.75f);
      w.haze = mixHex(w.haze, 0xd8987c, 0.6f); w.sun = 0xff8a4a; w.sunEl = 0.12f;
      w.shade = mixHex(w.shade, 0x3a2858, 0.6f); w.mist = mixHex(w.mist, 0xd4a4a0, 0.5f);
      w.cloud = mixHex(w.cloud, 0xffa880, 0.65f); w.lightK *= 0.85f; w.reflect = fminf(1, w.reflect + 0.1f);
      break;
    case T_NIGHT:
      w.skyTop = 0x050818; w.skyHorizon = 0x1c2650; w.haze = 0x18203e; w.sun = 0xc8d4ff; w.sunEl = 0.5f;
      w.shade = 0x080c26; w.mist = 0x2c3456; w.cloud = 0x343e62; w.lightK *= 0.42f;
      w.grassA = mixHex(w.grassA, 0x3a4a6a, 0.3f); w.grassB = mixHex(w.grassB, 0x3a4a6a, 0.3f);
      w.reflect = fminf(1, w.reflect + 0.15f); w.cloudAmt *= 0.6f;
      break;
    default: break;
  }
}

// ---------------------------------------------------------------------------
// Making a world
// ---------------------------------------------------------------------------
//
// 1. Height: an island mask c = fbm(4 cells) -> m = smoothstep(landAt,
//    landAt + 0.16, c); land = hills fbm(16) + mountains ridged(8)^1.5,
//    optionally terraced into plateaus with cliff faces,
//    t = h/step: h' = (floor t + smoothstep(0.72, 1, frac t)) step;
//    a river where |fbm - 0.5| is small carves a channel with flat banks.
//    Remapped so `waterPct` of the map lies under water.
// 2. Classes: water, sand, ground, a path where |fbm - 0.5| < 0.007.
// 3. Things: trees stamped as domes (h = H sqrt(1 - d^2/r^2)) or cones
//    (h = H (1 - d/r)) on a jittered 4-texel grid where a density noise
//    allows; poplar rows on the shore; houses and a hilltop fortress as
//    blocks with pale walls round their edge and dark roofs inside.
// 4. Light: a sweep along each row toward the sun keeps the horizon
//    height hs = max(hs - tan(el), h); a texel below it is in shadow
//    (soft over 5 units). Lambert from height differences, ambient
//    occlusion from a 13 x 13 local mean, shadow tinted the world's shade
//    colour, sunlight its sun colour, snow only where the slope lets it lie.

static inline int heightAt(int x, int y) { return (s_map[(y & MASK) * N + (x & MASK)] >> 16) & 255; }

// Bilinear ground height (water is flat), for flying and placing things.
static float groundAt(float x, float y) {
  float fx = floorf(x), fy = floorf(y);
  int x0 = (int)fx, y0 = (int)fy;
  float u = x - fx, v = y - fy;
  float h = lerpf(lerpf(heightAt(x0, y0), heightAt(x0 + 1, y0), u), lerpf(heightAt(x0, y0 + 1), heightAt(x0 + 1, y0 + 1), u), v);
  return h < SEA ? SEA : h;
}

static void waitAsync();
static const char *s_loadTitle = nullptr, *s_loadText = nullptr; // a story card shown while a chapter is made

static bool s_loadingBg = false; // bands show the loading background, not the world
static void renderBands(bool both);

static void loadingFrame(float p) {
  if (!s_ops) return;
  listReset();
  s_loadingBg = true;
  if (s_loadTitle) {
    // A chapter: its story to read while the land is made.
    txtC(FW / 2, 10, s_loadTitle, 1, rgb565(242, 164, 40));
    wrapC(FW / 2, 26, s_loadText, 32, rgb565(244, 236, 220));
    txtC(FW / 2, FH - 26, "Folding the sky...", 1, rgb565(200, 196, 230));
    rect(44, FH - 14, FW - 88, 4, rgb(0x2a2a50));
    rect(44, FH - 14, (FW - 88) * p, 4, rgb(0xff8a6a));
  } else {
    txtC(FW / 2, 38, W->name, 2, rgb565(250, 236, 214));
    txtC(FW / 2, 60, "Folding the sky...", 1, rgb565(200, 196, 230));
    rect(44, 76, FW - 88, 4, rgb(0x2a2a50));
    rect(44, 76, (FW - 88) * p, 4, rgb(0xff8a6a));
  }
  renderBands(false); // this core only: the other may be making the world
  s_loadingBg = false;
}

// Texel classes while building: what to colour it as.
enum : uint8_t { C_WATER, C_SAND, C_GROUND, C_PATH, C_WALL, C_ROOF, C_DOME, C_TREE = 16 };

static uint8_t *s_cls = nullptr; // only while making the world

static inline void setH(int x, int y, int h) {
  uint32_t &m = s_map[(y & MASK) * N + (x & MASK)];
  m = (m & 0xffff) | ((uint32_t)(h < 0 ? 0 : h > 255 ? 255 : h) << 16);
}

// A tree: a dome or a cone of height H and radius r, crown colour k.
static void stampTree(float cx, float cy, float r, float H, uint8_t k, bool cone) {
  int base = heightAt((int)cx, (int)cy);
  for (int y = (int)(cy - r) - 1; y <= (int)(cy + r) + 1; y++)
    for (int x = (int)(cx - r) - 1; x <= (int)(cx + r) + 1; x++) {
      float dx = x + 0.5f - cx, dy = y + 0.5f - cy, d2 = dx * dx + dy * dy;
      if (d2 > r * r) continue;
      float t = cone ? H * (1 - sqrtf(d2) / r) : H * sqrtf(1 - d2 / (r * r));
      float hv = fminf(base + 1 + t, 255.9f);
      int h = (int)hv;
      if (h > heightAt(x, y)) { setH(x, y, h); s_map[(y & MASK) * N + (x & MASK)] |= (uint32_t)((hv - h) * 255) << 24; s_cls[(y & MASK) * N + (x & MASK)] = C_TREE + k + (d2 > r * r * 0.55f ? 8 : 0); }
    }
}

// A building: pale walls round the edge, a roof inside (or a dome).
static void stampBlock(int x0, int y0, int w, int d, int hgt, bool dome, bool anywhere = false) {
  int base = 0;
  int lo = 255;
  for (int y = y0; y < y0 + d; y++)
    for (int x = x0; x < x0 + w; x++) { base = max(base, heightAt(x, y)); lo = min(lo, heightAt(x, y)); }
  if (base - lo > 4 && !anywhere) return; // too steep to build on
  for (int y = y0; y < y0 + d; y++)
    for (int x = x0; x < x0 + w; x++) {
      bool edge = x == x0 || y == y0 || x == x0 + w - 1 || y == y0 + d - 1;
      int h = base + hgt;
      if (dome && !edge) {
        float dx = (x - x0 - (w - 1) / 2.0f) / (w / 2.0f), dy = (y - y0 - (d - 1) / 2.0f) / (d / 2.0f);
        h += (int)(4 * sqrtf(fmaxf(0, 1 - dx * dx - dy * dy)));
      }
      setH(x, y, h);
      s_cls[(y & MASK) * N + (x & MASK)] = edge ? C_WALL : dome ? C_DOME : C_ROOF;
    }
}

// Two cores: the second runs the first half of a job while this one runs
// the second half. Jobs split by rows (making a world) or by screen
// columns (drawing it), so the halves never touch the same memory.
typedef void (*Job)(int a, int b);
#ifndef PC_SIM
static TaskHandle_t s_worker = nullptr;
static SemaphoreHandle_t s_go = nullptr, s_done = nullptr;
static Job s_job = nullptr;
static int s_jobA = 0, s_jobB = 0;
static bool s_async = false; // a job is running on the second core on its own
static void workerTask(void *) {
  for (;;) {
    xSemaphoreTake(s_go, portMAX_DELAY);
    s_job(s_jobA, s_jobB);
    xSemaphoreGive(s_done);
  }
}
#endif
// Waits for a job started with runAsync to finish.
static void waitAsync() {
#ifndef PC_SIM
  if (s_async) { xSemaphoreTake(s_done, portMAX_DELAY); s_async = false; }
#endif
}
// Runs a job on the second core while this one carries on (or right here
// when there is no second core).
static void runAsync(Job j) {
  waitAsync();
#ifndef PC_SIM
  if (s_worker) {
    s_job = j; s_jobA = s_jobB = 0;
    s_async = true;
    xSemaphoreGive(s_go);
    return;
  }
#endif
  j(0, 0);
}
static void parallel(Job j, int n) {
  waitAsync();
#ifndef PC_SIM
  if (s_worker) {
    s_job = j;
    s_jobA = 0; s_jobB = n / 2;
    xSemaphoreGive(s_go);
    j(n / 2, n);
    xSemaphoreTake(s_done, portMAX_DELAY);
    return;
  }
#endif
  j(0, n);
}

static uint8_t *s_avg = nullptr, *s_shadow = nullptr; // only while making the world

// A long job on the second core gives its idle task a moment now and then
// (else the watchdog resets the board).
static inline void breathe(int y, int y0) {
#ifndef PC_SIM
  if (y0 == 0 && (y & 7) == 0) vTaskDelay(1);
#endif
}

// Pass 1, rows [y0, y1): raw heights, kept as floats in the map's own memory.
static void heightRows(int y0, int y1) {
  float *raw = (float *)s_map;
  for (int y = y0; y < y1; y++) {
    if (y0 && ((y - y0) & 31) == 0) loadingFrame(0.35f * (y - y0) / (y1 - y0));
    breathe(y, y0);
    float v = y / (float)N;
    for (int x = 0; x < N; x++) {
      float u = x / (float)N;
      float c = fbmP(u, v, 4, 4, 11);
      float m = smooth(W->landAt, W->landAt + 0.16f, c);
      float r = ridgedP(u, v, 4, 4, 51);
      float land = 0.18f + W->hills * fbmP(u, v, 8, 4, 31) + W->mountains * r * sqrtf(r) * smooth(W->landAt + 0.06f, W->landAt + 0.32f, c);
      float h = m * land - (1 - m) * 0.15f * noiseP(u * 8, v * 8, 8, 71);
      if (W->river) { // a channel, with flat meadows either side
        float rv = fabsf(fbmP(u, v, 4, 3, 191) - 0.5f);
        float bank = smooth(0.012f, 0.05f, rv);
        h = lerpf(-0.05f, fmaxf(h, 0.05f) * smooth(0.02f, 0.12f, rv) + 0.03f, bank);
      }
      raw[y * N + x] = h;
    }
  }
}

static void colourRows(int y0, int y1);

// The colour grade every baked texel gets: richer colour, firmer contrast.
static inline void grade(float &r, float &g, float &b) {
  float l = 0.3f * r + 0.59f * g + 0.11f * b;
  const float SAT = 1.2f, CON = 1.12f, MID = 105;
  r = MID + (l + (r - l) * SAT - MID) * CON;
  g = MID + (l + (g - l) * SAT - MID) * CON;
  b = MID + (l + (b - l) * SAT - MID) * CON;
}

// Pass 4c, rows [y0, y1): colour and light. The sun comes from -x (the
// shadow sweep's direction).
static void colourRows(int y0, int y1) {
  const float LX = -cosf(W->sunEl), LY = -0.25f, LZ = sinf(W->sunEl) + 0.25f;
  float shR, shG, shB, sunR, sunG, sunB;
  unhex(W->shade, shR, shG, shB);
  unhex(W->sun, sunR, sunG, sunB);
  for (int y = y0; y < y1; y++) {
    if (y0 && ((y - y0) & 31) == 0) loadingFrame(0.65f + 0.33f * (y - y0) / (y1 - y0));
    breathe(y, y0);
    float v = y / (float)N;
    for (int x = 0; x < N; x++) {
      float u = x / (float)N;
      int i = y * N + x, h = heightAt(x, y);
      uint8_t k = s_cls[i];
      float r, g, b;
      float speck = lattice(x, y, 7);
      if (k == C_WATER) {
        float d = powf((SEA - h) / (float)SEA, 0.5f);
        float sr, sg, sb2, dr, dg, db;
        unhex(W->shallow, sr, sg, sb2);
        unhex(W->deep, dr, dg, db);
        r = lerpf(sr, dr, d); g = lerpf(sg, dg, d); b = lerpf(sb2, db, d);
        if (W->sails && d < 0.25f) { float q = 1 - d * 4; r += q * 30; g += q * 34; b += q * 20; } // sand under clear water
        grade(r, g, b);
        s_map[i] |= rgb565(r, g, b);
        continue;
      }
      float hx = heightAt(x + 1, y) - heightAt(x - 1, y), hy = heightAt(x, y + 1) - heightAt(x, y - 1);
      float slope = sqrtf(hx * hx + hy * hy);
      float nx = -hx, ny = -hy, nz = 2.0f, nl = sqrtf(nx * nx + ny * ny + nz * nz);
      float diff = fmaxf(0, (nx * LX + ny * LY + nz * LZ) / nl);
      float sh = s_shadow[i] / 255.0f;
      float ao = clampf((h - s_avg[i]) / 28.0f, -0.35f, 0.2f);
      float e = (h - SEA) / (50 + 110 * W->mountains);
      float var = fbmP(u, v, 32, 2, 91);
      switch (k) {
        case C_SAND: {
          unhex(W->sand, r, g, b); r -= speck * 16; g -= speck * 16; b -= speck * 12;
          if (h <= SEA) { r *= 0.72f; g *= 0.74f; b *= 0.8f; } // wet at the waterline
          break;
        }
        case C_PATH: r = 196 - speck * 24; g = 172 - speck * 22; b = 142 - speck * 18; break;
        case C_WALL: r = 236 - speck * 14; g = 230 - speck * 14; b = 216 - speck * 12; break;
        case C_ROOF: { float t = lattice(x / 3, y / 3, 18); r = t < 0.6f ? 110 : 150; g = t < 0.6f ? 108 : 92; b = t < 0.6f ? 112 : 70; break; }
        case C_DOME: r = 80; g = 160; b = 140; break;
        case C_GROUND: {
          float ar, ag, ab, br, bg, bb;
          unhex(W->grassA, ar, ag, ab);
          unhex(W->grassB, br, bg, bb);
          r = lerpf(ar, br, var) + speck * 12; g = lerpf(ag, bg, var) + speck * 12; b = lerpf(ab, bb, var) + speck * 8;
          // Lush low down by the water, drier and yellower up the slopes.
          float dry = smooth(0.15f, 0.55f, e + (var - 0.5f) * 0.2f) * (W->snowLine < 1 ? 0.4f : 0.7f);
          float lush = 1 - smooth(0, 0.12f, e);
          r = lerpf(r, r * 1.18f + 14, dry) * (1 - 0.12f * lush); g = lerpf(g, g * 1.02f + 6, dry) * (1 + 0.04f * lush); b = lerpf(b, b * 0.8f, dry);
          break;
        }
        default: { // a tree crown (its rim a little darker)
          unhex(W->tree[(k - C_TREE) & 7], r, g, b);
          if (k - C_TREE >= 8) { r *= 0.78f; g *= 0.78f; b *= 0.78f; }
          break;
        }
      }
      if (k == C_GROUND || k == C_SAND) { // rock on steep or high ground
        float rock = smooth(5, 11, slope) + smooth(0.5f, 0.68f, e);
        if (W->terrace > 0) rock = fmaxf(rock, smooth(3.5f, 7, slope) * 1.2f);
        if (rock > 0) {
          float ar, ag, ab, br, bg, bb;
          unhex(W->rockA, ar, ag, ab);
          unhex(W->rockB, br, bg, bb);
          float band = W->terrace > 0 ? 0.5f + 0.5f * sinf(h * 1.3f + var * 3) : var; // limestone strata
          float q = clampf(rock, 0, 1);
          r = lerpf(r, lerpf(ar, br, band), q); g = lerpf(g, lerpf(ag, bg, band), q); b = lerpf(b, lerpf(ab, bb, band), q);
        }
      }
      if (W->snowLine < 1 && (k == C_GROUND || k == C_SAND || k >= C_TREE)) { // snow where it can lie
        float snow = smooth(W->snowLine, W->snowLine + 0.07f, e + var * 0.06f) * (1 - 0.8f * smooth(8, 15, slope));
        if (k >= C_TREE) snow = fmaxf(snow, 0.35f * smooth(0.5f, 1, speck)); // dusted conifers
        if (snow > 0) { float sr, sg, sb2; unhex(W->snow, sr, sg, sb2); r = lerpf(r, sr, snow); g = lerpf(g, sg, snow); b = lerpf(b, sb2, snow); }
      }
      // Sunlit parts take the sun's colour; shadow leans to the shade colour.
      float lit = (0.2f + 1.0f * diff * (1 - 0.85f * sh)) * (0.82f + ao * 1.4f) * W->lightK;
      float sk = clampf(1 - lit, 0, 1) * 0.3f;
      // Deep shade is lit by the sky, so it leans a little blue.
      float skyK = (1 - clampf(diff * (1 - sh) * 1.6f, 0, 1)) * 0.12f;
      r *= 1 - skyK; b *= 1 + skyK * 0.8f;
      r = r * lit * (sunR / 255) * (1 - sk) + shR * sk;
      g = g * lit * (sunG / 255) * (1 - sk) + shG * sk;
      b = b * lit * (sunB / 255) * (1 - sk) + shB * sk;
      grade(r, g, b);
      s_map[i] |= rgb565(r, g, b);
    }
  }
}

// Chimneys in the town, for their smoke.
struct Chimney { int16_t x, y; uint8_t h; };
static const int NCH = 24;
static Chimney s_chim[NCH];
static int s_nChim = 0;

static void makeWorld(int which, int tod) {
  s_W = WORLDS[which];
  applyTod(s_W, tod);
  s_tod = (uint8_t)tod;
  s_world = which;
  s_nChim = 0;
  s_seed = s_benchFix ? 0x2468ACE1u : esp_random() | 1;
  s_cls = (uint8_t *)heap_caps_malloc(N * N, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  uint8_t *avg = s_avg = (uint8_t *)heap_caps_malloc(N * N, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  uint8_t *shadow = s_shadow = (uint8_t *)heap_caps_malloc(N * N, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_cls || !avg || !shadow) {
    heap_caps_free(s_cls); heap_caps_free(avg); heap_caps_free(shadow);
    s_cls = nullptr;
    memset(s_map, 0, N * N * 4);
    return;
  }
  // 1. Raw heights.
  float *raw = (float *)s_map;
  uint32_t(&hist)[256] = s_mem->hist;
  parallel(heightRows, N);
  // Smooth away texel-sized roughness: the renderer turns it into stripes.
  loadingFrame(0.36f);
  {
    float(&line)[N] = s_mem->line;
    for (int pass = 0; pass < 2; pass++) {
      for (int y = 0; y < N; y++) {
        for (int x = 0; x < N; x++) {
          float s5 = 0;
          for (int k = -2; k <= 2; k++) s5 += raw[y * N + ((x + k) & MASK)];
          line[x] = s5 / 5;
        }
        memcpy(raw + y * N, line, sizeof(line));
      }
      for (int x = 0; x < N; x++) {
        for (int y = 0; y < N; y++) {
          float s5 = 0;
          for (int k = -2; k <= 2; k++) s5 += raw[((y + k) & MASK) * N + x];
          line[y] = s5 / 5;
        }
        for (int y = 0; y < N; y++) raw[y * N + x] = line[y];
      }
    }
    if (W->terrace > 0) // plateaus with cliff faces: h' = (floor t + smoothstep(0.7, 1, frac t)) step
      for (int i = 0; i < N * N; i++) {
        float h = raw[i];
        if (h <= 0.02f) continue;
        float t = h / W->terrace, f = floorf(t);
        raw[i] = (f + smooth(0.7f, 1.0f, t - f)) * W->terrace;
      }
    memset(hist, 0, sizeof(hist));
    for (int i = 0; i < N * N; i++) hist[(int)clampf((raw[i] + 0.2f) * 200, 0, 255)]++;
  }
  int target = (int)(N * N * W->waterPct), acc = 0, sb = 0;
  for (; sb < 256 && acc + (int)hist[sb] < target; sb++) acc += hist[sb];
  float seaRaw = sb / 200.0f - 0.2f, lo = 1e9f, hi = -1e9f;
  for (int i = 0; i < N * N; i++) { lo = fminf(lo, raw[i]); hi = fmaxf(hi, raw[i]); }
  for (int i = 0; i < N * N; i++) {
    float h = raw[i];
    float bf;
    if (h < seaRaw) bf = SEA * clampf((h - lo) / (seaRaw - lo + 1e-6f), 0, 0.999f);
    else bf = SEA + (50 + 110 * W->mountains) * powf(clampf((h - seaRaw) / (hi - seaRaw + 1e-6f), 0, 1), 1.15f);
    if (bf > 255.9f) bf = 255.9f;
    int b = (int)bf;
    // Whole units in bits 16-23, the fraction in 24-31: the renderer reads
    // both, so slopes are smooth instead of stepped.
    s_map[i] = ((uint32_t)((bf - b) * 255) << 24) | ((uint32_t)b << 16);
  }
  // 2. Classes: water, sand, ground, path.
  loadingFrame(0.4f);
  for (int y = 0; y < N; y++) {
    float v = y / (float)N;
    for (int x = 0; x < N; x++) {
      int i = y * N + x, h = (s_map[i] >> 16) & 255;
      uint8_t k = h < SEA ? C_WATER : h < SEA + 2 ? C_SAND : C_GROUND;
      if (W->path && k == C_GROUND && fabsf(fbmP(x / (float)N, v, 4, 3, 211) - 0.5f) < 0.007f) k = C_PATH;
      s_cls[i] = k;
    }
  }
  // 3. Trees on a jittered grid, where the density noise allows.
  loadingFrame(0.5f);
  const int G = 4;
  for (int gy = 0; gy < N; gy += G)
    for (int gx = 0; gx < N; gx += G) {
      float cx = gx + lattice(gx, gy, 3) * G, cy = gy + lattice(gx, gy, 4) * G;
      int ix = (int)cx, iy = (int)cy;
      if (s_cls[(iy & MASK) * N + (ix & MASK)] != C_GROUND) continue;
      int h = heightAt(ix, iy);
      float e = (h - SEA) / (50 + 110 * W->mountains);
      if (e > (W->snowLine < 1 ? W->snowLine + 0.18f : 0.62f)) continue; // the tree line
      float dens = fbmP(cx / N, cy / N, 16, 3, 101);
      if (dens < 1 - W->treeDensity) continue;
      int slope = abs(heightAt(ix + 2, iy) - heightAt(ix - 2, iy)) + abs(heightAt(ix, iy + 2) - heightAt(ix, iy - 2));
      if (slope > 22) continue;
      float r = W->treeR * (0.7f + 0.6f * lattice(gx, gy, 5));
      uint8_t k = (uint8_t)((int)(lattice(gx, gy, 6) * 6) % 6);
      stampTree(cx, cy, r, W->treeH * (0.7f + 0.6f * lattice(gx, gy, 8)), k, W->conifers);
    }
  // Poplars: tall thin cones in rows along the shore.
  if (W->poplars)
    for (int y = 0; y < N; y += 3)
      for (int x = 0; x < N; x += 2) {
        int i = y * N + x;
        if (s_cls[i] != C_SAND && !(s_cls[i] == C_GROUND && heightAt(x, y) < SEA + 4)) continue;
        if (lattice(x, y, 9) < 0.55f) continue;
        stampTree(x + 0.5f, y + 0.5f, 1.4f, 6 + lattice(x, y, 10) * 3, 2, true);
      }
  // A town along the river and the fortress on the highest hill.
  if (W->town) {
    loadingFrame(0.55f);
    int bestH = 0, fx = 0, fy = 0;
    for (int y = 0; y < N; y += 4)
      for (int x = 0; x < N; x += 4) {
        int h = heightAt(x, y);
        if (h > bestH && h < 200) { bestH = h; fx = x; fy = y; }
      }
    for (int gy = 0; gy < N; gy += 7)
      for (int gx = 0; gx < N; gx += 7) {
        int x = gx + (int)(lattice(gx, gy, 12) * 3), y = gy + (int)(lattice(gx, gy, 13) * 3);
        int h = heightAt(x, y);
        if (h < SEA + 2 || h > SEA + 30) continue;
        bool nearWater = false; // by the river, on gentle ground
        for (int k = 0; k < 8 && !nearWater; k++) {
          float a = k * 0.785f;
          nearWater = heightAt(x + (int)(cosf(a) * 16), y + (int)(sinf(a) * 16)) < SEA;
        }
        if (!nearWater || fbmP(x / (float)N, y / (float)N, 16, 2, 231) < 0.45f) continue;
        if (abs(heightAt(x + 4, y) - h) + abs(heightAt(x, y + 4) - h) > 6) continue;
        bool church = lattice(x, y, 14) > 0.9f;
        stampBlock(x, y, 4 + (int)(lattice(x, y, 15) * 3), 4 + (int)(lattice(x, y, 16) * 3), church ? 4 : 2 + (int)(lattice(x, y, 17) * 2), church);
        if (church) stampBlock(x + 1, y - 2, 2, 2, 8, false); // its tower
        else if (s_nChim < NCH && lattice(x, y, 19) < 0.45f && s_cls[(y & MASK) * N + (x & MASK)] == C_WALL)
          s_chim[s_nChim++] = {(int16_t)(x + 1), (int16_t)(y + 1), (uint8_t)heightAt(x + 1, y + 1)};
      }
    // The fortress: long white walls, a keep, towers.
    stampBlock(fx - 14, fy - 6, 28, 12, 6, false, true);
    stampBlock(fx - 6, fy - 4, 12, 8, 11, false, true);
    stampBlock(fx - 14, fy - 7, 4, 4, 10, false, true);
    stampBlock(fx + 10, fy - 7, 4, 4, 10, false, true);
    stampBlock(fx + 2, fy + 3, 4, 4, 13, true, true);
  }
  // 4a. Shadows: sweep each row (twice round, the map wraps) toward the sun.
  loadingFrame(0.6f);
  float drop = tanf(W->sunEl);
  for (int y = 0; y < N; y++) {
    float hs = 0;
    for (int x = 0; x < 2 * N; x++) {
      int h = heightAt(x, y);
      int hh = h < SEA ? SEA : h;
      hs = fmaxf(hs - drop, (float)hh);
      if (x >= N) shadow[y * N + (x & MASK)] = (uint8_t)(255 * clampf((hs - hh) / 5.0f, 0, 1));
    }
  }
  // 4b. Ambient occlusion: height against a 13 x 13 mean (two running sums).
  {
    uint16_t(&col)[N] = s_mem->col;
    for (int y = 0; y < N; y++) {
      int sum = 0;
      for (int k = -6; k <= 6; k++) sum += heightAt(k, y);
      for (int x = 0; x < N; x++) {
        avg[y * N + x] = (uint8_t)(sum / 13);
        sum += heightAt(x + 7, y) - heightAt(x - 6, y);
      }
    }
    for (int x = 0; x < N; x++) {
      int sum = 0;
      for (int k = -6; k <= 6; k++) sum += avg[(k & MASK) * N + x];
      for (int y = 0; y < N; y++) {
        col[y] = (uint16_t)(sum / 13);
        sum += avg[((y + 7) & MASK) * N + x] - avg[((y - 6) & MASK) * N + x];
      }
      for (int y = 0; y < N; y++) avg[y * N + x] = (uint8_t)col[y];
    }
  }
  // 4c. Colour and light.
  parallel(colourRows, N);
  heap_caps_free(s_cls); s_cls = nullptr;
  heap_caps_free(avg);
  heap_caps_free(shadow);
  s_avg = s_shadow = nullptr;
  // Mip levels for the distance: each texel the average of four below.
  auto down = [](const uint32_t *src, int n, uint32_t *dst) {
    int m = n / 2;
    for (int y = 0; y < m; y++)
      for (int x = 0; x < m; x++) {
        uint32_t a = src[(2 * y) * n + 2 * x], b = src[(2 * y) * n + 2 * x + 1], c = src[(2 * y + 1) * n + 2 * x], d = src[(2 * y + 1) * n + 2 * x + 1];
        auto h16 = [](uint32_t m) { return ((m >> 8) & 0xff00) | (m >> 24); };
        uint32_t hh = (h16(a) + h16(b) + h16(c) + h16(d)) / 4, h = (hh >> 8) | ((hh & 255) << 8);
        uint32_t R = (((a >> 11) & 31) + ((b >> 11) & 31) + ((c >> 11) & 31) + ((d >> 11) & 31)) / 4;
        uint32_t G = (((a >> 5) & 63) + ((b >> 5) & 63) + ((c >> 5) & 63) + ((d >> 5) & 63)) / 4;
        uint32_t B = ((a & 31) + (b & 31) + (c & 31) + (d & 31)) / 4;
        dst[y * m + x] = (h << 16) | (R << 11) | (G << 5) | B;
      }
  };
  down(s_map, N, s_mip1);
  down(s_mip1, N / 2, s_mip2);
  // The highest ground in each 8 x 8 block (water counts at sea level),
  // rounded up, then widened by a block each way so it also covers the
  // texels a sample blends and the coarser maps far off. The march skips any
  // sample whose ray is already above it there, before reading the map.
  {
    uint8_t *hm = s_mem->hmax;
    for (int by = 0; by < 64; by++)
      for (int bx = 0; bx < 64; bx++) {
        int m = SEA;
        for (int y = by * 8; y < by * 8 + 8; y++)
          for (int x = bx * 8; x < bx * 8 + 8; x++) m = max(m, heightAt(x, y));
        hm[by * 64 + bx] = (uint8_t)(m < 255 ? m + 1 : 255);
      }
    uint8_t tmp[64];
    for (int by = 0; by < 64; by++) {
      for (int bx = 0; bx < 64; bx++) tmp[bx] = max(hm[by * 64 + bx], max(hm[by * 64 + ((bx + 63) & 63)], hm[by * 64 + ((bx + 1) & 63)]));
      memcpy(hm + by * 64, tmp, 64);
    }
    for (int bx = 0; bx < 64; bx++) {
      for (int by = 0; by < 64; by++) tmp[by] = max(hm[by * 64 + bx], max(hm[((by + 63) & 63) * 64 + bx], hm[((by + 1) & 63) * 64 + bx]));
      for (int by = 0; by < 64; by++) hm[by * 64 + bx] = tmp[by];
    }
  }
}

// Clouds painted on the sky (a band all round, tiling in azimuth) and the
// water's ripples (a small tiling table), both from noise.
static const int CW = 256, CH = 40;
static uint8_t *s_clouds = nullptr;
#define s_ripple (s_mem->ripple)

static void makeSkyTables() {
  for (int y = 0; y < CH; y++)
    for (int x = 0; x < CW; x++) {
      float d = fbmP(x / (float)CW, y / (float)CW, 8, 4, 151);
      float a = smooth(1 - W->cloudAmt, 1.15f - W->cloudAmt * 0.6f, d) * smooth(0, 9, y) * (1 - smooth(28, CH, y));
      s_clouds[y * CW + x] = (uint8_t)(a * 255);
    }
  for (int y = 0; y < 64; y++)
    for (int x = 0; x < 64; x++) s_ripple[y * 64 + x] = (uint8_t)(255 * fbmP(x / 64.0f, y / 64.0f, 4, 2, 171));
  // Cloud shadows: soft patches (no shadows without a sun to cast them).
  float amt = s_tod == T_NIGHT ? 0 : clampf(0.35f + W->cloudAmt * 0.6f, 0, 0.75f);
  for (int y = 0; y < 64; y++)
    for (int x = 0; x < 64; x++) {
      float d = fbmP(x / 64.0f, y / 64.0f, 4, 3, 181);
      s_mem->cshadow[y * 64 + x] = (uint8_t)(255 * amt * smooth(0.48f, 0.68f, d));
    }
  for (int y = 0; y < 64; y++)
    for (int x = 0; x < 64; x++) {
      float v = 0.55f * fbmP(x / 64.0f, y / 64.0f, 8, 3, 311) + 0.45f * lattice(x, y, 312);
      s_mem->detail[y * 64 + x] = (uint8_t)clampf(128 + (v - 0.5f) * 300, 0, 255);
    }
  // Relief: the grain's slope lit by the sun (an emboss), plus a little of
  // the grain itself. Added per pixel at two scales on near ground.
  {
    float lx = -cosf(W->sunEl), ly = -0.25f, ll = sqrtf(lx * lx + ly * ly);
    lx /= ll; ly /= ll;
    const uint8_t *d = s_mem->detail;
    for (int y = 0; y < 64; y++)
      for (int x = 0; x < 64; x++) {
        float dx = (float)d[y * 64 + ((x + 1) & 63)] - d[y * 64 + ((x + 63) & 63)];
        float dy = (float)d[((y + 1) & 63) * 64 + x] - d[((y + 63) & 63) * 64 + x];
        float v = -(dx * lx + dy * ly) * 0.55f + (d[y * 64 + x] - 128) * 0.12f;
        s_mem->rel[y * 64 + x] = (int8_t)clampf(v, -100, 100);
      }
  }
  // Strata: thin and thick bands, each column of the table shifted a little
  // so the layers wander across a face.
  for (int x = 0; x < 64; x++) {
    int off = (int)(noiseP(x / 8.0f, 0, 8, 303) * 10);
    for (int y = 0; y < 64; y++) {
      int yy = (y + off) & 63;
      float v = 0.55f * lattice(yy, 0, 301) + 0.3f * lattice(yy / 3, 1, 302) + 0.15f * lattice(x, yy, 304);
      s_mem->strata[y * 64 + x] = (uint8_t)(255 * v);
    }
  }
}

// ---------------------------------------------------------------------------
// The sky
// ---------------------------------------------------------------------------

static int s_sunCol = -100;
static float s_sunX = -1000, s_sunY = 0; // on screen, for the flare

// World direction -> screen x (or -1000 if behind).
static float azToX(float az) {
  float d = wrapAng(az - s_cam.yaw);
  if (fabsf(d) > 1.3f) return -1000;
  return FW / 2 + tanf(d) * SCALE;
}

// ---------------------------------------------------------------------------
// The sky, as equations
// ---------------------------------------------------------------------------
//
// Each screen column's sky is a function of the row: a three-stop gradient
// about the horizon (which tilts with the roll), the cloud band read from its
// texture by the column's azimuth and the row's height above the horizon,
// the sun's glow along the horizon, and the sun or moon. skyPrepare() works
// out what each column needs once a frame; skyAt() is the equation itself,
// evaluated for every sky pixel at full resolution.

static const int SKYOFF = 700, SKYN = 1100; // gradient rows: (row - horizon) + SKYOFF
static uint16_t *s_skyTab = nullptr;        // SKYN colours, made per world
static uint16_t s_cloudTab[32];             // cloud shade, underside to lit top
static uint32_t s_skyFor = 0;               // the world (seed) the tables were made for
struct SkyCol { int16_t hz; uint8_t cx, glow; };
static SkyCol s_skyCol[SW];
static uint16_t s_glowC, s_sunC, s_sunCore, s_moonC, s_moonCore, s_moonDark;
static float s_sunFX = -9999, s_sunFY = 0; // the sun (or moon), full-resolution pixels
static int s_sunXi = -9999;                // its column, for a quick test
struct Star { int16_t x, y; uint8_t a; };
static Star s_star[90];
static int s_nStar = 0;
static int8_t s_wob[SH];   // the water's sideways waver, per screen row
static uint8_t s_rowA[SH]; // how strongly each row of water reflects

static void buildSkyTab() {
  float r0, g0, b0, r1, g1, b1;
  unhex(W->skyTop, r0, g0, b0);
  unhex(W->skyHorizon, r1, g1, b1);
  float zr = r0 * 0.72f, zg = g0 * 0.78f, zb = b0 * 0.9f;
  float br = lerpf(r1, 255, 0.25f), bg = lerpf(g1, 255, 0.25f), bb = lerpf(b1, 255, 0.25f);
  if (s_tod == T_NIGHT) { br = r1; bg = g1; bb = b1; }
  for (int i = 0; i < SKYN; i++) {
    float yh = (i - SKYOFF) * 0.5f; // half-resolution rows below the horizon
    float t = clampf((yh + 110) / 112.0f, 0, 1), r, g, b;
    if (t < 0.55f) { float q = t / 0.55f; r = lerpf(zr, r0, q); g = lerpf(zg, g0, q); b = lerpf(zb, b0, q); }
    else if (t < 0.9f) { float q = (t - 0.55f) / 0.35f; q = q * q; r = lerpf(r0, r1, q); g = lerpf(g0, g1, q); b = lerpf(b0, b1, q); }
    else { float q = (t - 0.9f) / 0.1f; r = lerpf(r1, br, q); g = lerpf(g1, bg, q); b = lerpf(b1, bb, q); }
    s_skyTab[i] = rgb565(r, g, b);
  }
  float cr, cg, cb, sr, sg, sb;
  unhex(W->cloud, cr, cg, cb);
  unhex(mixHex(W->skyHorizon, W->shade, 0.35f), sr, sg, sb);
  for (int k = 0; k < 32; k++) {
    float q = (k + 0.5f) / 32;
    s_cloudTab[k] = rgb565(lerpf(sr, cr, q), lerpf(sg, cg, q), lerpf(sb, cb, q));
  }
  s_glowC = rgb(mixHex(W->sun, 0xffffff, 0.2f));
  s_sunC = rgb(W->sun);
  s_sunCore = rgb(mixHex(W->sun, 0xffffff, 0.7f));
  s_moonC = rgb(W->sun);
  s_moonCore = rgb(0xf4f6ff);
  s_moonDark = rgb(0xd8dcf0);
}

static void skyPrepare() {
  if (s_skyFor != s_seed) { buildSkyTab(); s_skyFor = s_seed; }
  const float shear = tanf(s_cam.roll);
  const bool night = s_tod == T_NIGHT;
  const float strength = night ? 0 : s_tod == T_DAY ? 0.5f : 1.0f;
  static float colAng[SW]; // each column's angle from the view's centre (fixed)
  static bool angDone = false;
  if (!angDone) {
    for (int X = 0; X < SW; X++) colAng[X] = atanf(((X + 0.5f) * 0.5f - FW / 2) / SCALE);
    angDone = true;
  }
  for (int X = 0; X < SW; X++) {
    float hx = (X + 0.5f) * 0.5f - FW / 2; // half-resolution offset from the centre
    float a = colAng[X];
    SkyCol &q = s_skyCol[X];
    q.hz = (int16_t)((s_cam.horizon + hx * shear) * 2);
    float az = s_cam.yaw + a + s_t * 0.004f;
    q.cx = (uint8_t)(((int)(az / (2 * PI_F) * CW * 3 + 100000 * CW)) % CW);
    float d = wrapAng(s_cam.yaw + a - W->sunAz);
    float g = expf(-d * d * 2.5f) * strength;
    q.glow = (uint8_t)(g < 0.03f ? 0 : 170 * g); // over 2^14 rather than 120^2
  }
  // The sun (or moon).
  float sx = azToX(W->sunAz);
  s_sunCol = -100;
  s_sunX = -1000;
  s_sunFX = -9999;
  s_sunXi = -9999;
  if (sx > -50 && sx < FW + 50) {
    float sy = s_cam.horizon - tanf(W->sunEl) * SCALE + (sx - FW / 2) * shear;
    s_sunCol = (int)sx;
    s_sunX = sx; s_sunY = sy;
    s_sunFX = sx * 2; s_sunFY = sy * 2;
    s_sunXi = (int)s_sunFX;
  }
  // Stars at night: fixed in azimuth and elevation, twinkling.
  s_nStar = 0;
  if (night)
    for (int k = 0; k < 90; k++) {
      uint32_t h = (uint32_t)k * 2654435761u;
      float az = (h & 0xffff) / 65536.0f * 2 * PI_F, el = 0.04f + ((h >> 16) & 0x3ff) / 1024.0f * 0.9f;
      float x = azToX(az);
      if (x < 0 || x >= FW) continue;
      float y = s_cam.horizon - tanf(el) * SCALE + (x - FW / 2) * shear;
      if (y < 0 || y >= FH) continue;
      float tw = 0.55f + 0.45f * sinf(s_t * (2 + (k & 3)) + k);
      s_star[s_nStar++] = {(int16_t)(x * 2), (int16_t)(y * 2), (uint8_t)(255 * tw * (k % 5 == 0 ? 1 : 0.6f))};
    }
  // Water: its waver and how strongly each row reflects (Fresnel-ish).
  const int base = (int)(W->reflect * 255);
  for (int r = 0; r < SH; r++) {
    float y = r * 0.5f;
    s_wob[r] = (int8_t)(sinf(y * 1.3f + s_t * 3.1f) * W->ripple * 4.4f);
    float depthK = clampf(1 - (y - s_cam.horizon) / (FH - s_cam.horizon + 1) * 0.55f, 0.35f, 1);
    int a = (int)(base * depthK);
    s_rowA[r] = (uint8_t)(a > 255 ? 255 : a);
  }
}

// ---------------------------------------------------------------------------
// The land, as strip equations
// ---------------------------------------------------------------------------
//
// The rays march as before - all screen columns stepping out together,
// depth by depth, reading the map - but draw nothing. Each visible step
// becomes a knot: where the ground's top edge sits on the screen (exact, in
// 1/16 of a full-resolution row), its colour (lit, fogged, rippled), its
// place in the world and its distance. A column is then a piecewise-linear
// equation of the row: between knot k and the nearer knot below it the
// colour fades from one to the other; above the farthest knot is the sky.
//
// Every column steps through the same depths, so knot s of one column and
// knot s of the next are neighbours on the same ground. The 456 screen
// columns are made from the 228 rays: the even ones are a ray's own knots,
// the odd ones merge their two neighbours step by step - midway in place,
// colour and world - so the land is drawn at full resolution without
// marching a ray more.

static uint32_t s_frameNo = 0;

// Per-frame constants shared by both halves of the screen.
struct TerrainFrame {
  float fx, fy, rx, ry, shear;
  int fR, fG, fB, mR, mG, mB, sR, sG, sB, glintLo, glintHi, ro, ro2, ripAmp;
  int co, co2, foamPh; // cloud shadow drift (texels), foam pulse
  uint8_t mistTab[64];
};
static TerrainFrame s_tf;

// 565 -> a spread form with gaps between the channels, so all three blend
// with one multiply: x = (c | c << 16) & 0x07E0F81F.
static inline uint32_t spread(uint32_t c) { c &= 0xffff; return (c | (c << 16)) & 0x07E0F81F; }
static inline uint32_t lerpSpread(uint32_t a, uint32_t b, uint32_t w) { return ((a * (32 - w) + b * w) >> 5) & 0x07E0F81F; }
static inline uint16_t unspread(uint32_t x) { return (uint16_t)(x | (x >> 16)); }
// a -> b by t/255, all three channels in one multiply.
static inline uint16_t mix565(uint16_t a, uint16_t b, int t) { return unspread(lerpSpread(spread(a), spread(b), (uint32_t)(t + 4) >> 3)); }

// A knot: y in 1/16 full-resolution rows; u, v the world place in 1/16
// units (wrapping); z the distance, 0-255 over the draw distance; wt the
// top of the stretch of water it belongs to (for the reflections).
struct alignas(4) Knot { int16_t y, wt; uint16_t c, u, v; uint8_t z, fl; uint16_t step, pad; }; // a column's, in fast memory: 16 bytes, copied as four words (u, v: low 8 bits, see RKnot)
static const int MAXK = 96;
// A ray's knot as the march leaves it (in PSRAM, so small: 8 bytes, the
// columns' knots are made from these in fast memory): z's low bit marks
// water; u, v keep only the low 8 bits of the world place (1/16 units),
// all the relief reads; st the march step.
struct alignas(4) RKnot { int16_t y; uint16_t c; uint8_t u, v, z, st; };
static RKnot *s_ray = nullptr; // per ray, nearest first
static uint8_t *s_rayN = nullptr;
static const int KF_WATER = 1;

// March rays [i0, i1) into knots (the things in the air are hidden by them
// too, see visibleAt). Fixed point throughout: positions in 1/256 texel,
// heights in 1/256 unit.
// The march's depths are the same every frame: per step its distance, the
// map level read, the screen scale and the fog, mist and water tints and
// depth byte, made once per world (powf and expf per step per frame cost
// both cores ~3% of a frame).
struct StepK { float z, dh, hk; uint8_t fa, wa, zb, lvl; uint16_t mz; };
static const int MAXSTEP = 400;
static StepK s_stepK[MAXSTEP];
static int s_nStep = 0, s_lvlAt[4]; // steps; where each map level's steps begin
static float s_stepFog = -1;
static void makeStepTable() {
  if (s_stepFog == W->fogDensity) return;
  s_stepFog = W->fogDensity;
  float z = 1.4f, dz = 0.42f;
  int st = 0;
  s_lvlAt[0] = 0;
  s_lvlAt[1] = s_lvlAt[2] = -1;
  for (; st < MAXSTEP && z < ZFAR; st++) {
    const float zf = z / ZFAR;
    StepK &K = s_stepK[st];
    K.z = z;
    K.dh = z * 256 / SCALE;          // world height per screen row, 1/256 units
    K.hk = SCALE / z / 256;          // screen rows per 1/256 unit of height
    K.lvl = z > 250 ? 2 : z > 105 ? 1 : 0;
    if (K.lvl && s_lvlAt[K.lvl] < 0) s_lvlAt[K.lvl] = st;
    K.fa = (uint8_t)(int)(255 * (1 - expf(-W->fogDensity * 0.85f * powf(zf, 1.7f))));
    K.mz = (uint16_t)(int)(256 * powf(zf, 1.25f));
    K.wa = (uint8_t)(40 + (int)(150 * zf));
    K.zb = (uint8_t)(zf * 255);
    z += dz;
    dz *= z < 80 ? 1.018f : 1.022f;
  }
  s_nStep = st;
  if (s_lvlAt[2] < 0) s_lvlAt[2] = st;
  if (s_lvlAt[1] < 0) s_lvlAt[1] = s_lvlAt[2];
  s_lvlAt[3] = st;
}

static int s_topH = 255; // the highest ground in the world, whole units (from hmax)

// Per frame, for the march: the camera in each map level's fixed point.
struct MarchFrame { float camH256; int topH; int32_t bx[3], by[3]; };
static MarchFrame s_mf;

// A visible sample becomes a knot: its colour (bilinear from the four
// texels, cloud shadow, water tint, ripples, foam and glints, mist, fog),
// its place and distance.
IRAM_ATTR static NOINL void shadeKnot(RKnot &K, const uint32_t *m, int u, int v, int hf, int wx, int wy, int i, int st, float topF, int32_t ku, int32_t kv) {
  const TerrainFrame &T = s_tf;
  const StepK &SK = s_stepK[st];
  const bool water = hf < (SEA << 8);
  const int fa = SK.fa, mz = SK.mz, wa = SK.wa;
  uint32_t u5 = u >> 3, v5 = v >> 3;
  uint32_t cs = lerpSpread(lerpSpread(spread(m[0]), spread(m[1]), u5), lerpSpread(spread(m[2]), spread(m[3]), u5), v5);
  int R = (cs >> 11) & 31, G = (cs >> 21) & 63, B = cs & 31;
  int cshd = s_mem->cshadow[(((wy + T.co2) >> 3) & 63) * 64 + (((wx + T.co) >> 3) & 63)];
  if (cshd) { int k = 256 - (cshd >> 1); R = R * k >> 8; G = G * k >> 8; B = B * k >> 8; }
  if (water) {
    R += ((T.sR - R) * wa) >> 8; G += ((T.sG - G) * wa) >> 8; B += ((T.sB - B) * wa) >> 8;
    int rp0 = s_ripple[((wy + T.ro) & 63) * 64 + ((wx + T.ro2) & 63)] + s_ripple[((wy - T.ro2 + 17) & 63) * 64 + ((wx - T.ro + 31) & 63)] - 256;
    int rp = rp0 * T.ripAmp >> 4;
    R += rp >> 5; G += rp >> 4; B += rp >> 5;
    int dd = (SEA << 8) - hf;
    if (SK.lvl == 0 && dd < 900) {
      int wave = (int)((dd >> 4) - T.foamPh + rp0) & 63;
      int fo = ((900 - dd) >> 2) * (wave < 20 ? 20 - wave : 0) / 20 + ((900 - dd) >> 4);
      if (fo > 0) { if (fo > 230) fo = 230; R += ((31 - R) * fo) >> 8; G += ((63 - G) * fo) >> 8; B += ((31 - B) * fo) >> 8; }
    }
    if (i > T.glintLo && i < T.glintHi && ((((wx * 7 + wy * 13 + (int)(s_frameNo >> 2)) * 2654435761u) >> 27) == 0)) { R = 31; G = 62; B = 30; }
  }
  int hm = (hf >> 8) - SEA;
  int ma = (T.mistTab[hm < 0 ? 0 : hm > 63 ? 63 : hm] * mz) >> 8;
  R += ((T.mR - R) * ma) >> 8; G += ((T.mG - G) * ma) >> 8; B += ((T.mB - B) * ma) >> 8;
  R += ((T.fR - R) * fa) >> 8; G += ((T.fG - G) * fa) >> 8; B += ((T.fB - B) * fa) >> 8;
  R = R < 0 ? 0 : R > 31 ? 31 : R;
  G = G < 0 ? 0 : G > 63 ? 63 : G;
  B = B < 0 ? 0 : B > 31 ? 31 : B;
  float y16 = topF * 32;
  K.y = (int16_t)(y16 < -30000 ? -30000 : y16);
  K.c = (uint16_t)((R << 11) | (G << 5) | B);
  K.u = (uint8_t)(ku >> 4);
  K.v = (uint8_t)(kv >> 4);
  K.z = (uint8_t)((SK.zb & 0xFE) | (water ? 1 : 0));
  K.st = (uint8_t)st;
}

// One depth step of the march for every other ray from A.i0, reading map
// level L: each sample the rays reach either is hidden, or becomes a knot.
// Returns how many rays are still open.
struct StepArgs { int32_t px, py, dpx, dpy; float dh, camOff, hk, camH256; int st, i0; int16_t *ybuf; const float *hcol; };
template <int L>
IRAM_ATTR static NOINL int marchStep(const StepArgs &A) {
  const uint32_t *map = L == 2 ? s_mip2 : L == 1 ? s_mip1 : s_map;
  const int lm = (N >> L) - 1, lsh = 9 - L;
  const uint8_t *hmax = s_mem->hmax;
  int16_t *ybuf = A.ybuf;
  const float *hcol = A.hcol;
  int32_t px = A.px, py = A.py;
  int open = 0;
  for (int i = A.i0; i < FW; i += 2, px += A.dpx, py += A.dpy) {
    const int yb = ybuf[i];
    if (yb <= 0) continue;
    open++;
    const int jx = px >> 8, jy = py >> 8;
    // To show at row yb the ground must stand above the ray there; if even
    // the highest ground in this block can't, skip the sample.
    const int need = (int)(A.camH256 - (yb - hcol[i]) * A.dh);
    const int blk = ((((jy << L) >> 3) & 63) << 6) | (((jx << L) >> 3) & 63);
    if ((int)hmax[blk] << 8 <= need) {
      // Above the horizon the ground needed only rises with distance: past
      // the highest in the world, the ray is done.
      if (need > s_mf.topH && yb < hcol[i]) ybuf[i] = 0;
      continue;
    }
    const int u = px & 255, v = py & 255;
    const uint32_t *r0 = map + ((jy & lm) << lsh), *r1 = map + (((jy + 1) & lm) << lsh);
    uint32_t m[4] = {r0[jx & lm], r0[(jx + 1) & lm], r1[jx & lm], r1[(jx + 1) & lm]};
    int h00 = ((m[0] >> 8) & 0xff00) | (m[0] >> 24), h10 = ((m[1] >> 8) & 0xff00) | (m[1] >> 24);
    int h01 = ((m[2] >> 8) & 0xff00) | (m[2] >> 24), h11 = ((m[3] >> 8) & 0xff00) | (m[3] >> 24);
    int ha = h00 + (((h10 - h00) * u) >> 8), hb = h01 + (((h11 - h01) * u) >> 8);
    int hf = ha + (((hb - ha) * v) >> 8);
    const float topF = hcol[i] + A.camOff - (hf < (SEA << 8) ? (SEA << 8) : hf) * A.hk; // exact, in half-resolution rows
    int top = (int)topF;
    if (top >= yb) continue;
    if (top < 0) top = 0;
    const int n = s_rayN[i];
    if (n < MAXK) {
      shadeKnot(s_ray[i * MAXK + n], m, u, v, hf, jx << L, jy << L, i, A.st, topF, px << L, py << L);
      s_rayN[i] = (uint8_t)(n + 1);
    }
    ybuf[i] = (int16_t)top;
  }
  return open;
}

// March every other ray from i0 into knots (the things in the air are
// hidden by them too, see visibleAt): all its rays step out together, depth
// by depth, so neighbouring rays read neighbouring texels. Fixed point:
// positions in 1/256 texel, heights in 1/256 unit.
IRAM_ATTR static void marchCols(int i0) {
  const TerrainFrame &T = s_tf;
  const Cam &c = s_cam;
  int16_t ybuf[FW];
  float hcol[FW];
  for (int i = i0; i < FW; i += 2) { ybuf[i] = FH; s_rayN[i] = 0; hcol[i] = c.horizon + (i + 0.5f - FW / 2) * T.shear; }
  const float OFF = 65536.0f;
  StepArgs A;
  A.ybuf = ybuf; A.hcol = hcol; A.i0 = i0; A.camH256 = s_mf.camH256;
  int open = 1;
  for (int st = 0; st < s_nStep && open > 0; st++) {
    const StepK &SK = s_stepK[st];
    const float z = SK.z, invz = SCALE / z, half = z * TANF;
    const float lx0 = c.x + T.fx * z - T.rx * half + OFF, ly0 = c.y + T.fy * z - T.ry * half + OFF;
    const float stx = T.rx * 2 * half / FW, sty = T.ry * 2 * half / FW;
    const int lvl = SK.lvl;
    A.px = (int32_t)((lx0 + stx * (i0 + 0.5f)) * (256 >> lvl));
    A.py = (int32_t)((ly0 + sty * (i0 + 0.5f)) * (256 >> lvl));
    A.dpx = (int32_t)(stx * (256 >> lvl)) * 2;
    A.dpy = (int32_t)(sty * (256 >> lvl)) * 2;
    A.camOff = c.h * invz;
    A.hk = invz / 256;
    A.dh = SK.dh;
    A.st = st;
    open = lvl == 0 ? marchStep<0>(A) : lvl == 1 ? marchStep<1>(A) : marchStep<2>(A);
  }
}

// Screen column X from the rays' knots, farthest first, into out: an even
// column is its ray's own knots (each already above everything nearer); an
// odd one merges its two neighbours step by step, keeping a knot only where
// it shows above everything nearer. Each stretch of water is marked with
// its top. Made as the column is drawn, in fast memory, and never stored.
IRAM_ATTR static int makeCol(int X, Knot *out, RKnot *rt) {
  const int i = X >> 1;
  const RKnot *A = s_ray + i * MAXK, *src = A;
  const int na = s_rayN[i];
  int m = na;
  if ((X & 1) && i + 1 < FW) {
    // Midway between ray i and ray i + 1, step by step, nearest first,
    // keeping a knot only above everything nearer.
    const RKnot *B = A + MAXK;
    const int nb = s_rayN[i + 1];
    int ia = 0, ib = 0, n = 0, ybuf = 32767;
    while (ia < na || ib < nb) {
      RKnot q;
      if (ib >= nb || (ia < na && A[ia].st < B[ib].st)) q = A[ia++];
      else if (ia >= na || B[ib].st < A[ia].st) q = B[ib++];
      else {
        const RKnot a = A[ia++], b = B[ib++];
        q.y = (int16_t)((a.y + b.y) >> 1);
        q.c = (uint16_t)(((a.c & 0xF7DE) >> 1) + ((b.c & 0xF7DE) >> 1));
        q.u = (uint8_t)(a.u + ((int8_t)(b.u - a.u) >> 1));
        q.v = (uint8_t)(a.v + ((int8_t)(b.v - a.v) >> 1));
        q.z = (uint8_t)((((a.z & 0xFE) + (b.z & 0xFE)) >> 1 & 0xFE) | (a.z & b.z & 1));
        q.st = a.st;
      }
      if (q.y < ybuf) { ybuf = q.y; rt[n++] = q; }
    }
    src = rt;
    m = n > MAXK ? MAXK : n;
  }
  // Farthest first; each stretch of water marked with its top.
  int16_t wt = 0;
  bool wasWater = false;
  for (int k = 0; k < m; k++) {
    const RKnot q = src[m - 1 - k];
    const bool w = q.z & 1;
    if (w && !wasWater) wt = q.y;
    Knot &o = out[k];
    o.y = q.y;
    o.wt = w ? wt : 0;
    o.c = q.c;
    o.u = q.u;
    o.v = q.v;
    o.z = q.z & 0xFE;
    o.fl = w ? KF_WATER : 0;
    wasWater = w;
  }
  return m;
}

static void marchJob(int a, int b) {
  if (a == 0 && b == FW) { marchCols(0); marchCols(1); } // one core
  else marchCols(a == 0 ? 0 : 1);
}

static void drawTerrain() {
  TerrainFrame &T = s_tf;
  T.shear = tanf(s_cam.roll);
  for (int k = 0; k < 64; k++) T.mistTab[k] = (uint8_t)(255 * W->mistAmt * expf(-k / 16.0f));
  T.fx = cosf(s_cam.yaw); T.fy = sinf(s_cam.yaw); T.rx = -T.fy; T.ry = T.fx;
  float fr, fg, fb, mr, mg, mb, sr, sg, sb;
  unhex(W->haze, fr, fg, fb);
  unhex(W->mist, mr, mg, mb);
  unhex(W->skyHorizon, sr, sg, sb);
  T.fR = (int)fr >> 3; T.fG = (int)fg >> 2; T.fB = (int)fb >> 3;
  T.mR = (int)mr >> 3; T.mG = (int)mg >> 2; T.mB = (int)mb >> 3;
  T.sR = (int)sr >> 3; T.sG = (int)sg >> 2; T.sB = (int)sb >> 3;
  T.glintLo = s_sunCol - 18; T.glintHi = s_sunCol + 18;
  T.ro = (int)(s_t * 6); T.ro2 = (int)(s_t * 4.3f);
  T.ripAmp = (int)(W->ripple * 16);
  T.co = (int)(s_t * 5); T.co2 = (int)(s_t * 2.2f);
  T.foamPh = (int)(s_t * 14);
  makeStepTable();
  {
    int m = 0;
    for (int b = 0; b < 64 * 64; b++) m = s_mem->hmax[b] > m ? s_mem->hmax[b] : m;
    s_topH = m;
  }
  s_mf.camH256 = s_cam.h * 256;
  s_mf.topH = s_topH << 8;
  parallel(marchJob, FW);
}

// ---------------------------------------------------------------------------
// Evaluating the equations, a pixel at a time
// ---------------------------------------------------------------------------

// Fine relief on near ground: the grain lit by the sun at two scales (a
// quarter unit and a sixteenth), fading out with distance before it could
// shimmer. u, v: the world place in 1/16 units; z: distance 0-255.
static const int DETZ = 56;
// The sky at full-resolution pixel (X, r); r may be above the screen.
static inline uint16_t skyAt(int X, int r) {
  const SkyCol &q = s_skyCol[X];
  int d = r - q.hz, i = d + SKYOFF;
  uint16_t p = s_skyTab[i < 0 ? 0 : i >= SKYN ? SKYN - 1 : i];
  int up = -d; // rows above the horizon
  if (up > 4 && up < 140) { // the cloud band, lit on top, shaded beneath
    int cy = (up * 9) >> 5;
    if (cy < CH) {
      int a = s_clouds[cy * CW + q.cx];
      if (a >= 8) {
        int a2 = cy + 2 < CH ? s_clouds[(cy + 2) * CW + q.cx] : 0;
        int k = 158 + (((a - a2) * 117) >> 6); // 0.62 + (a - a2) / 140, in 1/256
        k = k < 38 ? 38 : k > 255 ? 255 : k;
        p = mix565(p, s_cloudTab[k >> 3], (a * 243) >> 8);
      }
    }
  }
  if (q.glow && up >= 0 && up < 120) { int w = 120 - up; p = mix565(p, s_glowC, (q.glow * w * w) >> 14); }
  int dxi = X - s_sunXi;
  if (dxi > -89 && dxi < 89) {
    float dx = X + 0.5f - s_sunFX, dy = r + 0.5f - s_sunFY;
    if (dy > -88 && dy < 88) {
      float d2 = dx * dx + dy * dy;
      if (s_tod != T_NIGHT) {
        if (d2 < 88 * 88) p = mix565(p, s_sunC, 22);
        if (d2 < 48 * 48) p = mix565(p, s_sunC, 36);
        if (d2 < 24 * 24) p = mix565(p, s_sunC, 80);
        if (d2 < 12 * 12) p = s_sunCore;
      } else {
        if (d2 < 44 * 44) p = mix565(p, s_moonC, 18);
        if (d2 < 18 * 18) p = mix565(p, s_moonC, 40);
        if (d2 < 10 * 10) p = s_moonCore;
        float ex = dx - 3.2f, ey = dy + 2;
        if (ex * ex + ey * ey < 8 * 8) p = s_moonDark; // its shadowed side
      }
    }
  }
  return p;
}

static inline uint16_t relief(uint16_t c, int u, int v, int z) {
  if (z >= DETZ) return c;
  const int8_t *rel = s_mem->rel;
  int d = rel[((v >> 2) & 63) * 64 + ((u >> 2) & 63)] + (rel[(v & 63) * 64 + (u & 63)] >> 1);
  int k = 256 + d * (DETZ - z) / DETZ;
  int R = ((c >> 11) * k) >> 8, G = (((c >> 5) & 63) * k) >> 8, B = ((c & 31) * k) >> 8;
  return (uint16_t)(((R > 31 ? 31 : R) << 11) | ((G > 63 ? 63 : G) << 5) | (B > 31 ? 31 : B));
}

// The last knot at or above y16 in a column (-1: the sky).
static inline int knotAt(const Knot *C, int n, int y16) {
  int lo = 0, hi = n - 1, k = -1;
  while (lo <= hi) {
    int m = (lo + hi) >> 1;
    if (C[m].y <= y16) { k = m; lo = m + 1; } else hi = m - 1;
  }
  return k;
}

// The reflection water shows at row r of a column: the column itself at
// the mirror row above the water's top (wt, 1/16 rows), the row wavering a
// little - the shore, the mountains, the sky - darkened a touch. A column
// is made from the top down, so that row is already in col (above the
// screen it is the sky).
static NOINL uint16_t skyAbove(int X, int r) { return skyAt(X, r); } // (rare: kept out of the water loop)
static inline uint16_t mirrorAt(const uint16_t *col, int X, int wt, int r) {
  int mr = (2 * wt - (r * 16 + 8) + s_wob[r] * 4) >> 4;
  if (mr >= r) mr = r - 1;
  uint16_t sc = mr >= 0 ? col[mr] : skyAbove(X, mr);
  return (uint16_t)((((sc >> 11) * 7 >> 3) << 11) | ((((sc >> 5) & 63) * 7 >> 3) << 5) | ((sc & 31) * 7 >> 3));
}

// The land at y16 (row r), in the span of knot k.
static inline uint16_t landAt(const Knot *C, int k, int n, int y16, int X, int r, const uint16_t *col) {
  const Knot &a = C[k];
  if (k + 1 >= n) return a.fl & KF_WATER ? mix565(a.c, mirrorAt(col, X, a.wt, r), s_rowA[r]) : relief(a.c, a.u, a.v, a.z);
  const Knot &b = C[k + 1];
  int span = b.y - a.y;
  int t = span > 0 ? (y16 - a.y) * 256 / span : 0;
  t = t < 0 ? 0 : t > 256 ? 256 : t;
  uint16_t c = unspread(lerpSpread(spread(a.c), spread(b.c), t >> 3));
  if (a.fl & KF_WATER) return mix565(c, mirrorAt(col, X, a.wt, r), s_rowA[r]);
  int u = a.u + (((int8_t)(b.u - a.u) * t) >> 8), v = a.v + (((int8_t)(b.v - a.v) * t) >> 8);
  int z = a.z + (((b.z - a.z) * t) >> 8);
  return relief(c, u, v, z);
}

// ---------------------------------------------------------------------------
// Bands
// ---------------------------------------------------------------------------
//
// The panel is portrait: a screen column is one of its rows. So the screen
// is made BW columns at a time, straight in the panel's order - each column
// its rays' knots merged in fast memory and its equation evaluated from the
// top of the screen to the bottom in one go, written along a panel row.
// Both cores take the next band from a shared counter: compose the columns,
// add the stars, replay the recorded picture (turned to the panel's axes),
// and swap the bytes for the bus. This core also sends finished bands in
// order between its own, each in one transfer left going while it works.
// A band waits for its slot until the band SLOTS before it is out.

static const int BW = 24, BANDS = SW / BW, SLOTS = 5;
static uint16_t *s_port[SLOTS] = {}; // bands in the panel's order: BW rows of SH pixels
static int s_nextBand = 0;
static volatile int s_sentBands = 0; // bands wholly out (the last one sent may still be going)
static volatile uint8_t s_ready[BANDS];
static Knot s_cbuf[2][MAXK];        // a column being made, per core
static RKnot s_ctmp[2][MAXK * 2];   // and the merge's scratch
static int s_sendNext = 0;                        // the next band to send
static int s_pumpCore = -1;                       // the core that sends (it checks between columns)
static bool trySend();
static int16_t s_colTop[SW];                      // each column's farthest knot (stars show above it)

#ifndef PC_SIM
static Arduino_ESP32QSPI *s_bus = nullptr; // the DMA path, when the send buffers are DMA-capable
static bool s_sendOpen = false;            // a band still going out
#endif

// Where the band time goes, per core: compose, replay, swap, send, wait.
static volatile uint32_t s_prof[2][5];
static inline int coreNo() {
#ifndef PC_SIM
  return xPortGetCoreID() & 1;
#else
  return 0;
#endif
}
// The loops below are each their own small function (see NOINL).

// Sky rows [r, rEnd) of column X, one value for each pair of rows.
IRAM_ATTR static NOINL void skyRun(uint16_t *p, int X, int r, int rEnd) {
  const int dx = X - s_sunXi;
  if (dx > -89 && dx < 89) { // the sun's (or moon's) columns: the full sum
    for (; r < rEnd; r += 2) {
      uint16_t c = skyAt(X, r);
      *p++ = c;
      if (r + 1 < rEnd) *p++ = c;
    }
    return;
  }
  const int hz = s_skyCol[X].hz, glow = s_skyCol[X].glow;
  const uint8_t *cl = s_clouds + s_skyCol[X].cx;
  const uint16_t *tab = s_skyTab;
  for (; r < rEnd; r += 2) {
    int up = hz - r, i = SKYOFF - up;
    uint16_t c = tab[i < 0 ? 0 : i >= SKYN ? SKYN - 1 : i];
    if (up > 4 && up < 140) { // the cloud band, lit on top, shaded beneath
      int cy = (up * 9) >> 5;
      if (cy < CH) {
        int a = cl[cy * CW];
        if (a >= 8) {
          int a2 = cy + 2 < CH ? cl[(cy + 2) * CW] : 0;
          int k = 158 + (((a - a2) * 117) >> 6);
          k = k < 38 ? 38 : k > 255 ? 255 : k;
          c = mix565(c, s_cloudTab[k >> 3], (a * 243) >> 8);
        }
      }
    }
    if (glow && up >= 0 && up < 120) { int w = 120 - up; c = mix565(c, s_glowC, (glow * w * w) >> 14); }
    *p++ = c;
    if (r + 1 < rEnd) *p++ = c;
  }
}

// n rows of land between two knots: the colour fades from ca to cb (spread
// form) as t (16.16) climbs by dt a row; near ground gets the relief, read
// at the world place uv - u and v (1/16 units, 8.8 fixed, only their low
// bits matter) packed in one word, stepping by uvS.
IRAM_ATTR static NOINL void landRun(uint16_t *p, int n, int t, int dt, uint32_t ca, uint32_t cb, uint32_t uv, uint32_t uvS, int amp) {
  if (!amp) {
    for (; n > 0; n--, t += dt) {
      uint32_t w = (uint32_t)t >> 11;
      *p++ = unspread(((ca * (32 - w) + cb * w) >> 5) & 0x07E0F81F);
    }
    return;
  }
  const int8_t *rel = s_mem->rel;
  for (; n > 0; n--, t += dt, uv += uvS) {
    uint32_t w = (uint32_t)t >> 11;
    uint32_t c = ((ca * (32 - w) + cb * w) >> 5) & 0x07E0F81F;
    uint32_t ui = uv >> 24, vi = (uv >> 8) & 255;
    int d = rel[((vi >> 2) << 6) | (ui >> 2)] + (rel[((vi & 63) << 6) | (ui & 63)] >> 1);
    int kk = 256 + ((d * amp) >> 8);
    int R = ((int)((c >> 11) & 31) * kk) >> 8, G = ((int)((c >> 21) & 63) * kk) >> 8, B = ((int)(c & 31) * kk) >> 8;
    *p++ = (uint16_t)(((R > 31 ? 31 : R) << 11) | ((G > 63 ? 63 : G) << 5) | (B > 31 ? 31 : B));
  }
}

// Water rows [r, rEnd) in knot k's span: its own colour, with the column
// above it mirrored (see mirrorAt).
IRAM_ATTR static NOINL void waterRun(const Knot &a, const Knot &b, int X, int r, int rEnd, uint16_t *p, const uint16_t *col, int t, int dt) {
  // All in the spread form: the water's colour fades from a to b; the
  // mirrored pixel is darkened to 7/8 and laid over it by the row's strength.
  const uint32_t M = 0x07E0F81F, ca = spread(a.c), cb = spread(b.c);
  const int m0 = 2 * a.wt - 8;
  if (r == 0 && r < rEnd) { // nothing above yet: the sky's own sum
    *p++ = mix565(a.c, mirrorAt(col, X, a.wt, 0), s_rowA[0]);
    r++;
    t += dt;
  }
  // No calls in here (each call costs the loop most of its registers): a
  // mirror row above the screen reads the top row, sky as well.
  for (; r < rEnd; r++, p++, t += dt) {
    const uint32_t w = (uint32_t)(t < 0 ? 0 : t > 65535 ? 65535 : t) >> 11;
    const uint32_t c = ((ca * (32 - w) + cb * w) >> 5) & M;
    int mr = (m0 - r * 16 + s_wob[r] * 4) >> 4;
    mr = mr >= r ? r - 1 : mr < 0 ? 0 : mr;
    const uint32_t sc = spread(col[mr]);
    const uint32_t d = ((sc * 7) >> 3) & M;
    const uint32_t ra = ((uint32_t)s_rowA[r] + 4) >> 3;
    *p = unspread(((c * (32 - ra) + d * ra) >> 5) & M);
  }
}

// Rows [r, rEnd) of a column inside knot k's span, along p: one division
// for the span, then everything steps down the rows by additions alone.
static inline void fillSpan(const Knot *C, int k, int n, int X, int r, int rEnd, uint16_t *p, const uint16_t *col) {
  const Knot &a = C[k];
  const Knot &b = k + 1 < n ? C[k + 1] : a;
  int span = b.y - a.y;
  int d0 = r * 16 + 8 - a.y;
  int dt = 0, t = 0; // 16.16: where row r's centre is in the span, and a row's step
  if (span > 0) {
    int inv = (1 << 26) / span; // 2^26 / span: one division for the span
    dt = inv >> 6;
    t = (int)(((int64_t)d0 * inv) >> 10);
  }
  if (a.fl & KF_WATER) { waterRun(a, b, X, r, rEnd, p, col, t, dt); return; }
  // Rows here lie inside the span, so t stays in [0, 1); clamped anyway.
  t = t < 0 ? 0 : t > 65535 ? 65535 : t;
  if (t + (int64_t)dt * (rEnd - r - 1) > 65535) dt = rEnd - r > 1 ? (65535 - t) / (rEnd - r - 1) : 0;
  int zt = (a.z + b.z) >> 1;
  int amp = zt < DETZ ? ((DETZ - zt) << 8) / DETZ : 0; // relief strength for the span, /256
  uint32_t uv = 0, uvS = 0;
  if (amp) {
    int du = (int8_t)(b.u - a.u), dv = (int8_t)(b.v - a.v);
    uint32_t U = (uint32_t)(a.u * 256 + du * (t >> 8)), V = (uint32_t)(a.v * 256 + dv * (t >> 8));
    uint32_t uS = (uint32_t)(((int64_t)du * dt) >> 8), vS = (uint32_t)(((int64_t)dv * dt) >> 8);
    uv = (U << 16) + (V & 0xFFFF);
    uvS = (uS << 16) + (vS & 0xFFFF);
  }
  landRun(p, rEnd - r, t, dt, spread(a.c), spread(b.c), uv, uvS, amp);
}

// A whole screen column, top to bottom, along p.
IRAM_ATTR static NOINL void composeCol(const Knot *C, int n, int X, uint16_t *p) {
  uint16_t *const col = p;
  int k = -1, r = 0;
  while (r < SH) {
    int edge = k + 1 < n ? C[k + 1].y : 32767; // where the next knot's span begins
    int rEnd = edge >> 4;                       // rows wholly above it
    if (rEnd > SH) rEnd = SH;
    if (rEnd > r) {
      if (k < 0) skyRun(p, X, r, rEnd);
      else if (rEnd - r <= 2) { // dense ground: a row or two between knots, evaluated directly
        for (int rr = r; rr < rEnd; rr++) p[rr - r] = landAt(C, k, n, rr * 16 + 8, X, rr, col);
      }
      else fillSpan(C, k, n, X, r, rEnd, p, col);
      p += rEnd - r;
      r = rEnd;
    }
    if (r >= SH) break;
    // Row r holds the edge: past every knot that starts inside it, and the
    // pixel blends the two sides by how much of the row each covers.
    int k2 = k + 1;
    while (k2 + 1 < n && C[k2 + 1].y < (r + 1) * 16) k2++;
    int cover = (r + 1) * 16 - edge; // 1/16 rows below the edge
    // Above the edge: the pixel just made above it (it differs from the
    // colour inside this row by a row's change at most). Below: the knot
    // that starts here, as its own row would show it.
    uint16_t up = r > 0 ? p[-1] : k < 0 ? skyAt(X, r) : landAt(C, k, n, (r * 16 + edge) >> 1, X, r, col);
    const Knot &e = C[k2];
    uint16_t dn = (e.fl & KF_WATER) ? mix565(e.c, mirrorAt(col, X, e.wt, r), s_rowA[r]) : relief(e.c, e.u, e.v, e.z);
    *p++ = mix565(up, dn, cover >= 16 ? 255 : cover * 16);
    r++;
    k = k2;
  }
}

// The screen column shown on panel row pr, and where band k's columns are.
static inline int colOfRow(int pr, bool fl) { return fl ? pr : SW - 1 - pr; }
static inline void bandCols(int k, bool fl, int &x0, int &x1) {
  x0 = fl ? k * BW : SW - (k + 1) * BW;
  x1 = x0 + BW;
}
// Screen pixel (X, y) of band k in its buffer.
static inline uint16_t *bandPx(uint16_t *buf, int k, bool fl, int X, int y) {
  int j = (fl ? X : SW - 1 - X) - k * BW;
  return buf + j * SH + (fl ? SH - 1 - y : y);
}

IRAM_ATTR static NOINL void composeBand(uint16_t *buf, int k, bool fl) {
  if (s_loadingBg) {
    uint16_t g[SH];
    for (int r = 0; r < SH; r++) { float y = r * 0.5f; g[r] = rgb565(12 + y * 0.2f, 14 + y * 0.25f, 34 + y * 0.4f); }
    for (int j = 0; j < BW; j++)
      for (int r = 0; r < SH; r++) buf[j * SH + (fl ? SH - 1 - r : r)] = g[r];
    return;
  }
  const int cn = coreNo();
  Knot *C = s_cbuf[cn];
  for (int j = 0; j < BW; j++) {
    int X = colOfRow(k * BW + j, fl);
    int n = makeCol(X, C, s_ctmp[cn]);
    s_colTop[X] = n ? C[0].y : 32767;
    composeCol(C, n, X, buf + j * SH);
    if (cn == s_pumpCore) trySend(); // keep the panel's bus busy
  }
  // Stars, where the sky shows.
  int x0, x1;
  bandCols(k, fl, x0, x1);
  for (int s2 = 0; s2 < s_nStar; s2++) {
    const Star &sr = s_star[s2];
    if (sr.x < x0 || sr.x >= x1 || sr.y < 0 || sr.y >= SH) continue;
    if (s_colTop[sr.x] <= sr.y * 16 + 8) continue;
    uint16_t *q = buf + ((fl ? sr.x : SW - 1 - sr.x) - k * BW) * SH + sr.y;
    *q = mix565(*q, 0xffff, sr.a);
  }
  // The columns were made top first; turned over, the panel wants them the other way.
  if (fl)
    for (int j = 0; j < BW; j++) {
      uint16_t *a = buf + j * SH, *b = a + SH - 1;
      while (a < b) { uint16_t t = *a; *a++ = *b; *b-- = t; }
    }
}

// The recorded picture is in the game's half-resolution landscape
// coordinates; the band is in the panel's (portrait) pixels. Raster draws
// into the band with its rows the panel's rows: (x, y) -> (y, FW - x), or
// (FH - y, x) when the screen is turned over - a quarter turn either way,
// so ellipses swap their radii and turned ones their angle.
static inline void toPanel(bool fl, float x, float y, float &ox, float &oy) {
  if (fl) { ox = FH - y; oy = x; }
  else { ox = y; oy = FW - x; }
}

// Fills screen pixels [X0, X1) x [Y0, Y1) of band k.
IRAM_ATTR static void fillScreenRect(uint16_t *buf, int k, bool fl, int X0, int Y0, int X1, int Y1, uint16_t col) {
  int bx0, bx1;
  bandCols(k, fl, bx0, bx1);
  if (X0 < bx0) X0 = bx0;
  if (X1 > bx1) X1 = bx1;
  if (Y0 < 0) Y0 = 0;
  if (Y1 > SH) Y1 = SH;
  if (X0 >= X1 || Y0 >= Y1) return;
  for (int X = X0; X < X1; X++) {
    uint16_t *p = bandPx(buf, k, fl, X, fl ? Y1 - 1 : Y0);
    for (int y = Y0; y < Y1; y++) *p++ = col;
  }
}

// One glyph at full resolution: each font pixel a px square.
IRAM_ATTR static void glyphBand(uint16_t *buf, int k, bool fl, int lx, int ly, unsigned char ch, int px, uint16_t col) {
  for (int cx = 0; cx < 5; cx++) {
    uint8_t bits = font[ch * 5 + cx];
    for (int cy = 0; cy < 8; cy++, bits >>= 1)
      if (bits & 1) fillScreenRect(buf, k, fl, lx + cx * px, ly + cy * px, lx + cx * px + px, ly + cy * px + px, col);
  }
}

// The shapes that make up most of the picture - lines (the rings are 64
// each), ellipses and polygons - filled here rather than through Raster:
// the same pixel-centre rules and blend, without a division per edge per
// row or the layers of calls. Coordinates are the band's full-resolution
// panel pixels; B.top is the band's first panel row.
struct PBand { uint16_t *buf; int top; };

static inline int roundAway(float x) { return x >= 0 ? (int)(x + 0.5f) : -(int)(-x + 0.5f); }
// Pixel range covered by [a, b) sampling at pixel centres, never less than a
// pixel for anything at least ~1/3 px wide (as Raster's cover()).
static inline void coverPx(float a, float b, int &i0, int &i1) {
  i0 = roundAway(a);
  i1 = roundAway(b);
  if (i1 <= i0 && b - a > 0.35f) i1 = i0 + 1;
}
static inline void pSpan(const PBand &B, int y, int x0, int x1, uint16_t c, uint8_t a) {
  if (x0 < 0) x0 = 0;
  if (x1 > SH) x1 = SH;
  if (x1 <= x0) return;
  uint16_t *p = B.buf + (y - B.top) * SH + x0, *e = p + (x1 - x0);
  const uint32_t a6 = ((uint32_t)a + 2) >> 2; // the blend in 1/64 steps: red and blue in one multiply, green in another
  if (a6 >= 64) { while (p < e) *p++ = c; return; }
  if (!a6) return;
  const uint32_t ia = 64 - a6, crb = (c & 0xF81Fu) * a6, cg = (c & 0x07E0u) * a6;
  for (; p < e; p++) {
    const uint32_t d = *p;
    *p = (uint16_t)(((((d & 0xF81Fu) * ia + crb) >> 6) & 0xF81Fu) | ((((d & 0x07E0u) * ia + cg) >> 6) & 0x07E0u));
  }
}
// A convex polygon, hard-edged, up to 16 points.
IRAM_ATTR static NOINL void pPoly(const PBand &B, const float *xy, int n, uint16_t c, uint8_t a) {
  float ymin = xy[1], ymax = xy[1];
  for (int i = 1; i < n; i++) {
    float y = xy[i * 2 + 1];
    ymin = y < ymin ? y : ymin;
    ymax = y > ymax ? y : ymax;
  }
  int r0 = (int)ceilf(ymin - 0.5f), r1 = (int)floorf(ymax - 0.5f);
  if (r0 < B.top) r0 = B.top;
  if (r1 > B.top + BW - 1) r1 = B.top + BW - 1;
  if (r0 > r1) return;
  // Each edge once: its rows, a point and its slope.
  float ex[16], ey[16], em[16], elo[16], ehi[16];
  int ne = 0;
  for (int i = 0; i < n; i++) {
    int j = i + 1 < n ? i + 1 : 0;
    float x0 = xy[i * 2], y0 = xy[i * 2 + 1], x1 = xy[j * 2], y1 = xy[j * 2 + 1];
    if (y0 == y1) continue;
    float lo = y0 < y1 ? y0 : y1, hi = y0 < y1 ? y1 : y0;
    if (hi <= r0 + 0.5f || lo > r1 + 0.5f) continue;
    ex[ne] = x0; ey[ne] = y0; em[ne] = (x1 - x0) / (y1 - y0); elo[ne] = lo; ehi[ne] = hi;
    ne++;
  }
  for (int yi = r0; yi <= r1; yi++) {
    float yc = yi + 0.5f, xl = 1e9f, xr = -1e9f;
    for (int e = 0; e < ne; e++) {
      if (elo[e] <= yc && yc < ehi[e]) {
        float x = ex[e] + (yc - ey[e]) * em[e];
        xl = x < xl ? x : xl;
        xr = x > xr ? x : xr;
      }
    }
    if (xr < xl || xl > 30000 || xr < -30000) continue;
    if (xl < -1) xl = -1;
    if (xr > 30000) xr = 30000;
    int i0, i1;
    coverPx(xl, xr, i0, i1);
    pSpan(B, yi, i0, i1, c, a);
  }
}
// A line w wide (half-resolution units, as recorded) between two panel
// points in half-resolution units: a quad, as Raster::line.
static void pLine(const PBand &B, float x0, float y0, float x1, float y1, float w, uint16_t c, uint8_t a) {
  float lo = (y0 < y1 ? y0 : y1) - w, hi = (y0 < y1 ? y1 : y0) + w;
  if (hi * 2 < B.top || lo * 2 >= B.top + BW) return;
  float dx = x1 - x0, dy = y1 - y0, len = sqrtf(dx * dx + dy * dy);
  if (len < 0.01f) return;
  if (w < 1) w = 1;
  float k = w / len; // twice the half width over the length, at full resolution
  float nx = -dy * k, ny = dx * k;
  x0 *= 2; y0 *= 2; x1 *= 2; y1 *= 2;
  float q[8] = {x0 + nx, y0 + ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, x0 - nx, y0 - ny};
  pPoly(B, q, 4, c, a);
}
// A rectangle, corner and size in half-resolution panel units (as Raster::rect).
static void pRect(const PBand &B, float x, float y, float w, float h, uint16_t c, uint8_t a) {
  x *= 2; y *= 2; w *= 2; h *= 2;
  if (w <= 0 || h <= 0) return;
  float xr = x + w;
  if (x > 30000 || xr < -30000) return;
  if (x < -1) x = -1;
  if (xr > 30000) xr = 30000;
  int x0, x1, y0, y1;
  coverPx(x, xr, x0, x1);
  coverPx(y, y + h, y0, y1);
  if (y0 < B.top) y0 = B.top;
  if (y1 > B.top + BW) y1 = B.top + BW;
  for (int yy = y0; yy < y1; yy++) pSpan(B, yy, x0, x1, c, a);
}
// An axis-aligned ellipse, centre and radii in half-resolution panel units.
IRAM_ATTR static NOINL void pEllipse(const PBand &B, float cx, float cy, float rx, float ry, uint16_t c, uint8_t a) {
  cx *= 2; cy *= 2; rx *= 2; ry *= 2;
  if (cy + ry < B.top || cy - ry >= B.top + BW) return;
  if (rx < 0.3f || ry < 0.3f) {
    int y = (int)floorf(cy);
    if (rx >= 0.15f && ry >= 0.15f && y >= B.top && y < B.top + BW) pSpan(B, y, (int)floorf(cx), (int)floorf(cx) + 1, c, a);
    return;
  }
  int r0 = (int)ceilf(cy - ry - 0.5f), r1 = (int)floorf(cy + ry - 0.5f);
  if (r0 < B.top) r0 = B.top;
  if (r1 > B.top + BW - 1) r1 = B.top + BW - 1;
  const float iry = 1 / ry;
  for (int yi = r0; yi <= r1; yi++) {
    float dy = (yi + 0.5f - cy) * iry, q = 1 - dy * dy;
    if (q <= 0) continue;
    float hw = rx * sqrtf(q);
    int i0, i1;
    coverPx(cx - hw, cx + hw, i0, i1);
    pSpan(B, yi, i0, i1, c, a);
  }
}

// The recorded picture, at full resolution with hard edges (at full
// resolution they are already fine, and smoothing every shape in every
// band cost about a fifth of the frame).
IRAM_ATTR static NOINL void replayBand(uint16_t *buf, int k, bool fl) {
  Raster::target(buf, SH, BW, k * BW);
  Raster::setScale(2);
  Raster::smooth(false);
  int x0, x1;
  bandCols(k, fl, x0, x1);
  const float turn = fl ? PI_F / 2 : -PI_F / 2;
  const PBand B = {buf, k * BW};
  for (int i = 0; i < s_nOps; i++) {
    const Op &o = s_ops[i];
    if (o.x1 < x0 || o.x0 >= x1) continue;
    const float *f = s_fpool + o.at;
    float ax, ay, bx, by;
    switch (o.kind) {
      case OP_POLY: {
        float q[32];
        for (int v = 0; v < o.n; v++) { toPanel(fl, f[v * 2], f[v * 2 + 1], q[v * 2], q[v * 2 + 1]); q[v * 2] *= 2; q[v * 2 + 1] *= 2; }
        pPoly(B, q, o.n, o.c, o.a);
        break;
      }
      case OP_LINE:
        toPanel(fl, f[0], f[1], ax, ay);
        toPanel(fl, f[2], f[3], bx, by);
        pLine(B, ax, ay, bx, by, f[4], o.c, o.a);
        break;
      case OP_ELLIPSE: toPanel(fl, f[0], f[1], ax, ay); pEllipse(B, ax, ay, f[3], f[2], o.c, o.a); break;
      case OP_ELLROT: toPanel(fl, f[0], f[1], ax, ay); Raster::ellipseRot(ax, ay, f[2], f[3], f[4] + turn, o.c, o.a); break;
      case OP_RECT:
      case OP_RRECT:
        // The corner that becomes the top left: (x, y + h) turned over, (x + w, y) not.
        if (fl) toPanel(fl, f[0], f[1] + f[3], ax, ay);
        else toPanel(fl, f[0] + f[2], f[1], ax, ay);
        if (o.kind == OP_RECT) pRect(B, ax, ay, f[3], f[2], o.c, o.a);
        else Raster::roundRect(ax, ay, f[3], f[2], f[4], o.c, o.a);
        break;
      case OP_TEXT: {
        const char *s = s_cpool + o.str;
        int x = (int)f[0] * 2, y = (int)f[1] * 2, px = o.size * 2;
        for (int c = 0; s[c]; c++) {
          const int gx = x + c * 6 * px;
          if (gx + 5 * px + 2 <= x0 || gx >= x1) continue; // not in this band's columns
          if (o.n) glyphBand(buf, k, fl, gx + 2, y + 2, (unsigned char)s[c], px, 0);
          glyphBand(buf, k, fl, gx, y, (unsigned char)s[c], px, o.c);
        }
        break;
      }
    }
  }
}

// A band is made in two stages: its land, then the recorded picture over
// it (and its bytes swapped for the bus).
static void composeStage(int k) {
  const int cn = coreNo();
  uint32_t q0 = micros();
  composeBand(s_port[k % SLOTS], k, s_gfx->flipped());
  s_prof[cn][0] += micros() - q0;
}
IRAM_ATTR static void finishStage(int k) {
  const int cn = coreNo();
  uint16_t *buf = s_port[k % SLOTS];
  uint32_t q1 = micros();
  replayBand(buf, k, s_gfx->flipped());
  uint32_t q2 = micros();
  s_prof[cn][1] += q2 - q1;
#ifndef PC_SIM
  if (s_bus) {
    // The panel takes its pixels high byte first.
    uint32_t *w = (uint32_t *)buf;
    for (int i = 0; i < BW * SH / 2; i++) { uint32_t v = w[i]; w[i] = ((v >> 8) & 0x00FF00FF) | ((v << 8) & 0xFF00FF00); }
  }
#endif
  s_prof[cn][2] += micros() - q2;
  __atomic_store_n(&s_ready[k], 1, __ATOMIC_RELEASE);
}

static void sendBand(int k) {
#ifndef PC_SIM
  if (s_bus) {
    // The last band must be out before the window changes; this one is
    // left going out (one transfer: the bus takes up to 32 KB at once)
    // while the next is made.
    if (s_sendOpen) { s_bus->pixelsEnd(); s_sendOpen = false; }
    Arduino_TFT *tft = static_cast<Arduino_TFT *>(s_panel);
    tft->writeAddrWindow(0, k * BW, SH, BW);
    s_bus->pixelsBegin();
    s_bus->pixelsQueue(s_port[k % SLOTS], SH * BW);
    s_sendOpen = true;
    return;
  }
#endif
  s_panel->draw16bitRGBBitmap(0, k * BW, s_port[k % SLOTS], SH, BW);
}

static inline int takeBand() { return __atomic_fetch_add(&s_nextBand, 1, __ATOMIC_ACQ_REL); }
static inline bool bandReady(int k) { return __atomic_load_n(&s_ready[k], __ATOMIC_ACQUIRE); }

static void drawTaken(int k) {
  composeStage(k);
  finishStage(k);
}

// On the second core: take bands until none are left.
static bool s_listDone = true;   // the picture over the land is recorded
static bool s_bandsEarly = false; // the second core started on this frame's bands already
static inline bool listDone() { return __atomic_load_n(&s_listDone, __ATOMIC_ACQUIRE); }

// While the picture over the land is still being recorded (the start of a
// frame), the second core makes the land of the bands it takes and
// finishes them once the list is done.
static void bandJob(int, int) {
  int pend[SLOTS], np = 0, ip = 0;
  for (;;) {
    if (ip < np && listDone()) { finishStage(pend[ip++]); continue; }
    int k = takeBand();
    if (k >= BANDS) break;
    uint32_t w0 = micros();
    while (k - SLOTS >= s_sentBands) // its slot is still waiting to go out
      if (ip < np && listDone()) finishStage(pend[ip++]); // (which may be one of these)
    s_prof[0][4] += micros() - w0;
    if (ip == np && listDone()) { drawTaken(k); continue; }
    composeStage(k);
    pend[np++] = k;
  }
  if (ip < np) {
    uint32_t w0 = micros();
    while (!listDone()) { for (volatile int d = 0; d < 50; d++) {} }
    s_prof[0][4] += micros() - w0;
    while (ip < np) finishStage(pend[ip++]);
  }
}

// Sends the next band if it is made and the bus is free (never waits).
static bool trySend() {
  if (s_sendNext >= BANDS || !bandReady(s_sendNext)) return false;
#ifndef PC_SIM
  if (s_bus && s_sendOpen && GPSPI2.cmd.usr) return false; // the panel's bus (SPI2) still busy
#endif
  uint32_t w1 = micros();
  sendBand(s_sendNext);
  s_prof[1][3] += micros() - w1;
  s_sentBands = s_sendNext; // sending it finished the one before
  s_sendNext++;
  return true;
}
// Sends the next band, waiting for it to be made and for the bus.
static void sendWait() {
  uint32_t w0 = micros();
  while (!bandReady(s_sendNext)) {} // the other core is finishing it
  uint32_t w1 = micros();
  s_prof[1][4] += w1 - w0;
  sendBand(s_sendNext);
  s_prof[1][3] += micros() - w1;
  s_sentBands = s_sendNext;
  s_sendNext++;
}

static void resetBands() {
  memset((void *)s_ready, 0, sizeof(s_ready));
  s_sentBands = 0;
  s_sendNext = 0;
  s_pumpCore = coreNo();
  __atomic_store_n(&s_nextBand, 0, __ATOMIC_RELEASE);
}

// Right after the march: the second core starts on the bands' land while
// this one records the things in the air and the text. Nothing may use the
// second core until renderBands.
static void startBandsEarly() {
#ifndef PC_SIM
  if (!s_worker) return;
  resetBands();
  __atomic_store_n(&s_listDone, false, __ATOMIC_RELEASE);
  s_bandsEarly = true;
  runAsync(bandJob);
#endif
}

static void renderBands(bool both) {
#ifdef PC_SIM
  both = false;
#endif
  if (s_bandsEarly) {
    s_bandsEarly = false;
    s_pumpCore = coreNo();
    __atomic_store_n(&s_listDone, true, __ATOMIC_RELEASE);
  } else {
    resetBands();
    if (both) runAsync(bandJob);
  }
  while (s_sendNext < BANDS) {
    if (trySend()) continue;
    int k = __atomic_load_n(&s_nextBand, __ATOMIC_ACQUIRE) < BANDS ? takeBand() : BANDS;
    if (k >= BANDS) { sendWait(); continue; }
    while (k - SLOTS >= s_sentBands) sendWait(); // free its slot first
    drawTaken(k);
  }
  s_pumpCore = -1;
  waitAsync();
#ifndef PC_SIM
  if (s_sendOpen) { s_bus->pixelsEnd(); s_sendOpen = false; }
#endif
}

// ---------------------------------------------------------------------------
// Things in the air: projection, depth-tested
// ---------------------------------------------------------------------------

static bool project(float wx, float wy, float wz, float &sx, float &sy, float &zc) {
  float dx = wx - s_cam.x, dy = wy - s_cam.y;
  float fx = cosf(s_cam.yaw), fy = sinf(s_cam.yaw);
  zc = dx * fx + dy * fy;
  float xc = -dx * fy + dy * fx;
  if (zc < NEAR) return false;
  sx = FW / 2 + xc / zc * SCALE;
  sy = s_cam.horizon + (s_cam.h - wz) / zc * SCALE + (sx - FW / 2) * tanf(s_cam.roll);
  return true;
}

static inline uint8_t depthByte(float z) { return (uint8_t)clampf(z / ZFAR * 250, 0, 252); }
// Whether a point at half-resolution (sx, sy), distance zc, shows in front
// of the land: the ray's nearest knot whose top is at or above that row is
// the ground there (none: the sky). Knots run nearest first, tops rising.
static inline bool visibleAt(float sx, float sy, float zc) {
  int ix = (int)sx, iy = (int)sy;
  if (ix < 0 || iy < 0 || ix >= FW || iy >= FH) return true;
  const RKnot *R = s_ray + ix * MAXK;
  int lo = 0, hi = s_rayN[ix], lim = (iy + 1) * 32;
  while (lo < hi) {
    int m = (lo + hi) >> 1;
    if (R[m].y < lim) hi = m; else lo = m + 1;
  }
  if (lo >= s_rayN[ix]) return true;
  return depthByte(zc) < (((R[lo].z & 0xFE) * 250 / 255) & 0xFE);
}
static float hazeOf(float zc) { return 1 - expf(-W->fogDensity * zc / ZFAR); }

static uint16_t litColor(uint32_t base, float nx, float ny, float nz, float zc) {
  const float LX = -cosf(W->sunEl), LY = -0.25f, LZ = sinf(W->sunEl) + 0.25f;
  float lit = (0.72f + 0.42f * fmaxf(0, (nx * LX + ny * LY + nz * LZ) / sqrtf(LX * LX + LY * LY + LZ * LZ))) * fmaxf(0.55f, W->lightK);
  float r, g, b, fr, fg, fb, sr, sg, sb;
  unhex(base, r, g, b);
  unhex(W->haze, fr, fg, fb);
  unhex(W->sun, sr, sg, sb);
  float f = hazeOf(zc);
  sr = lerpf(255, sr, 0.45f); sg = lerpf(255, sg, 0.45f); sb = lerpf(255, sb, 0.45f);
  r *= lit * sr / 255; g *= lit * sg / 255; b *= lit * sb / 255;
  return rgb565(lerpf(r, fr, f), lerpf(g, fg, f), lerpf(b, fb, f));
}

// --- wind rings --------------------------------------------------------------------------

struct Ring { bool on, passed, gate; float x, y, z, dir, passT; };
static bool s_gateUp = false; // story: enough wishes, the rings turn gold
static const int NRG = 6;
static Ring s_ring[NRG];
static float s_lastRX, s_lastRY, s_lastRDir, s_lastRZ;
static const float RING_R = 10;

// A ring of wind: 32 segments round a circle standing across the way, a
// soft glow and a bright core, each segment hidden where land is nearer.
// Passed, it widens and fades.
static void drawRing(const Ring &g) {
  float dx = g.x - s_cam.x, dy = g.y - s_cam.y;
  if (dx * dx + dy * dy > ZFAR * ZFAR) return;
  float grow = g.passed ? 1 + g.passT * 1.5f : 1, fade = g.passed ? clampf(1 - g.passT * 1.6f, 0, 1) : 1;
  if (fade <= 0) return;
  float ux = -sinf(g.dir), uy = cosf(g.dir);
  float px = 0, py = 0, pz = 0;
  bool pok = false;
  uint32_t core = g.passed ? 0xc8ffd8 : g.gate ? 0xfff8b0 : 0xfff2c8, glow = g.passed ? 0x80ffb0 : g.gate ? 0xffb020 : 0xffc870;
  float glowK = g.gate ? 1.8f + 0.5f * sinf(s_t * 6) : 1; // a gate shimmers
  for (int k = 0; k <= 32; k++) {
    float a = k * 2 * PI_F / 32 + s_t * 0.3f;
    float wx = g.x + ux * cosf(a) * RING_R * grow, wy = g.y + uy * cosf(a) * RING_R * grow, wz = g.z + sinf(a) * RING_R * grow;
    float sx = 0, sy = 0, zc = 0;
    bool ok = project(wx, wy, wz, sx, sy, zc) && zc > 3;
    if (ok && pok && visibleAt((sx + px) / 2, (sy + py) / 2, (zc + pz) / 2)) {
      float w = clampf(1.3f * SCALE / zc, 0.7f, 3.5f);
      float f = 1 - hazeOf(zc) * 0.85f;
      line(px, py, sx, sy, w * 2.4f * (g.gate ? 1.6f : 1), rgb(glow), (uint8_t)fminf(255, 70 * f * fade * glowK));
      line(px, py, sx, sy, w * 0.8f, rgb(core), (uint8_t)(230 * f * fade));
    }
    px = sx; py = sy; pz = zc; pok = ok;
  }
}

// Where the next ring goes: a turn of up to half a radian, the choice of
// five that keeps lowest over the ground (so the way tends down valleys),
// raised clear of everything near it.
static void spawnRing(int k) {
  float bestDir = s_lastRDir, bestH = 1e9f;
  for (int c = 0; c < 5; c++) {
    float d = s_lastRDir + frange(-0.55f, 0.55f);
    float h = 0;
    for (float s = 40; s <= 150; s += 22) h = fmaxf(h, groundAt(s_lastRX + cosf(d) * s, s_lastRY + sinf(d) * s));
    if (h < bestH) { bestH = h; bestDir = d; }
  }
  float dist = frange(120, 165);
  Ring &g = s_ring[k];
  g.on = true; g.passed = false; g.passT = 0; g.gate = s_gateUp;
  g.dir = bestDir;
  g.x = s_lastRX + cosf(bestDir) * dist;
  g.y = s_lastRY + sinf(bestDir) * dist;
  float clear = 0;
  for (int i = -2; i <= 2; i++)
    for (int j = -2; j <= 2; j++) clear = fmaxf(clear, groundAt(g.x + i * 6, g.y + j * 6));
  g.z = clampf(fmaxf(clear + 30, SEA + 34) + frange(0, 18), 0, 240);
  s_lastRX = g.x; s_lastRY = g.y; s_lastRDir = bestDir; s_lastRZ = g.z;
}

// --- lanterns and boats ------------------------------------------------------------------

struct Lantern { bool on; float x, y, z, ph, rise; }; // rise: drifting up (the ending)
static const int NL = 16;
static Lantern s_lan[NL];
struct Boat { bool on; float x, y, dir, ph; };
static const int NBT = 8;
static Boat s_boat[NBT];

static void spawnLanterns(float x0, float y0, float x1, float y1, float a0, float a1) {
  int n = 2 + (int)(rnd() % 3);
  for (int k = 0; k < n; k++) {
    float t = (k + 1) / (float)(n + 1);
    float x = lerpf(x0, x1, t) + frange(-8, 8), y = lerpf(y0, y1, t) + frange(-8, 8);
    float z = fmaxf(lerpf(a0, a1, t) + frange(-3, 8), groundAt(x, y) + 9);
    for (Lantern &l : s_lan)
      if (!l.on) { l = {true, x, y, z, frand() * 6, 0}; break; }
  }
}

static void drawLantern(const Lantern &l) {
  float sx, sy, zc;
  float bob = sinf(s_t * 1.7f + l.ph) * 1.2f;
  if (!project(l.x, l.y, l.z + bob, sx, sy, zc) || zc > ZFAR || zc < 7) return;
  if (sx < -10 || sx > FW + 10 || sy < -10 || sy > FH + 10 || !visibleAt(sx, sy, zc)) return;
  float r = fminf(2.4f * SCALE / zc, 6.5f);
  float fog = 1 - 0.8f * hazeOf(zc), flick = 0.9f + 0.1f * sinf(s_t * 13 + l.ph * 3);
  float gk = s_tod == T_NIGHT ? 2.4f : s_tod == T_DUSK ? 1.6f : 1; // they shine out as the light goes
  if (s_tod == T_NIGHT) fog = 1 - 0.4f * hazeOf(zc);
  // A soft glow in three falling steps; it reaches further as the light goes.
  float reach = gk > 1 ? 1.25f : 1;
  circle(sx, sy, fminf(r * 4.4f * reach, 30), rgb(0xff9030), (uint8_t)fminf(255, 12 * fog * flick * gk));
  circle(sx, sy, fminf(r * 3.0f * reach, 20), rgb(0xffa040), (uint8_t)fminf(255, 22 * fog * flick * gk));
  circle(sx, sy, r * 1.9f, rgb(0xffc060), (uint8_t)fminf(255, 50 * fog * flick * gk));
  if (r < 1.6f) { circle(sx, sy, 1.2f, rgb(0xffd080), (uint8_t)(255 * fog)); return; }
  ellipse(sx, sy, r * 0.82f, r, rgb(0xf07a28), (uint8_t)(255 * fog));
  ellipse(sx, sy + r * 0.1f, r * 0.5f, r * 0.72f, rgb(0xffc860), (uint8_t)(230 * fog * flick));
  rect(sx - r * 0.45f, sy - r * 1.05f, r * 0.9f, r * 0.22f, rgb(0x5a2a18), (uint8_t)(255 * fog));
  rect(sx - r * 0.5f, sy + r * 0.85f, r * 1.0f, r * 0.22f, rgb(0x5a2a18), (uint8_t)(255 * fog));
}

static void placeBoats() {
  for (Boat &b : s_boat) {
    if (b.on) continue;
    if (!W->boats && !W->sails) continue;
    for (int tries = 0; tries < 60; tries++) {
      float a = frand() * 2 * PI_F, d = frange(80, 420);
      float x = s_x + cosf(a) * d, y = s_y + sinf(a) * d;
      if (heightAt((int)x, (int)y) < SEA - 4) { b = {true, x, y, frand() * 2 * PI_F, frand() * 6}; break; }
    }
  }
}

// A boat on the water: a white sail over a dark hull, or a long painted
// shikara under its canopy - drawn upright at its spot, sized by distance.
static void drawBoat(const Boat &b) {
  float sx, sy, zc;
  if (!project(b.x, b.y, SEA, sx, sy, zc) || zc > ZFAR * 0.8f || zc < 6) return;
  if (sx < -20 || sx > FW + 20 || sy < 0 || sy > FH + 10 || !visibleAt(sx, sy - 1, zc)) return;
  float k = SCALE / zc, f = 1 - 0.85f * hazeOf(zc);
  float side = fabsf(sinf(b.dir - s_cam.yaw)) * 0.7f + 0.3f; // seen broadside, longer
  uint8_t a = (uint8_t)(255 * f);
  if (W->sails) {
    float hl = 2.2f * k * side;
    float hull[8] = {sx - hl, sy - 0.8f * k, sx + hl, sy - 0.8f * k, sx + hl * 0.7f, sy, sx - hl * 0.7f, sy};
    poly(hull, 4, rgb(0x283850), a);
    float sail[6] = {sx - 0.2f * k, sy - 0.9f * k, sx - 0.2f * k, sy - 5.5f * k, sx + 1.8f * k * side, sy - 1.1f * k};
    poly(sail, 3, rgb(0xfbfbf6), a);
    ellipse(sx, sy + 0.4f * k, hl * 1.5f, 0.4f * k, rgb(0xffffff), (uint8_t)(70 * f)); // its wake
  } else {
    float hl = 3.2f * k * side;
    float hull[8] = {sx - hl, sy - 1.2f * k, sx + hl, sy - 1.2f * k, sx + hl * 0.8f, sy, sx - hl * 0.8f, sy};
    poly(hull, 4, rgb(0xd8a028), a);
    rect(sx - hl * 0.8f, sy - 1.4f * k, hl * 1.6f, 0.35f * k, rgb(0xa83a20), a);
    rect(sx - hl * 0.45f, sy - 3.0f * k, hl * 0.9f, 0.5f * k, rgb(0x3a8ad8), a);
    rect(sx - 0.2f * k, sy - 2.6f * k, 0.5f * k, 1.4f * k, rgb(0x5a2a18), a);
  }
}

// --- life in the air -------------------------------------------------------------------
//
// Motes drift in a box that travels with the camera: maple leaves tumbling,
// seeds on the breeze, snow, fireflies when the light goes. Sparkles burst
// from a gathered lantern or a ring. All are world points, projected and
// hidden behind nearer land like everything else.

enum MoteKind : uint8_t { M_NONE, M_LEAF, M_SEED, M_SNOW, M_FLY, M_SPARK };
struct Mote { float x, y, z, vx, vy, vz, ph, life; uint32_t col; uint8_t kind; };
static const int NM = 64, NSPARK = 40;
static Mote s_mote[NM + NSPARK]; // ambient first, then sparkles

static uint8_t ambientKind(int k) {
  bool dark = s_tod == T_NIGHT || (s_tod == T_DUSK && k % 3 == 0);
  if (dark) return M_FLY;
  switch (s_world) {
    case 0: return M_LEAF;
    case 2: return M_SNOW;
    case 1: return k % 2 ? M_SEED : M_NONE;
    default: return k % 4 == 0 ? M_SEED : M_NONE;
  }
}

static void placeMote(Mote &m, int k, bool anywhere) {
  float fx = cosf(s_cam.yaw), fy = sinf(s_cam.yaw);
  float ahead = anywhere ? frange(6, 110) : frange(70, 110), side = frange(-60, 60);
  m.x = s_cam.x + fx * ahead - fy * side;
  m.y = s_cam.y + fy * ahead + fx * side;
  m.z = s_cam.h + frange(-30, 26);
  m.kind = ambientKind(k);
  m.ph = frand() * 6.3f;
  m.life = 0;
  if (m.kind == M_LEAF) { m.col = W->tree[rnd() % 6]; m.vz = -frange(1.5f, 3); }
  else if (m.kind == M_SNOW) { m.col = 0xffffff; m.vz = -frange(3, 6); }
  else if (m.kind == M_SEED) { m.col = 0xfff8e8; m.vz = frange(-0.4f, 0.6f); }
  else { m.col = 0xd8ff70; m.vz = frange(-0.5f, 0.5f); }
  m.vx = frange(-1, 1); m.vy = frange(-1, 1);
  if (m.kind != M_FLY && m.kind != M_NONE) { m.vx += 3; m.vy += 1.5f; } // the breeze
}

static void sparkBurst(float x, float y, float z, uint32_t col, int n) {
  for (int k = 0; k < n; k++) {
    Mote *best = nullptr;
    for (int i = NM; i < NM + NSPARK; i++)
      if (s_mote[i].kind == M_NONE || !best || s_mote[i].life > best->life) { best = &s_mote[i]; if (s_mote[i].kind == M_NONE) break; }
    float a = frand() * 6.3f, e = frange(-1.2f, 1.2f), v = frange(6, 16);
    *best = {x, y, z, cosf(a) * cosf(e) * v, sinf(a) * cosf(e) * v, sinf(e) * v + 4, frand() * 6, 0, col, M_SPARK};
  }
}

static void resetLife() {
  memset(s_mote, 0, sizeof(s_mote));
  for (int k = 0; k < NM; k++) placeMote(s_mote[k], k, true);
}

static void updateMotes(float dt) {
  float fx = cosf(s_cam.yaw), fy = sinf(s_cam.yaw);
  for (int k = 0; k < NM + NSPARK; k++) {
    Mote &m = s_mote[k];
    if (m.kind == M_NONE && k >= NM) continue;
    m.life += dt;
    if (m.kind == M_SPARK) {
      m.vz -= 9 * dt;
      m.vx *= 1 - dt * 1.5f; m.vy *= 1 - dt * 1.5f;
      if (m.life > 1.1f) m.kind = M_NONE;
    } else if (m.kind == M_LEAF) {
      m.vx += sinf(s_t * 2.3f + m.ph) * 6 * dt; m.vy += cosf(s_t * 1.9f + m.ph) * 6 * dt; // tumbling
    } else if (m.kind == M_FLY) {
      m.vx += sinf(s_t * 1.1f + m.ph * 3) * 3 * dt; m.vy += cosf(s_t * 1.3f + m.ph) * 3 * dt;
      m.vz += sinf(s_t * 0.9f + m.ph) * 2 * dt;
    }
    m.x += m.vx * dt; m.y += m.vy * dt; m.z += m.vz * dt;
    if (k < NM) {
      float dx = m.x - s_cam.x, dy = m.y - s_cam.y;
      float ahead = dx * fx + dy * fy, side = -dx * fy + dy * fx;
      if (ahead < 4 || ahead > 130 || fabsf(side) > 75 || fabsf(m.z - s_cam.h) > 45 || m.z < groundAt(m.x, m.y))
        placeMote(m, k, false);
    }
  }
}

static void drawMotes() {
  for (int k = 0; k < NM + NSPARK; k++) {
    const Mote &m = s_mote[k];
    if (m.kind == M_NONE) continue;
    float sx, sy, zc;
    if (!project(m.x, m.y, m.z, sx, sy, zc) || zc < 2.5f) continue;
    if (sx < -4 || sx > FW + 4 || sy < -4 || sy > FH + 4 || !visibleAt(sx, sy, zc)) continue;
    float k1 = SCALE / zc, f = 1 - 0.85f * hazeOf(zc);
    uint16_t c = rgb(m.col);
    switch (m.kind) {
      case M_LEAF: { // a leaf turning over: its width swings with its spin
        float spin = sinf(s_t * 5 + m.ph * 2);
        float r = clampf(0.35f * k1, 0.6f, 3.5f);
        ellipseRot(sx, sy, r * (0.25f + 0.75f * fabsf(spin)), r * 0.55f, m.ph + s_t * 2, spin > 0 ? c : rgb(mixHex(m.col, 0x402010, 0.35f)), (uint8_t)(235 * f));
        break;
      }
      case M_SNOW: circle(sx, sy, clampf(0.16f * k1, 0.5f, 2.2f), c, (uint8_t)(220 * f)); break;
      case M_SEED: circle(sx, sy, clampf(0.12f * k1, 0.4f, 1.6f), c, (uint8_t)(170 * f)); break;
      case M_FLY: {
        float b = 0.5f + 0.5f * sinf(s_t * 3 + m.ph * 5);
        b *= b;
        float r = clampf(0.12f * k1, 0.5f, 1.4f);
        circle(sx, sy, r * 5, c, (uint8_t)(50 * b * f));
        circle(sx, sy, r, rgb(0xf8ffc8), (uint8_t)(255 * b * f));
        break;
      }
      case M_SPARK: {
        float a = 1 - m.life / 1.1f;
        float r = clampf(0.2f * k1, 0.6f, 2.4f);
        circle(sx, sy, r * 3, c, (uint8_t)(70 * a * f));
        circle(sx, sy, r, rgb(0xfffff0), (uint8_t)(255 * a * f));
        break;
      }
      default: break;
    }
  }
}

// Flocks: a loose V of birds crossing the land, each beating its wings.
struct Flock { bool on; float x, y, z, dir, ph; };
static const int NFL = 2;
static Flock s_flock[NFL];

static void placeFlock(Flock &f) {
  float a = s_yaw + frange(-0.9f, 0.9f), d = frange(150, 260);
  f.x = s_x + cosf(a) * d; f.y = s_y + sinf(a) * d;
  f.dir = s_yaw + PI_F * 0.5f * (frand() < 0.5f ? 1 : -1) + frange(-0.5f, 0.5f);
  f.z = fmaxf(groundAt(f.x, f.y) + 30, s_alt + frange(-10, 35));
  f.ph = frand() * 6;
  f.on = true;
}

static void updateFlocks(float dt) {
  for (Flock &f : s_flock) {
    if (!f.on) { if (frand() < dt * 0.15f) placeFlock(f); continue; }
    f.x += cosf(f.dir) * 14 * dt; f.y += sinf(f.dir) * 14 * dt;
    f.dir += sinf(s_t * 0.2f + f.ph) * 0.1f * dt;
    float g = groundAt(f.x, f.y);
    if (f.z < g + 20) f.z += 8 * dt;
    float dx = f.x - s_x, dy = f.y - s_y;
    if (dx * dx + dy * dy > 340 * 340) f.on = false;
  }
}

static void drawFlocks() {
  bool gulls = s_world == 3 || s_world == 2;
  uint32_t col = s_tod == T_NIGHT ? 0x0a0c18 : gulls ? 0xf4f4f0 : 0x2a2420;
  for (const Flock &f : s_flock) {
    if (!f.on) continue;
    float cx = cosf(f.dir), cy = sinf(f.dir);
    for (int b = 0; b < 7; b++) {
      int row = (b + 1) / 2, side = b == 0 ? 0 : (b & 1 ? 1 : -1);
      float back = row * 4.0f, off = side * row * 3.4f;
      float bx = f.x - cx * back - cy * off, by = f.y - cy * back + cx * off, bz = f.z + sinf(f.ph + b) * 0.8f;
      float sx, sy, zc;
      if (!project(bx, by, bz, sx, sy, zc) || zc < 4 || zc > ZFAR * 0.7f) continue;
      if (sx < -10 || sx > FW + 10 || sy < -10 || sy > FH + 10 || !visibleAt(sx, sy, zc)) continue;
      float s = clampf(1.6f * SCALE / zc, 1.2f, 7);
      float lift = sinf(s_t * 7 + b * 0.9f + f.ph) * s * 0.55f;
      uint8_t a = (uint8_t)(255 * (1 - 0.85f * hazeOf(zc)));
      float w = s > 3 ? 1.0f : 0.7f;
      line(sx - s, sy - lift, sx, sy, w, rgb(col), a);
      line(sx, sy, sx + s, sy - lift, w, rgb(col), a);
    }
  }
}

// Smoke from the town's chimneys: puffs rising, widening and thinning.
static void drawSmoke() {
  if (!s_nChim || s_tod == T_NIGHT) return;
  uint16_t c = rgb(mixHex(W->haze, 0xffffff, 0.4f));
  for (int k = 0; k < s_nChim; k++) {
    const Chimney &ch = s_chim[k];
    float dx = ch.x - s_cam.x, dy = ch.y - s_cam.y;
    if (dx * dx + dy * dy > 260 * 260) continue;
    for (int p = 0; p < 5; p++) {
      float t = fmodf(s_t * 0.22f + p / 5.0f + k * 0.37f, 1.0f);
      float sx, sy, zc;
      if (!project(ch.x + 0.5f + t * 7, ch.y + 0.5f + t * 3, ch.h + 1 + t * 16, sx, sy, zc) || zc < 4) continue;
      if (sx < -20 || sx > FW + 20 || sy < -20 || sy > FH + 20 || !visibleAt(sx, sy, zc)) continue;
      float r = (0.7f + t * 2.6f) * SCALE / zc;
      circle(sx, sy, fminf(r, 22), c, (uint8_t)(110 * (1 - t) * (1 - 0.8f * hazeOf(zc))));
    }
  }
}

// Wingtip trails: thin streams of air off her wingtips in a hard turn or a dive.
static const int NTR = 10;
static float s_trail[2][NTR][3];
static int s_trailN = 0;
static float s_tip[2][3]; // this frame's wingtips (from drawHeron)

static void pushTrail() {
  for (int w = 0; w < 2; w++) {
    memmove(&s_trail[w][1], &s_trail[w][0], sizeof(float) * 3 * (NTR - 1));
    memcpy(s_trail[w][0], s_tip[w], sizeof(float) * 3);
  }
  if (s_trailN < NTR) s_trailN++;
}

static void drawTrails(float strength) {
  if (strength < 0.05f || s_trailN < 2) return;
  for (int w = 0; w < 2; w++) {
    float px = 0, py = 0, pz;
    bool pok = false;
    for (int k = 0; k < s_trailN; k++) {
      float sx, sy;
      bool ok = project(s_trail[w][k][0], s_trail[w][k][1], s_trail[w][k][2], sx, sy, pz);
      if (ok && pok) line(px, py, sx, sy, 0.8f, 0xffff, (uint8_t)(150 * strength * (1 - k / (float)NTR)));
      px = sx; py = sy; pok = ok;
    }
  }
}

// Streaks of air rushing past on a dive or a boost, flying out from the centre.
static const int NSTK = 18;
static float s_stk[NSTK][3]; // angle, distance (0..1), speed

static void drawStreaks(float strength, float dt) {
  if (strength < 0.04f) return;
  for (int k = 0; k < NSTK; k++) {
    float &a = s_stk[k][0], &d = s_stk[k][1], &v = s_stk[k][2];
    if (v == 0 || d > 1.2f) { a = frand() * 6.3f; d = frange(0.25f, 0.5f); v = frange(1.2f, 2.4f); }
    d += v * dt * (0.6f + strength);
    float R = 150, r0 = d * R, r1 = r0 + 10 + 18 * strength;
    float cx = FW / 2, cy = FH * 0.55f;
    line(cx + cosf(a) * r0, cy + sinf(a) * r0 * 0.7f, cx + cosf(a) * r1, cy + sinf(a) * r1 * 0.7f, 0.6f, 0xffff,
         (uint8_t)(120 * strength * clampf(d * 2 - 0.4f, 0, 1)));
  }
}

// A lens flare when the sun shines straight in.
static void drawFlare() {
  if (s_tod == T_NIGHT || s_sunX < 0 || s_sunX >= FW || s_sunY < 0 || s_sunY >= FH) return;
  if (!visibleAt(s_sunX, s_sunY, ZFAR)) return; // behind the land
  float dx = FW / 2 - s_sunX, dy = FH / 2 - s_sunY;
  float near = 1 - clampf(sqrtf(dx * dx + dy * dy) / 160, 0, 1);
  if (near <= 0) return;
  static const float at[4] = {0.5f, 0.9f, 1.3f, 1.7f}, rr[4] = {5, 10, 4, 14};
  static const uint32_t cols[4] = {0xfff0c0, 0xa0d8ff, 0xffc8a0, 0xc8b0ff};
  for (int k = 0; k < 4; k++) circle(s_sunX + dx * at[k] * 2, s_sunY + dy * at[k] * 2, rr[k], rgb(cols[k]), (uint8_t)(40 * near));
}

// --- the heron -------------------------------------------------------------------------

// The white heron, in its own frame (x forward, y right, z up), after
// photographs of herons in flight: broad wings in three parts (shoulder,
// elbow, wrist) with pale coverts, grey secondaries, a white wrist patch
// and five dark primaries fanned like fingers; a short body with a white
// belly; the neck folded back in an S, a black crown stripe and an orange
// bill; the legs trailing behind. Slow, deep wingbeats bend each wing at
// the elbow and the wrist and fold it a little on the upstroke.
static void drawHeron(float cx, float cy, float cz, float yaw, float bank, float pitch, float flap) {
  const float S = 1.12f;
  float b = sinf(flap);
  float wa = b * 0.9f, wb = b * 1.9f, wc = b * 2.8f;       // elbow, wrist, tip lift
  float fold = b > 0 ? 1 - 0.12f * b : 1;                   // a little in on the upstroke
  float(&V)[64][3] = s_mem->heronV;
  int nv = 0;
  auto add = [&](float x, float y, float z) { V[nv][0] = x; V[nv][1] = y; V[nv][2] = z; return nv++; };
  // Body and head.
  int C = add(1.5f, 0, 0.25f), Tp = add(-0.2f, 0, 0.9f), Rp = add(-2.3f, 0, 0.35f), Bl = add(-0.3f, 0, -0.5f);
  int SL = add(-0.2f, -0.8f, 0.2f), SR = add(-0.2f, 0.8f, 0.2f);
  int N1 = add(1.9f, 0, -0.35f), N2 = add(2.6f, 0, 0.3f), NL = add(2.2f, -0.32f, 0.25f), NR = add(2.2f, 0.32f, 0.25f);
  int Hd = add(2.95f, 0, 0.62f), HT = add(2.8f, 0, 1.02f), HL = add(2.95f, -0.24f, 0.78f), HR = add(2.95f, 0.24f, 0.78f);
  int BT = add(5.0f, 0, 0.5f), BU = add(3.2f, 0, 0.5f);
  int TL = add(-3.3f, -0.65f, 0.42f), TR = add(-3.3f, 0.65f, 0.42f), TC = add(-3.5f, 0, 0.5f);
  int HipL = add(-1.9f, -0.15f, 0.2f), HipR = add(-1.9f, 0.15f, 0.2f), FtL = add(-5.0f, -0.12f, 0.45f), FtR = add(-5.0f, 0.12f, 0.45f);
  // Wings.
  int Sh[2], Q1[2], El[2], Q2[2], Wr[2], Q3[2], M1[2], M2[2], M3[2], Pb[2][6], Pt[2][5];
  for (int w = 0; w < 2; w++) {
    float s = w ? 1.0f : -1.0f;
    Sh[w] = add(0.55f, s * 0.6f, 0.68f);
    Q1[w] = add(-1.8f, s * 0.65f, -0.1f);
    El[w] = add(0.2f, s * 3.4f, 0.8f + wa);
    Q2[w] = add(-2.4f, s * 3.5f, 0.0f + wa);
    Wr[w] = add(0.55f, s * 5.6f * fold, 0.9f + wb);
    Q3[w] = add(-2.1f, s * 5.9f * fold, 0.1f + wb);
    // Midpoints across the chord: pale coverts in front, grey behind.
    auto mid = [&](int a, int c) { return add((V[a][0] + V[c][0]) / 2, (V[a][1] + V[c][1]) / 2, (V[a][2] + V[c][2]) / 2); };
    M1[w] = mid(Sh[w], Q1[w]); M2[w] = mid(El[w], Q2[w]); M3[w] = mid(Wr[w], Q3[w]);
    // Five primaries: bases along the wrist's trailing line, tips fanned
    // from pointing outward to pointing back.
    for (int k = 0; k <= 5; k++) {
      float t = k / 5.0f;
      Pb[w][k] = add(lerpf(0.55f, -2.1f, t), s * lerpf(5.6f, 5.9f, t) * fold, lerpf(0.9f, 0.1f, t) + wb);
    }
    for (int k = 0; k < 5; k++) {
      float a = lerpf(0.18f, 1.15f, k / 4.0f), len = lerpf(3.3f, 2.3f, k / 4.0f);
      float bx = V[Pb[w][k]][0], by = V[Pb[w][k]][1];
      Pt[w][k] = add(bx - sinf(a) * len, by + s * cosf(a) * len * fold, V[Pb[w][k]][2] + (wc - wb) * (1 - k * 0.12f) - 0.15f);
    }
  }
  float sx[64], sy[64], sz[64], wx[64], wy[64], wz[64];
  float cbk = cosf(bank), sbk = sinf(bank), cp = cosf(pitch), sp = sinf(pitch), cyw = cosf(yaw), syw = sinf(yaw);
  for (int i = 0; i < nv; i++) {
    float x = V[i][0] * S, y = V[i][1] * S, z = V[i][2] * S;
    float y1 = y * cbk - z * sbk, z1 = y * sbk + z * cbk;
    float x2 = x * cp - z1 * sp, z2 = x * sp + z1 * cp;
    wx[i] = cx + x2 * cyw - y1 * syw;
    wy[i] = cy + x2 * syw + y1 * cyw;
    wz[i] = cz + z2;
    if (!project(wx[i], wy[i], wz[i], sx[i], sy[i], sz[i])) return;
  }
  for (int w = 0; w < 2; w++) { int t = Pt[w][0]; s_tip[w][0] = wx[t]; s_tip[w][1] = wy[t]; s_tip[w][2] = wz[t]; }
  // The legs first: they trail behind and below everything else.
  uint16_t leg = rgb(0x4a3426);
  for (int k = 0; k < 2; k++) {
    int h = k ? HipR : HipL, f = k ? FtR : FtL;
    float w = clampf(0.6f * SCALE / sz[h] / 6, 0.5f, 1.1f);
    line(sx[h], sy[h], sx[f], sy[f], w, leg);
    line(sx[f], sy[f], sx[f] + (sx[f] - sx[h]) * 0.06f, sy[f] + (sy[f] - sy[h]) * 0.06f + 0.6f, w * 1.4f, leg);
  }
  struct T { int a, b, c; uint32_t col; bool feather; float d; };
  const uint32_t COV = 0xe6eaf0, SEC = 0xa4b0c2, PRI = 0x4a5670, TOP = 0xd2d8e0, BELLY = 0xf4f4f2, NECK = 0xf2f2f0,
                 CROWN = 0x16181e, BILL = 0xf2a428, TAIL = 0x96a0b0, PATCH = 0xffffff;
  static T tri[96];
  int nt = 0;
  auto tr = [&](int a, int b2, int c, uint32_t col, bool f = false) { tri[nt++] = {a, b2, c, col, f, 0}; };
  for (int w = 0; w < 2; w++) {
    tr(Sh[w], El[w], M2[w], COV); tr(Sh[w], M2[w], M1[w], COV);    // inner wing, front
    tr(M1[w], M2[w], Q2[w], SEC); tr(M1[w], Q2[w], Q1[w], SEC);    // and back
    tr(El[w], Wr[w], M3[w], COV); tr(El[w], M3[w], M2[w], COV);    // outer wing, front
    tr(M2[w], M3[w], Q3[w], SEC); tr(M2[w], Q3[w], Q2[w], SEC);    // and back
    tr(Wr[w], Pb[w][1], El[w], PATCH);                              // the white wrist
    for (int k = 0; k < 5; k++) tr(Pb[w][k], Pb[w][k + 1], Pt[w][k], PRI, true);
  }
  tr(C, Tp, SL, TOP); tr(C, Tp, SR, TOP); tr(Tp, Rp, SL, TOP); tr(Tp, Rp, SR, TOP);
  tr(C, Bl, SL, BELLY); tr(C, Bl, SR, BELLY); tr(Bl, Rp, SL, BELLY); tr(Bl, Rp, SR, BELLY);
  tr(Rp, TL, TC, TAIL); tr(Rp, TR, TC, TAIL);
  tr(C, N1, NL, NECK); tr(C, N1, NR, NECK); tr(N1, N2, NL, NECK); tr(N1, N2, NR, NECK);
  tr(N2, Hd, NL, NECK); tr(N2, Hd, NR, NECK);
  tr(Hd, HT, HL, NECK); tr(Hd, HT, HR, NECK);
  tr(HT, HL, BU, CROWN); tr(HT, HR, BU, CROWN);                    // the crown stripe
  tr(HL, BT, Hd, BILL); tr(HR, BT, Hd, BILL);
  for (int i = 0; i < nt; i++) tri[i].d = sz[tri[i].a] + sz[tri[i].b] + sz[tri[i].c];
  for (int i = 1; i < nt; i++) // far to near
    for (int j = i; j > 0 && tri[j].d > tri[j - 1].d; j--) { T k = tri[j]; tri[j] = tri[j - 1]; tri[j - 1] = k; }
  uint16_t edge = rgb(0x2c3446);
  s_hardEdges = 1; // her triangles meet edge to edge
  for (int i = 0; i < nt; i++) {
    const T &t = tri[i];
    float ax = wx[t.b] - wx[t.a], ay = wy[t.b] - wy[t.a], az = wz[t.b] - wz[t.a];
    float bx = wx[t.c] - wx[t.a], by = wy[t.c] - wy[t.a], bz = wz[t.c] - wz[t.a];
    float nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx, nl = sqrtf(nx * nx + ny * ny + nz * nz) + 1e-6f;
    nx /= nl; ny /= nl; nz /= nl;
    if (nz < 0) { nx = -nx; ny = -ny; nz = -nz; }
    float p[6] = {sx[t.a], sy[t.a], sx[t.b], sy[t.b], sx[t.c], sy[t.c]};
    poly(p, 3, litColor(t.col, nx, ny, nz, 0));
    if (t.feather) line(p[0], p[1], p[4], p[5], 0.5f, edge, 110); // each primary's leading edge
  }
  s_hardEdges = 0;
}

// ---------------------------------------------------------------------------
// Flight
// ---------------------------------------------------------------------------

static void setMode(Mode m) { s_mode = m; s_modeT = 0; }

// --- the story ---------------------------------------------------------------------------
//
// The Long Way Home: four chapters, one land each, from dawn to night. Each
// asks for so many wishes; then the rings turn gold, and flying through one
// ends the chapter. Then the last glide home.

struct Chapter { const char *title, *text, *goal; uint8_t world, tod; int need; float drain, speed; };
static const Chapter CHAPTERS[4] = {
    {"I. MAPLE HOLLOW",
     "Dawn. The first lanterns drift up from the villages under the maples. The heron shakes the night from her wings. The long way home begins.",
     "Gather 6 wishes", 0, T_DAWN, 6, 0.035f, 30},
    {"II. RIVER CITADEL",
     "Midday. The river town sends its wishes up from the old fortress walls. The wind is steady, and the rings run down the valley.",
     "Gather 9 wishes", 1, T_DAY, 9, 0.05f, 32},
    {"III. SNOW LAKE",
     "Dusk over the still lake. A cold wind falls from the peaks and tires her quickly. Every ring counts now.",
     "Gather 11 wishes in the cold", 2, T_DUSK, 11, 0.07f, 30},
    {"IV. WHITE CLIFFS",
     "Night. Only the lanterns light the sea. Somewhere past the white cliffs is home, and the last wishes are waiting.",
     "Gather 13 wishes in the dark", 3, T_NIGHT, 13, 0.055f, 34},
};

// What people wished for, read as she gathers each lantern.
static const char *WISHES[] = {
    "for rain on grandma's beans", "that the ferry comes home", "to hear my brother laugh",
    "for a kitten, a grey one", "that the river stays kind", "to pass the spring exams",
    "for papa's back to mend", "a letter from the city", "that she says yes",
    "for snow at New Year", "to see the sea once", "that old Pip sleeps well",
    "for a good harvest", "to find my lost flute", "that we stay friends",
    "for mama's little bakery", "to learn to swim", "for a quiet winter",
    "that the lighthouse burns on", "a strong voice for the baby", "to dance at the festival",
    "that nobody is lonely", "to fly, just once", "for the heron to get home",
};
static const int NWISH = sizeof(WISHES) / sizeof(WISHES[0]);

static bool s_story = false;          // this flight is a chapter
static int s_chapter = 0, s_unlocked = 0; // chapters 0..3; unlocked 4 = the story is done
static uint32_t s_chBest[4];
static int s_sel = 0;                 // title: story chapters first, then the four worlds
static float s_drain = 0.05f;         // wind used per second
static float s_boost = 0, s_shake = 0, s_flash = 0;
static uint32_t s_flashCol = 0xffffff;
static int s_wishIdx = 0;
static bool s_built = false;

static int storyItems() { return s_unlocked + 1 < 4 ? s_unlocked + 1 : 4; }
static int titleItems() { return storyItems() + 4; }

static void newFlight() {
  // Start over the lowest place found (water, if there is much of it).
  float bestH = 1e9f, bx = 4096, by = 4096;
  for (int tries = 0; tries < 200; tries++) {
    float x = 4096 + frand() * N, y = 4096 + frand() * N;
    float h = groundAt(x, y);
    if (h < bestH) { bestH = h; bx = x; by = y; }
  }
  s_x = bx; s_y = by;
  s_yaw = frand() * 2 * PI_F;
  s_alt = bestH + 44;
  s_bank = 0; s_vz = 0; s_speed = s_story ? CHAPTERS[s_chapter].speed : 32; s_wind = 1; s_dist = 0;
  s_drain = s_story ? CHAPTERS[s_chapter].drain : 0.05f;
  s_wishes = 0; s_rings = 0; s_clock = 0; s_newBest = false;
  s_gateUp = false; s_boost = s_shake = s_flash = 0; s_trailN = 0;
  memset(s_flock, 0, sizeof(s_flock));
  memset(s_ring, 0, sizeof(s_ring));
  memset(s_lan, 0, sizeof(s_lan));
  memset(s_boat, 0, sizeof(s_boat));
  s_lastRX = s_x; s_lastRY = s_y; s_lastRDir = s_yaw; s_lastRZ = s_alt;
  for (int k = 0; k < NRG; k++) {
    float px = s_lastRX, py = s_lastRY, pz = s_lastRZ;
    spawnRing(k);
    spawnLanterns(px, py, s_ring[k].x, s_ring[k].y, pz, s_ring[k].z);
  }
  placeBoats();
  s_cam = {s_x - cosf(s_yaw) * 22, s_y - sinf(s_yaw) * 22, s_alt + 8, s_yaw, 0, FH * 0.30f};
  resetLife();
}

static void crash(const char *why) {
  s_why = why;
  RunAudio::fx(RunAudio::Thunder);
  setMode(Mode::Dying);
  s_shake = 0.5f;
  if (s_auto || s_story) return; // the bench pilot's flights aren't kept; chapters keep their own
  if ((uint32_t)s_wishes > s_best[s_world]) {
    s_best[s_world] = s_wishes;
    s_newBest = true;
    char k[3] = {'b', (char)('0' + s_world), 0};
    s_prefs.putUInt(k, s_wishes);
  }
}

// The pilot (title screen and bench): steer for the next ring, stay well
// clear of the ground ahead.
static void pilot(float &steer, bool &up, bool &down) {
  const Ring *g = nullptr;
  float best = 1e9f;
  for (const Ring &q : s_ring) {
    if (!q.on || q.passed) continue;
    float dx = q.x - s_x, dy = q.y - s_y, d = dx * dx + dy * dy;
    float ahead = dx * cosf(s_yaw) + dy * sinf(s_yaw);
    if (ahead > -5 && d < best) { best = d; g = &q; }
  }
  float want = s_alt;
  if (g) {
    steer = clampf(wrapAng(atan2f(g->y - s_y, g->x - s_x) - s_yaw) * 2.2f, -1, 1);
    want = g->z;
  } else {
    steer = 0;
  }
  float clear = 0;
  for (float s = 10; s <= 90; s += 16) clear = fmaxf(clear, groundAt(s_x + cosf(s_yaw) * s, s_y + sinf(s_yaw) * s));
  want = fmaxf(want, clear + 30);
  up = s_alt < want - 2;
  down = s_alt > want + 3;
}

static void updateFlight(float dt, bool control) {
  float steer = s_steer, wheel = s_wheelSteer;
  bool up = s_up, down = s_down;
  if (!control || s_auto) { pilot(steer, up, down); wheel = 0; }
  steer = clampf(steer + wheel, -1, 1);
  s_wheelSteer *= expf(-dt * 5);
  // Bank into the turn; the turn follows the bank, as on real wings.
  s_bank += (steer * 0.75f - s_bank) * fminf(1, dt * 4);
  s_yaw = wrapAng(s_yaw + s_bank * 1.5f * dt);
  float vzT = up ? 24 : down ? -28 : 0;
  if (s_wind <= 0 && vzT > -9) vzT = -9; // no wind: she can only glide down
  s_vz += (vzT - s_vz) * fminf(1, dt * 3);
  s_alt = fminf(s_alt + s_vz * dt, 245);
  s_flap += dt * (up ? 6.5f : 3.4f);
  float px = s_x, py = s_y;
  s_x += cosf(s_yaw) * s_speed * dt;
  s_y += sinf(s_yaw) * s_speed * dt;
  s_dist += s_speed * dt;
  s_wind = control ? fmaxf(0, s_wind - dt * s_drain) : 1;

  // Rings: crossing a ring's plane inside it.
  for (Ring &g : s_ring) {
    if (!g.on) continue;
    if (g.passed) { g.passT += dt; continue; }
    float cv = cosf(g.dir), sv = sinf(g.dir);
    float v0 = (px - g.x) * cv + (py - g.y) * sv, v1 = (s_x - g.x) * cv + (s_y - g.y) * sv;
    if (v0 < 0 && v1 >= 0) {
      float u = -(s_x - g.x) * sv + (s_y - g.y) * cv, w = s_alt - g.z;
      g.passed = true;
      if (u * u + w * w < RING_R * RING_R) {
        s_rings++;
        s_wind = fminf(1, s_wind + 0.38f);
        s_speed = fminf(60, s_speed + 0.8f);
        RunAudio::fx(RunAudio::DingTop);
        sparkBurst(g.x, g.y, g.z, g.gate ? 0xffc030 : 0x9affc0, 16);
        s_boost = 1; s_shake = 0.25f;
        if (g.gate && s_story && control && s_mode == Mode::Play) { // the chapter is done
          s_flash = 1; s_flashCol = 0xfff0b0;
          RunAudio::fx(RunAudio::DingHigh);
          if ((uint32_t)s_wishes > s_chBest[s_chapter]) {
            s_chBest[s_chapter] = s_wishes;
            char k[4] = {'c', 'w', (char)('0' + s_chapter), 0};
            s_prefs.putUInt(k, s_wishes);
          }
          if (s_unlocked < s_chapter + 1) { s_unlocked = s_chapter + 1; s_prefs.putUChar("ch", s_unlocked); }
          setMode(Mode::Clear);
        } else {
          s_flash = 0.35f; s_flashCol = 0xd0ffe0;
          note("On the wind!");
        }
      } else {
        g.passT = 9; // missed: it simply goes
        RunAudio::fx(RunAudio::Bonk);
      }
    }
  }
  for (int k = 0; k < NRG; k++) {
    Ring &g = s_ring[k];
    float dx = g.x - s_x, dy = g.y - s_y;
    float ahead = dx * cosf(s_yaw) + dy * sinf(s_yaw);
    if (g.on && (ahead < -60 || dx * dx + dy * dy > 900 * 900)) {
      float px2 = s_lastRX, py2 = s_lastRY, pz = s_lastRZ;
      spawnRing(k);
      if (s_mode != Mode::Ending) spawnLanterns(px2, py2, g.x, g.y, pz, g.z);
    }
  }
  for (Lantern &l : s_lan) {
    if (!l.on) continue;
    if (l.rise > 0) { // the ending: wishes let go into the sky
      l.z += l.rise * dt;
      l.x += 1.5f * dt;
      if (l.z > 320) l.on = false;
      continue;
    }
    float dx = l.x - s_x, dy = l.y - s_y, dz = l.z - s_alt;
    if (dx * dx + dy * dy + dz * dz < 7.5f * 7.5f) {
      l.on = false;
      s_wishes++;
      s_wind = fminf(1, s_wind + 0.07f);
      RunAudio::fx(RunAudio::DingHigh);
      sparkBurst(l.x, l.y, l.z, 0xffb050, 12);
      if (control) {
        char b[48];
        snprintf(b, sizeof(b), "\"%s\"", WISHES[s_wishIdx++ % NWISH]);
        note(b);
      }
      if (s_story && control && !s_gateUp && s_wishes >= CHAPTERS[s_chapter].need) { // home is near: the rings turn gold
        s_gateUp = true;
        for (Ring &g : s_ring) if (g.on && !g.passed) g.gate = true;
        RunAudio::fx(RunAudio::DingTop);
      }
    } else if (dx * dx + dy * dy > 700 * 700) {
      l.on = false;
    }
  }
  if (s_mode == Mode::Ending && fmodf(s_modeT, 0.18f) < dt) { // lanterns rising all round her
    float a = frand() * 2 * PI_F, d = frange(15, 140);
    float x = s_x + cosf(s_yaw) * 60 + cosf(a) * d, y = s_y + sinf(s_yaw) * 60 + sinf(a) * d;
    for (Lantern &l : s_lan)
      if (!l.on) { l = {true, x, y, groundAt(x, y) + frange(2, 20), frand() * 6, frange(4, 9)}; break; }
  }
  for (Boat &b : s_boat) {
    if (!b.on) continue;
    float nx = b.x + cosf(b.dir) * dt * 3, ny = b.y + sinf(b.dir) * dt * 3;
    if (heightAt((int)nx, (int)ny) < SEA - 3) { b.x = nx; b.y = ny; } else b.dir += 1.3f;
    float dx = b.x - s_x, dy = b.y - s_y;
    if (dx * dx + dy * dy > 520 * 520) b.on = false;
  }
  if ((s_frameNo & 63) == 0) placeBoats();
  if (control && s_mode == Mode::Play) {
    float g = groundAt(s_x, s_y);
    if (s_alt < g + 1.2f) crash(g <= SEA + 0.5f ? "She dipped into the water." : "She brushed the land.");
  }
}

static void updateCamera(float dt) {
  float k = fminf(1, dt * 3.2f);
  s_cam.yaw = s_cam.yaw + wrapAng(s_yaw - s_cam.yaw) * k;
  float tx = s_x - cosf(s_cam.yaw) * 22, ty = s_y - sinf(s_cam.yaw) * 22;
  s_cam.x += (tx - s_cam.x) * fminf(1, dt * 6);
  s_cam.y += (ty - s_cam.y) * fminf(1, dt * 6);
  float th = fmaxf(s_alt + 8, groundAt(s_cam.x, s_cam.y) + 3);
  s_cam.h += (th - s_cam.h) * fminf(1, dt * 5);
  s_cam.roll += (-s_bank * 0.45f - s_cam.roll) * fminf(1, dt * 4);
  s_cam.horizon += (FH * 0.30f + s_vz * 0.35f - s_cam.horizon) * fminf(1, dt * 3);
  updateMotes(dt);
  updateFlocks(dt);
}

// ---------------------------------------------------------------------------
// Drawing a frame
// ---------------------------------------------------------------------------

static uint32_t s_usTerrain = 0, s_usThings = 0, s_usPresent = 0;

static void drawWorld() {
  uint32_t t0 = micros();
  skyPrepare();
  drawTerrain(); // the strips' equations, on both cores
  startBandsEarly();
  uint32_t t1 = micros();
  drawSmoke();
  for (const Boat &b : s_boat) if (b.on) drawBoat(b);
  drawFlocks();
  if (s_mode != Mode::Ending)
    for (const Ring &g : s_ring) if (g.on) drawRing(g);
  for (const Lantern &l : s_lan) if (l.on) drawLantern(l);
  drawMotes();
  float gz = groundAt(s_x, s_y), ssx, ssy, szc;
  if (s_mode != Mode::Dying && project(s_x, s_y, gz, ssx, ssy, szc)) {
    float r = 5.5f * SCALE / szc;
    float a = clampf(1 - (s_alt - gz) / 90, 0.15f, 0.6f);
    ellipse(ssx, ssy, r, r * 0.32f, rgb(0x000000), (uint8_t)(110 * a));
  }
  bool flying = s_mode == Mode::Play || s_mode == Mode::Ending || s_mode == Mode::Clear;
  float trail = flying ? fminf(1, clampf((fabsf(s_bank) - 0.3f) * 2.2f, 0, 1) + 0.6f * clampf((-s_vz - 14) / 14, 0, 1)) : 0;
  drawTrails(trail);
  float tum = s_mode == Mode::Dying ? s_modeT : 0;
  drawHeron(s_x, s_y, s_alt - tum * tum * 8, s_yaw + tum * 3, s_bank + tum * 5, -s_vz * 0.012f + tum * 2, s_flap);
  pushTrail();
  drawFlare();
  static uint32_t lastUs = 0;
  uint32_t nowUs = micros();
  float dt = lastUs ? clampf((nowUs - lastUs) / 1e6f, 0, 0.1f) : 0.03f;
  if (s_benchFix) dt = 1 / 30.0f;
  lastUs = nowUs;
  float rush = s_mode == Mode::Play ? clampf((-s_vz - 10) / 18, 0, 1) * 0.8f + s_boost * 0.7f : 0;
  drawStreaks(rush, dt);
  if (s_flash > 0) rect(0, 0, FW, FH, rgb(s_flashCol), (uint8_t)(110 * s_flash));
  s_usTerrain += t1 - t0;
  s_usThings += micros() - t1;
}

static void drawHud() {
  char b[32];
  rect(0, 0, FW, 13, rgb(0x000000), 80);
  circle(7, 6.5f, 4, rgb(0xffb050), 120);
  rect(5, 4, 4, 5, rgb(0xff8a30));
  if (s_story) snprintf(b, sizeof(b), "%d/%d", s_wishes, CHAPTERS[s_chapter].need);
  else snprintf(b, sizeof(b), "%d", s_wishes);
  txt(14, 3, b, 1, rgb(s_gateUp ? 0xffd040 : 0xfff0d0), false);
  snprintf(b, sizeof(b), "%d rings", s_rings);
  txtC(FW / 2, 3, b, 1, rgb(0xfff0d0), false);
  rect(FW - 58, 4, 52, 5, rgb(0x203040), 200);
  rect(FW - 58, 4, 52 * s_wind, 5, rgb(s_wind < 0.2f && fmodf(s_t, 0.5f) < 0.25f ? 0xff6a5a : 0x9ae0ff));
  if (s_noteT > 0 && s_mode == Mode::Play) txtC(FW / 2, 18, s_note, 1, rgb(0xfff0c8));
  if (s_wind <= 0 && s_mode == Mode::Play) txtC(FW / 2, FH - 14, "No wind! Find a ring", 1, rgb(0xff9a8a));
  else if (s_gateUp && s_mode == Mode::Play) txtC(FW / 2, FH - 14, "Fly through a gold ring", 1, rgb(0xffd040));
}

static void card(int x, int y, int w, int h) {
  roundRect(x, y, w, h, 7, rgb(0x0a0a18), 190);
  roundRect(x, y, w, 2, 1, rgb(0xff6a5a), 200);
}

static uint32_t storyTotal() {
  uint32_t t = 0;
  for (int i = 0; i < 4; i++) t += s_chBest[i];
  return t;
}

static void render() {
  s_frameNo++;
  listReset();
  Cam saved = s_cam;
  if (s_shake > 0) { // a jolt: a ring, a crash
    float k = s_shake * s_shake * 10;
    s_cam.horizon += frange(-k, k);
    s_cam.roll += frange(-k, k) * 0.01f;
  }
  drawWorld();
  s_cam = saved;
  char b[48];
  switch (s_mode) {
    case Mode::Title: {
      txtC(FW / 2, 10, "WHITE", 2, rgb(0xfff4e4));
      txtC(FW / 2, 28, "HERON", 3, rgb(0xf2a428));
      int ns = storyItems();
      bool story = s_sel < ns;
      roundRect(18, FH - 44, FW - 36, 36, 6, rgb(0x0a0a18), 150);
      txtC(FW / 2, FH - 41, story ? "STORY" : "ARCADE", 1, rgb(story ? 0xff8a7a : 0x9ae0ff));
      if (story) {
        const Chapter &c = CHAPTERS[s_sel];
        snprintf(b, sizeof(b), "<  %s  >", c.title);
        txtC(FW / 2, FH - 30, b, 1, rgb(0xffd890));
        if (s_chBest[s_sel]) snprintf(b, sizeof(b), "%s - best %lu wishes", TOD_NAME[c.tod], (unsigned long)s_chBest[s_sel]);
        else snprintf(b, sizeof(b), "%s - %s", TOD_NAME[c.tod], c.goal);
      } else {
        int w = s_sel - ns;
        snprintf(b, sizeof(b), "<  %s  >", WORLDS[w].name);
        txtC(FW / 2, FH - 30, b, 1, rgb(0xffd890));
        if (s_best[w]) snprintf(b, sizeof(b), "best %lu wishes", (unsigned long)s_best[w]);
        else snprintf(b, sizeof(b), "%s", WORLDS[w].line);
      }
      txtC(FW / 2, FH - 19, b, 1, rgb(0xe8e0f0));
      break;
    }
    case Mode::Story: {
      card(12, 8, FW - 24, FH - 16);
      if (s_story) {
        const Chapter &c = CHAPTERS[s_chapter];
        txtC(FW / 2, 14, c.title, 1, rgb(0xf2a428));
        int y = wrapC(FW / 2, 28, c.text, 32, rgb(0xf4ecdc));
        snprintf(b, sizeof(b), "%s, then fly", c.goal);
        y = wrapC(FW / 2, y + 4, b, 32, rgb(0xffd890));
        wrapC(FW / 2, y, "through a gold ring.", 32, rgb(0xffd890));
        txtC(FW / 2, FH - 18, "SELECT fly   UP menu", 1, rgb(0xc8d8f0));
      } else {
        txtC(FW / 2, 14, "THE LONG WAY HOME", 1, rgb(0xf2a428));
        int y = wrapC(FW / 2, 28,
                      "Each year people light paper lanterns and let them go, each one a wish. The white heron "
                      "gathers them on her way home across four lands.", 34, rgb(0xf4ecdc));
        y = wrapC(FW / 2, y + 4, "Ride the rings of wind; they keep her aloft. Every lantern is a wish.", 34, rgb(0xc8d8f0));
        wrapC(FW / 2, y + 4, "LEFT/RIGHT turn, UP/DOWN climb and dive. Never touch water or land.", 34, rgb(0xc8d8f0));
        txtC(FW / 2, FH - 18, "SELECT go", 1, rgb(0xffd890));
      }
      break;
    }
    case Mode::Play:
    case Mode::Dying:
      drawHud();
      break;
    case Mode::Paused:
      drawHud();
      card(60, 44, FW - 120, 52);
      txtC(FW / 2, 52, "PAUSED", 2, rgb(0xfff0d0));
      txtC(FW / 2, 72, "SELECT go on", 1, rgb(0xd8c8f0));
      txtC(FW / 2, 82, "UP menu", 1, rgb(0xd8c8f0));
      break;
    case Mode::Over:
      card(30, 18, FW - 60, FH - 36);
      txtC(FW / 2, 24, s_newBest ? "A NEW BEST!" : "THE HERON RESTS", 1, rgb(0xff8a7a));
      txtC(FW / 2, 36, s_why, 1, rgb(0xd8c8f0));
      snprintf(b, sizeof(b), "%d", s_wishes);
      txtC(FW / 2, 50, b, 3, rgb(0xffd890));
      if (s_story) {
        snprintf(b, sizeof(b), "of %d wishes", CHAPTERS[s_chapter].need);
        txtC(FW / 2, 76, b, 1, rgb(0xf4ecdc));
        txtC(FW / 2, 92, CHAPTERS[s_chapter].title, 1, rgb(0xc8d8f0));
        txtC(FW / 2, 112, "SELECT try again  UP menu", 1, rgb(0xffd890));
      } else {
        txtC(FW / 2, 76, s_wishes == 1 ? "wish" : "wishes", 1, rgb(0xf4ecdc));
        snprintf(b, sizeof(b), "%d rings, %d ri flown", s_rings, (int)(s_dist / 40));
        txtC(FW / 2, 90, b, 1, rgb(0xc8d8f0));
        snprintf(b, sizeof(b), "%s best %lu", W->name, (unsigned long)s_best[s_world]);
        txtC(FW / 2, 100, b, 1, rgb(0xc8d8f0));
        txtC(FW / 2, 112, "SELECT again  UP menu", 1, rgb(0xffd890));
      }
      break;
    case Mode::Clear: {
      if (s_modeT < 0.6f) break; // a moment to see her through the gate
      card(30, 18, FW - 60, FH - 36);
      txtC(FW / 2, 24, "CHAPTER COMPLETE", 1, rgb(0xffd040));
      txtC(FW / 2, 36, CHAPTERS[s_chapter].title, 1, rgb(0xf4ecdc));
      snprintf(b, sizeof(b), "%d", s_wishes);
      txtC(FW / 2, 50, b, 3, rgb(0xffd890));
      txtC(FW / 2, 76, "wishes gathered", 1, rgb(0xf4ecdc));
      snprintf(b, sizeof(b), "best %lu", (unsigned long)s_chBest[s_chapter]);
      txtC(FW / 2, 88, b, 1, rgb(0xc8d8f0));
      if (s_chapter < 3) snprintf(b, sizeof(b), "SELECT on to %s", CHAPTERS[s_chapter + 1].title);
      else snprintf(b, sizeof(b), "SELECT fly home");
      txtC(FW / 2, 106, b, 1, rgb(0xffd890));
      break;
    }
    case Mode::Ending: {
      float t = s_modeT;
      rect(0, 0, FW, 46, rgb(0x000008), (uint8_t)(120 * clampf(t / 2, 0, 1)));
      if (t > 1) txtC(FW / 2, 6, "HOME", 2, rgb(mixHex(0x000000, 0xffd890, clampf(t - 1, 0, 1))));
      if (t > 3)
        wrapC(FW / 2, 24, "On the last white cliff she folds her wings. Every wish she carried rises into the dark.", 36,
              rgb(mixHex(0x101010, 0xf4ecdc, clampf((t - 3) / 1.5f, 0, 1))));
      if (t > 8) {
        rect(0, FH - 30, FW, 30, rgb(0x000008), 120);
        snprintf(b, sizeof(b), "%lu wishes carried home", (unsigned long)storyTotal());
        txtC(FW / 2, FH - 26, b, 1, rgb(0xffd890));
        txtC(FW / 2, FH - 14, "THE END", 1, rgb(0xff8a7a));
      }
      break;
    }
  }
  // The picture is described: make it band by band on both cores, and send.
  uint32_t t2 = micros();
  renderBands(true);
  s_usPresent += micros() - t2;
}

static void buildWorld(int which, int tod) {
  waitAsync();
  uint32_t t0 = millis();
  makeWorld(which, tod);
  makeSkyTables();
  s_built = true;
  Serial.printf("Crane+: %s (%s) made in %lu ms\n", W->name, TOD_NAME[tod], (unsigned long)(millis() - t0));
  newFlight();
}

static void ensureWorld(int which, int tod) {
  if (!s_built || which != s_world || tod != s_tod) buildWorld(which, tod);
}

// A chapter: its story shows while its land is made, then waits for SELECT.
static void startChapter(int c) {
  s_story = true;
  s_chapter = c;
  s_loadTitle = CHAPTERS[c].title;
  s_loadText = CHAPTERS[c].text;
  ensureWorld(CHAPTERS[c].world, CHAPTERS[c].tod);
  s_loadTitle = s_loadText = nullptr;
  newFlight();
  setMode(Mode::Story);
}

static void toTitle() {
  s_story = false;
  newFlight();
  setMode(Mode::Title);
}

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------

static void freeAll() {
  heap_caps_free(s_mem); s_mem = nullptr;
  heap_caps_free(s_mip1); s_mip1 = nullptr;
  heap_caps_free(s_mip2); s_mip2 = nullptr;
  heap_caps_free(s_map); s_map = nullptr;
  heap_caps_free(s_clouds); s_clouds = nullptr;
  heap_caps_free(s_ray); s_ray = nullptr;
  heap_caps_free(s_rayN); s_rayN = nullptr;
  heap_caps_free(s_ops); s_ops = nullptr;
  heap_caps_free(s_fpool); s_fpool = nullptr;
  heap_caps_free(s_cpool); s_cpool = nullptr;
  heap_caps_free(s_skyTab); s_skyTab = nullptr;
  for (uint16_t *&b : s_port) { heap_caps_free(b); b = nullptr; }
  s_skyFor = 0;
}

static void *slowAlloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
static void *anyAlloc(size_t n) {
  void *q = heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  return q ? q : slowAlloc(n);
}

bool enter(LandscapeGFX *gfx, Arduino_GFX *panel) {
  if (s_active) return true;
  s_gfx = gfx;
  s_panel = panel;
#ifndef PC_SIM
  Serial.printf("Crane+: internal free %u, largest block %u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
#endif
  // The second core's task first: its stack needs a block of fast memory,
  // and without it everything would run on this core alone.
#ifndef PC_SIM
  if (!s_worker) {
    s_go = xSemaphoreCreateBinary();
    s_done = xSemaphoreCreateBinary();
    xTaskCreatePinnedToCore(workerTask, "craneplus3d", 10240, nullptr, 2, &s_worker, 0);
    if (!s_worker) Serial.println("Crane+: no second core task - one core only");
  }
#endif
  s_mem = (Mem *)heap_caps_calloc(1, sizeof(Mem), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!s_mem) s_mem = (Mem *)heap_caps_calloc(1, sizeof(Mem), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_skyTab = (uint16_t *)anyAlloc(SKYN * 2);
  // The send buffers: DMA-capable fast memory lets the bus send straight
  // from them; otherwise PSRAM and the slower copying path.
  bool dma = true;
  for (uint16_t *&b : s_port) {
    b = (uint16_t *)heap_caps_malloc((size_t)SH * BW * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!b) { dma = false; b = (uint16_t *)slowAlloc((size_t)SH * BW * 2); }
  }
(void)dma;
#ifndef PC_SIM
  s_bus = dma ? HalfRes::fastBus() : nullptr;
  Serial.printf("Crane+: send path %s\n", s_bus ? "DMA" : "copying");

#endif
  s_map = (uint32_t *)slowAlloc((size_t)N * N * 4);
  s_clouds = (uint8_t *)anyAlloc(CW * CH);
  s_mip1 = (uint32_t *)slowAlloc((size_t)N * N);
  s_mip2 = (uint32_t *)slowAlloc((size_t)N * N / 4);
  s_ray = (RKnot *)slowAlloc(sizeof(RKnot) * FW * MAXK);
  s_rayN = (uint8_t *)anyAlloc(FW);
  s_ops = (Op *)slowAlloc(sizeof(Op) * MAXOPS);
  s_fpool = (float *)slowAlloc(sizeof(float) * MAXF);
  s_cpool = (char *)slowAlloc(MAXCH);
  bool ok = s_mem && s_skyTab && s_map && s_clouds && s_mip1 && s_mip2 && s_ray && s_rayN && s_ops &&
            s_fpool && s_cpool;
  for (uint16_t *b : s_port) ok = ok && b;
  if (!ok) {
    freeAll();
    Serial.println("Crane+: not enough memory");
    return false;
  }
  memset(s_rayN, 0, FW);
  s_prefs.begin("craneplus", false);
  for (int i = 0; i < 4; i++) {
    char k[3] = {'b', (char)('0' + i), 0};
    s_best[i] = s_prefs.getUInt(k, 0);
    char k2[4] = {'c', 'w', (char)('0' + i), 0};
    s_chBest[i] = s_prefs.getUInt(k2, 0);
  }
  s_unlocked = s_prefs.getUChar("ch", 0);
  if (s_unlocked > 4) s_unlocked = 4;
  s_rng = esp_random() | 1;
  s_wishIdx = (int)(esp_random() % NWISH);
  s_sel = s_prefs.getUChar("sel", 0);
  if (s_sel >= titleItems()) s_sel = 0;
  s_built = false;
  s_story = false;
  int ns = storyItems();
  if (s_sel < ns) ensureWorld(CHAPTERS[s_sel].world, CHAPTERS[s_sel].tod);
  else ensureWorld(s_sel - ns, T_DAY);
  s_t = 0;
  s_auto = false;
  setMode(Mode::Title);
  s_exit = false;
  bool audioOk = RunAudio::start();
#ifndef PC_SIM
  Serial.printf("Crane+: audio %s; internal free %u, largest %u", audioOk ? "on" : "FAILED", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  Serial.println();
#endif
  (void)audioOk;
  RunAudio::Params quiet;
  quiet.paused = true; // effects only
  RunAudio::set(quiet);
  s_active = true;
  return true;
}

void exit() {
  if (!s_active) return;
  waitAsync();
  RunAudio::stop();
  s_prefs.end();
  freeAll();
#ifndef PC_SIM
  // The second core's helper goes too (it's waiting for work, so this is
  // safe), giving its stack back to the other games.
  if (s_worker) {
    vTaskDelete(s_worker);
    vSemaphoreDelete(s_go);
    vSemaphoreDelete(s_done);
    s_worker = nullptr;
    s_go = s_done = nullptr;
  }
#endif
  s_active = false;
}

bool active() { return s_active; }
bool wantsExit() { return s_exit; }
bool wantsAudioPower() { return s_active && RunAudio::running(); }
const uint16_t *frameBuffer() { return nullptr; } // no frame is kept

// Bench: first press, the pilot flies the world on show, remade from a
// fixed seed and run with a fixed time step (so every build draws the same
// frames, timed every 60); each press after makes and flies the next world.
void benchAutopilot() {
  s_story = false;
  if (s_auto) buildWorld((s_world + 1) & 3, T_DAY);
  else { s_benchFix = true; buildWorld(s_world, T_DAY); }
  s_rng = 12345;
  s_auto = true;
  newFlight();
  setMode(Mode::Play);
}

void pause() {
  if (s_mode == Mode::Play) setMode(Mode::Paused);
}

void key(const InputEvent &ev) {
  if (!ev.pressed || ev.repeat) return;
  switch (s_mode) {
    case Mode::Title: {
      int n = titleItems(), ns = storyItems();
      if (ev.key == Key::Left) s_sel = (s_sel + n - 1) % n;
      else if (ev.key == Key::Right) s_sel = (s_sel + 1) % n;
      else if (ev.key == Key::Select) {
        s_prefs.putUChar("sel", s_sel);
        if (s_sel < ns) startChapter(s_sel);
        else {
          s_story = false;
          ensureWorld(s_sel - ns, T_DAY);
          if (s_storySeen) { newFlight(); setMode(Mode::Play); }
          else setMode(Mode::Story);
        }
      } else if (ev.key == Key::Up) {
        s_exit = true;
      }
      break;
    }
    case Mode::Story:
      if (ev.key == Key::Select) { if (!s_story) s_storySeen = true; newFlight(); setMode(Mode::Play); }
      else if (ev.key == Key::Up) toTitle();
      break;
    case Mode::Play:
      if (ev.key == Key::Select) pause();
      break;
    case Mode::Paused:
      if (ev.key == Key::Select) setMode(Mode::Play);
      else if (ev.key == Key::Up) toTitle();
      break;
    case Mode::Over:
      if (s_modeT < 0.6f) break;
      if (ev.key == Key::Select) { newFlight(); setMode(Mode::Play); }
      else if (ev.key == Key::Up) toTitle();
      break;
    case Mode::Clear:
      if (s_modeT < 1.0f) break;
      if (ev.key == Key::Select) {
        if (s_chapter < 3) startChapter(s_chapter + 1);
        else { s_gateUp = false; for (Ring &g : s_ring) g.gate = false; setMode(Mode::Ending); }
      } else if (ev.key == Key::Up) toTitle();
      break;
    case Mode::Ending:
      if (s_modeT < 6) break;
      if (ev.key == Key::Select || ev.key == Key::Up) { s_sel = 0; s_prefs.putUChar("sel", 0); toTitle(); }
      break;
    default:
      break;
  }
}

void frame(Input &input, TouchInput &touch, int32_t wheel) {
  if (!s_active) return;
  static uint32_t last = 0, perfAt = 0, frames = 0;
  uint32_t now = millis();
  float dt = last ? (now - last) / 1000.0f : 0.03f;
  last = now;
  if (dt > 0.1f) dt = 0.1f;
  if (s_benchFix) {
    dt = 1 / 30.0f;
    static uint32_t bUs = 0, bFrames = 0, bAt = 0, bSum = 0;
    uint32_t us = micros();
    if (bUs && s_mode == Mode::Play) {
      bSum += us - bUs;
      if (++bFrames % 60 == 0) {
        Serial.printf("Crane+ bench frames %lu-%lu: %.1f ms/frame (%.1f fps)", (unsigned long)(bFrames - 59), (unsigned long)bFrames, bSum / 60000.0f, 60e6f / bSum);
        Serial.println();
        bSum = 0;
      }
    }
    bUs = us;
    (void)bAt;
  }
  s_t += dt;
  s_modeT += dt;
  if (s_noteT > 0) s_noteT -= dt;
  s_boost = fmaxf(0, s_boost - dt * 1.4f);
  s_shake = fmaxf(0, s_shake - dt);
  s_flash = fmaxf(0, s_flash - dt * 3);

  bool play = s_mode == Mode::Play;
  s_steer = (input.held(Key::Right) ? 1.0f : 0) - (input.held(Key::Left) ? 1.0f : 0);
  s_up = input.held(Key::Up);
  s_down = input.held(Key::Down);
  if (play) s_wheelSteer = clampf(s_wheelSteer + wheel * 0.18f, -1, 1);
  if (!play && touch.justPressed()) {
    InputEvent tap = {Key::Select, true, false};
    key(tap);
  }
  if (play || s_mode == Mode::Title || s_mode == Mode::Story || s_mode == Mode::Clear || s_mode == Mode::Ending) {
    s_clock += dt;
    updateFlight(dt, play);
    updateCamera(dt);
  } else if (s_mode == Mode::Dying && s_modeT > 1.6f) {
    setMode(Mode::Over);
  }
  if (s_auto && s_mode == Mode::Over && s_modeT > 2) { newFlight(); setMode(Mode::Play); }
  render();

  frames++;
  if (now - perfAt > 4000) {
    if (perfAt)
      Serial.printf("Crane+: %.1f fps  terrain %lu  things %lu  present %lu us\n", frames * 1000.0f / (now - perfAt),
                    (unsigned long)(s_usTerrain / frames), (unsigned long)(s_usThings / frames), (unsigned long)(s_usPresent / frames));
    if (perfAt) {
      uint32_t f = frames ? frames : 1;
      Serial.printf("Crane+ bands/frame us: main compose %lu replay %lu swap %lu send %lu wait %lu | second compose %lu replay %lu swap %lu wait %lu | ops %d\n",
                    (unsigned long)(s_prof[1][0] / f), (unsigned long)(s_prof[1][1] / f), (unsigned long)(s_prof[1][2] / f), (unsigned long)(s_prof[1][3] / f),
                    (unsigned long)(s_prof[1][4] / f), (unsigned long)(s_prof[0][0] / f), (unsigned long)(s_prof[0][1] / f), (unsigned long)(s_prof[0][2] / f),
                    (unsigned long)(s_prof[0][4] / f), s_nOps);
    }
    memset((void *)s_prof, 0, sizeof(s_prof));
    perfAt = now; frames = 0; s_usTerrain = s_usThings = s_usPresent = 0;
  }
}

#ifdef PC_SIM
const uint32_t *debugMap() { return s_map; }
int debugMode() { return (int)s_mode; }
void debugBuild(int w, int tod) { s_story = false; buildWorld(w, tod); s_auto = true; newFlight(); setMode(Mode::Play); }
#endif

} // namespace CranePlus
