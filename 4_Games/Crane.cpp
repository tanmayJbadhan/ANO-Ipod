#include "Crane.h"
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
#endif

using namespace Raster;

namespace Crane {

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
  uint8_t detail[64 * 64];  // fine grain on near ground, a quarter texel per cell  // rock layers on cliff faces: rows by height, columns by place
  float heronV[160][3];
};
static Mem *s_mem = nullptr;
static const int SEA = 72;           // the water level, in height units
static const float ZFAR = 520;       // draw distance
static const float TANF = 0.78f;     // tan of half the field of view (~76 degrees)
static const float SCALE = (FW / 2) / TANF;
static const float NEAR = 1.5f;
// The chase camera: this far behind the heron and above her, looking
// this far down the screen to the horizon - a little higher than White
// Heron's, so the tops of her wings show.
#ifndef CAM_OLD
static const float CAMB = 24, CAMU = 10.5f, CAMH = 0.25f;
#else
static const float CAMB = 22, CAMU = 8, CAMH = 0.30f;
#endif

enum class Mode : uint8_t { Title, Story, Play, Paused, Dying, Over, Clear, Ending };

static bool s_active = false, s_exit = false;
static LandscapeGFX *s_gfx = nullptr;
static Arduino_GFX *s_panel = nullptr;
// Two frames: one is drawn (s_frame) while the second core sends the other,
// the last one finished (s_front), to the panel.
static uint16_t *s_frame = nullptr, *s_front = nullptr;
static uint8_t *s_depth = nullptr; // per pixel: distance * 254 / ZFAR (255 = sky)
static uint32_t *s_map = nullptr;
static uint32_t *s_mip1 = nullptr, *s_mip2 = nullptr; // 256 and 128 square: the map, averaged
// The highest ground in each 8 x 8 block and the blocks round it (whole
// units, rounded up; water counts at sea level), and in the whole land.
static uint8_t *s_hmax = nullptr; // 64 x 64, PSRAM
static int s_hmaxAll = 255;
static Preferences s_prefs;

static Mode s_mode = Mode::Title;
static float s_t = 0, s_modeT = 0, s_clock = 0;
static bool s_storySeen = false, s_auto = false;
static bool s_benchDet = false; // bench: fixed seed and time step, so runs compare
static uint32_t s_benchSeed = 0;  // bench: the land's seed (0: a new one each time)
static uint32_t s_benchN = 0, s_benchAt = 0; // bench: frames flown, and when the timing began
#ifdef PC_SIM
static bool s_frozen = false, s_simLow = false; // sim: the pose held still; the pilot sent down to the water
#endif
static int s_wishes = 0, s_rings = 0;
static uint32_t s_best[4];
static bool s_newBest = false;
static const char *s_why = "";
static char s_note[48];
static float s_noteT = 0;
static int s_world = 0; // the world made

// The crane.
static float s_x, s_y, s_alt, s_yaw, s_bank = 0, s_vz = 0, s_speed, s_wind, s_flap = 0, s_dist = 0;
// The heron's pose, eased toward what she is doing (see drawHeron), and
// her time with the water: a take-off from it, a landing on it.
static float s_glide = 0, s_legs = 0, s_fold = 0, s_neck = 0, s_stand = 0;
static float s_takeoff = 0, s_wakeT = 0, s_tipT = 0;
static bool s_landWater = false, s_skimNoted = false;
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

// --- the picture over the land: a display list ---------------------------------------------
//
// White Heron never holds a full-size picture. The land is drawn at half
// size as in White Heron; everything over it - the heron, rings, lanterns,
// motes, boats, text - is recorded once a frame in the same half-size
// coordinates, and replayed at full size with smooth edges into each strip
// of the screen as the strip is made (see Strips). These shadow Raster's
// drawing calls, so the drawing code records unchanged. When not recording
// (a world being made) they draw straight into the half-size frame.

enum : uint8_t { OP_POLY, OP_LINE, OP_ELLIPSE, OP_ELLROT, OP_RECT, OP_RRECT, OP_TEXT };
struct Op { uint8_t kind, n, a, size; uint16_t c, str; int16_t x0, x1; uint32_t at; }; // x0, x1: full-size screen columns it covers
static const int MAXOPS = 1500, MAXF = 12000, MAXCH = 1024;
static Op *s_ops = nullptr;
static float *s_fpool = nullptr;
static char *s_cpool = nullptr;
static int s_nOps = 0, s_nF = 0, s_nCh = 0;
// Two lists, one recorded (s_ops...) while the other, the
// last frame's, is replayed onto the screen by the second core (s_r...).
static Op *s_opsB[2] = {};
static float *s_fpoolB[2] = {};
static char *s_cpoolB[2] = {};
static int s_list = 0;
static const Op *s_rOps = nullptr;
static const float *s_rF = nullptr;
static const char *s_rC = nullptr;
static int s_rN = 0;
static uint16_t *s_back = nullptr; // the last frame's land, enlarged by the second core while this one draws the next
static bool s_record = false;  // record (true) or draw now (false)
static uint8_t s_opSmooth = 1; // smooth edges for the shapes recorded next

static void listReset() { s_nOps = s_nF = s_nCh = 0; }
static void smoothOps(bool on) {
  s_opSmooth = on;
  if (!s_record) Raster::smooth(on);
}

// A new op with nf numbers, covering half-size columns [xlo, xhi].
static float *addOp(uint8_t kind, int nf, uint16_t c, uint8_t a, float xlo, float xhi) {
  if (!s_ops || s_nOps >= MAXOPS || s_nF + nf > MAXF) return nullptr;
  if (xhi < -2 || xlo > FW + 2) return nullptr;
  Op &o = s_ops[s_nOps++];
  o.kind = kind; o.n = 0; o.a = a; o.size = s_opSmooth; o.c = c; o.str = 0; o.at = (uint32_t)s_nF;
  o.x0 = (int16_t)clampf(floorf(xlo * 2) - 3, -1000, 1000);
  o.x1 = (int16_t)clampf(ceilf(xhi * 2) + 3, -1000, 1000);
  float *f = s_fpool + s_nF;
  s_nF += nf;
  return f;
}
static void poly(const float *xy, int n, uint16_t c, uint8_t a = 255) {
  if (!s_record) { Raster::poly(xy, n, c, a); return; }
  if (n < 3 || n > 16 || !a) return;
  float lo = xy[0], hi = xy[0];
  for (int i = 1; i < n; i++) { lo = fminf(lo, xy[i * 2]); hi = fmaxf(hi, xy[i * 2]); }
  float *f = addOp(OP_POLY, n * 2, c, a, lo, hi);
  if (!f) return;
  s_ops[s_nOps - 1].n = (uint8_t)n;
  memcpy(f, xy, sizeof(float) * n * 2);
}
static void line(float x0, float y0, float x1, float y1, float w, uint16_t c, uint8_t a = 255) {
  if (!s_record) { Raster::line(x0, y0, x1, y1, w, c, a); return; }
  if (!a) return;
  float *f = addOp(OP_LINE, 5, c, a, fminf(x0, x1) - w, fmaxf(x0, x1) + w);
  if (!f) return;
  f[0] = x0; f[1] = y0; f[2] = x1; f[3] = y1; f[4] = w;
}
static void ellipse(float cx, float cy, float rx, float ry, uint16_t c, uint8_t a = 255) {
  if (!s_record) { Raster::ellipse(cx, cy, rx, ry, c, a); return; }
  if (!a) return;
  float *f = addOp(OP_ELLIPSE, 4, c, a, cx - rx, cx + rx);
  if (!f) return;
  f[0] = cx; f[1] = cy; f[2] = rx; f[3] = ry;
}
static void circle(float cx, float cy, float r, uint16_t c, uint8_t a = 255) { ellipse(cx, cy, r, r, c, a); }
static void ellipseRot(float cx, float cy, float rx, float ry, float ang, uint16_t c, uint8_t a = 255) {
  if (!s_record) { Raster::ellipseRot(cx, cy, rx, ry, ang, c, a); return; }
  if (fmaxf(rx, ry) < 5) {
    // Small (a leaf, a petal): an octagon, its corners worked out once here
    // rather than in every strip it touches.
    static const float CS[8] = {1, 0.7071f, 0, -0.7071f, -1, -0.7071f, 0, 0.7071f};
    float p[16], ca = cosf(ang), sa = sinf(ang);
    for (int i = 0; i < 8; i++) {
      float ex = CS[i] * rx, ey = CS[(i + 6) & 7] * ry;
      p[i * 2] = cx + ex * ca - ey * sa;
      p[i * 2 + 1] = cy + ex * sa + ey * ca;
    }
    poly(p, 8, c, a);
    return;
  }
  if (!a) return;
  float m = fmaxf(rx, ry);
  float *f = addOp(OP_ELLROT, 5, c, a, cx - m, cx + m);
  if (!f) return;
  f[0] = cx; f[1] = cy; f[2] = rx; f[3] = ry; f[4] = ang;
}
static void rect(float x, float y, float w, float h, uint16_t c, uint8_t a = 255) {
  if (!s_record) { Raster::rect(x, y, w, h, c, a); return; }
  if (!a || w <= 0 || h <= 0) return;
  float *f = addOp(OP_RECT, 4, c, a, x, x + w);
  if (!f) return;
  f[0] = x; f[1] = y; f[2] = w; f[3] = h;
}
static void roundRect(float x, float y, float w, float h, float r, uint16_t c, uint8_t a = 255) {
  if (!s_record) { Raster::roundRect(x, y, w, h, r, c, a); return; }
  if (!a || w <= 0 || h <= 0) return;
  float *f = addOp(OP_RRECT, 5, c, a, x, x + w);
  if (!f) return;
  f[0] = x; f[1] = y; f[2] = w; f[3] = h; f[4] = r;
}

// --- text ---------------------------------------------------------------------------

// Text goes wherever the picture is being drawn: the half-size frame while
// a world is made, the full-size screen otherwise (s_txtK screen pixels to a
// frame pixel), so letters stay sharp instead of being blurred by the upscale.
static int s_txtK = 1;
static void glyph(int lx, int ly, unsigned char ch, int size, uint16_t col) {
  uint16_t *buf = Raster::buffer();
  const int k = s_txtK, bw = Raster::width(), bh = Raster::height();
  const int px = size * k;
  for (int cx = 0; cx < 5; cx++) {
    uint8_t bits = font[ch * 5 + cx];
    for (int cy = 0; cy < 8; cy++, bits >>= 1) {
      if (!(bits & 1)) continue;
      int x0 = (lx + cx * size) * k, y0 = (ly + cy * size) * k;
      for (int yy = y0; yy < y0 + px; yy++) {
        if (yy < 0 || yy >= bh) continue;
        for (int xx = x0; xx < x0 + px; xx++) if (xx >= 0 && xx < bw) buf[yy * bw + xx] = col;
      }
    }
  }
}
static int textW(const char *s, int size) { return (int)strlen(s) * 6 * size; }
// Recorded, text keeps its string; each strip draws the glyph rows in it.
static void txt(int x, int y, const char *s, int size, uint16_t col, bool shadow = true) {
  if (s_record) {
    int len = (int)strlen(s);
    if (!s_cpool || s_nCh + len + 1 > MAXCH) return;
    float *f = addOp(OP_TEXT, 3, col, 255, (float)x, (float)(x + len * 6 * size + 1));
    if (!f) return;
    Op &o = s_ops[s_nOps - 1];
    o.n = shadow ? 1 : 0;
    o.str = (uint16_t)s_nCh;
    f[0] = (float)x; f[1] = (float)y; f[2] = (float)size;
    memcpy(s_cpool + s_nCh, s, len + 1);
    s_nCh += len + 1;
    return;
  }
  if (shadow)
    for (int k = 0; s[k]; k++) glyph(x + 1 + k * 6 * size, y + 1, (unsigned char)s[k], size, 0);
  for (int k = 0; s[k]; k++) glyph(x + k * 6 * size, y, (unsigned char)s[k], size, col);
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

static void loadingFrame(float p) {
  waitAsync();
  target(s_frame, FW, FH);
  setScale(1);
  Raster::smooth(false);
  s_txtK = 1;
  for (int y = 0; y < FH; y++) for (int x = 0; x < FW; x++) s_frame[y * FW + x] = rgb565(12 + y * 0.2f, 14 + y * 0.25f, 34 + y * 0.4f);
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
  HalfRes::present(s_panel, s_gfx->flipped(), s_frame);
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
      // Cones get a rounded tip, 1 - (d/r)^1.5, not a needle point a texel wide.
      float q = sqrtf(d2) / r;
      float t = cone ? H * (1 - q * sqrtf(q)) : H * sqrtf(1 - d2 / (r * r));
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
static volatile uint32_t s_workerBusy = 0; // us the second core spent in jobs (summed)
static SemaphoreHandle_t s_go = nullptr, s_done = nullptr;
static Job s_job = nullptr;
static int s_jobA = 0, s_jobB = 0;
static bool s_async = false; // a job is running on the second core on its own
static void workerTask(void *) {
  for (;;) {
    xSemaphoreTake(s_go, portMAX_DELAY);
    uint32_t j0 = micros();
    s_job(s_jobA, s_jobB);
    s_workerBusy += micros() - j0;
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
static uint32_t s_parMain = 0, s_parWait = 0; // parallel(): this core's half, then waiting for the other
static void parallel(Job j, int n) {
  waitAsync();
#ifndef PC_SIM
  if (s_worker) {
    s_job = j;
    s_jobA = 0; s_jobB = n / 2;
    uint32_t a0 = micros();
    xSemaphoreGive(s_go);
    j(n / 2, n);
    uint32_t a1 = micros();
    xSemaphoreTake(s_done, portMAX_DELAY);
    s_parMain += a1 - a0; s_parWait += micros() - a1;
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
  s_seed = s_benchSeed ? s_benchSeed : esp_random() | 1; // (the bench: the same land every time)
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
  // 1b. Talus: loose ground settles until no slope is steeper than TALUS
  // units per texel (about 70 degrees). Near-vertical walls - the terraces'
  // risers, knife-edge ridges - were crossed in a single ray step, and each
  // screen column then faded across them differently: a comb of vertical
  // stripes. Settled, every cliff spans several steps and shades smoothly.
  // Heights here are 1/256 units: whole part in bits 16-23, fraction 24-31.
#ifndef NO_TALUS
  {
    const int TALUS = 3 * 256;
    auto h16 = [](uint32_t m) { return (int)(((m >> 8) & 0xff00) | (m >> 24)); };
    auto put = [](uint32_t &m, int h) { h = h < 0 ? 0 : h > 0xffff ? 0xffff : h; m = (m & 0xffff) | ((uint32_t)(h >> 8) << 16) | ((uint32_t)(h & 255) << 24); };
    for (int pass = 0; pass < 6; pass++)
      for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
          uint32_t &a = s_map[y * N + x];
          uint32_t *nb[2] = {&s_map[y * N + ((x + 1) & MASK)], &s_map[((y + 1) & MASK) * N + x]};
          for (uint32_t *b : nb) {
            int ha = h16(a), hb = h16(*b), dd = ha - hb;
            if (dd > TALUS) { int m = (dd - TALUS) / 2; put(a, ha - m); put(*b, hb + m); }
            else if (-dd > TALUS) { int m = (-dd - TALUS) / 2; put(a, ha + m); put(*b, hb - m); }
          }
        }
  }
#endif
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
        stampTree(x + 0.5f, y + 0.5f, 1.9f, 5 + lattice(x, y, 10) * 3, 2, false); // a tall rounded crown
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
  if (s_hmax) {
    uint8_t *hm = s_hmax;
    int all = SEA;
    for (int by = 0; by < 64; by++)
      for (int bx = 0; bx < 64; bx++) {
        int m = SEA;
        for (int y = by * 8; y < by * 8 + 8; y++)
          for (int x = bx * 8; x < bx * 8 + 8; x++) { int h = heightAt(x, y); if (h > m) m = h; }
        hm[by * 64 + bx] = (uint8_t)(m < 255 ? m + 1 : 255);
        if (m + 1 > all) all = m + 1;
      }
    s_hmaxAll = all > 255 ? 255 : all;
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
static uint16_t *s_cloudCol = nullptr; // each cloud texel's shaded colour (made with the world), PSRAM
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

static void drawSky() {
  float r0, g0, b0, r1, g1, b1;
  unhex(W->skyTop, r0, g0, b0);
  unhex(W->skyHorizon, r1, g1, b1);
  // Three stops: a deep zenith, the sky's own blue, and a bright band where
  // the light skims the horizon.
  float zr = r0 * 0.72f, zg = g0 * 0.78f, zb = b0 * 0.9f;
  float br = lerpf(r1, 255, 0.25f), bg = lerpf(g1, 255, 0.25f), bb = lerpf(b1, 255, 0.25f);
  if (s_tod == T_NIGHT) { br = r1; bg = g1; bb = b1; }
  for (int y = 0; y < FH; y++) {
    float t = clampf((y - (s_cam.horizon - 110)) / 112.0f, 0, 1), r, g, b;
    if (t < 0.55f) { float q = t / 0.55f; r = lerpf(zr, r0, q); g = lerpf(zg, g0, q); b = lerpf(zb, b0, q); }
    else if (t < 0.9f) { float q = (t - 0.55f) / 0.35f; q = q * q; r = lerpf(r0, r1, q); g = lerpf(g0, g1, q); b = lerpf(b0, b1, q); }
    else { float q = (t - 0.9f) / 0.1f; r = lerpf(r1, br, q); g = lerpf(g1, bg, q); b = lerpf(b1, bb, q); }
    uint16_t c = rgb565(r, g, b);
    uint16_t *row = s_frame + y * FW;
    for (int x = 0; x < FW; x++) row[x] = c;
  }
  memset(s_depth, 254, FW * FH); // the sky: farthest, and even (odd marks water)
  float shearS = tanf(s_cam.roll);
  // Stars at night: fixed in azimuth and elevation, twinkling.
  if (s_tod == T_NIGHT)
    for (int k = 0; k < 90; k++) {
      uint32_t h = (uint32_t)k * 2654435761u;
      float az = (h & 0xffff) / 65536.0f * 2 * PI_F, el = 0.04f + ((h >> 16) & 0x3ff) / 1024.0f * 0.9f;
      float x = azToX(az);
      if (x < 0 || x >= FW) continue;
      float y = s_cam.horizon - tanf(el) * SCALE + (x - FW / 2) * shearS;
      if (y < 0 || y >= FH) continue;
      float tw = 0.55f + 0.45f * sinf(s_t * (2 + (k & 3)) + k);
      uint16_t &p = s_frame[(int)y * FW + (int)x];
      p = blend(p, 0xffff, (uint8_t)(255 * tw * (k % 5 == 0 ? 1 : 0.6f)));
    }
  // The sun (or the moon), soft through the haze.
  float sx = azToX(W->sunAz);
  s_sunCol = -100;
  s_sunX = -1000;
  if (sx > -50 && sx < FW + 50) {
    float sy = s_cam.horizon - tanf(W->sunEl) * SCALE + (sx - FW / 2) * shearS;
    s_sunCol = (int)sx;
    s_sunX = sx; s_sunY = sy;
    uint16_t sc = rgb(W->sun);
    if (s_tod == T_NIGHT) {
      circle(sx, sy, 22, sc, 18);
      circle(sx, sy, 9, sc, 40);
      circle(sx, sy, 5, rgb(0xf4f6ff));
      circle(sx + 1.6f, sy - 1, 4, rgb(0xd8dcf0)); // its shadowed side
    } else {
      // Rays fanning from a low sun, turning slowly.
      if (W->sunEl < 0.4f)
        for (int k = 0; k < 7; k++) {
          float a = k * 0.9f + s_t * 0.05f + sinf(s_t * 0.3f + k) * 0.08f, w = 0.05f + 0.03f * sinf(k * 2.1f);
          float L = 150;
          float tri[6] = {sx, sy, sx + cosf(a - w) * L, sy + sinf(a - w) * L, sx + cosf(a + w) * L, sy + sinf(a + w) * L};
          poly(tri, 3, sc, 16);
        }
      circle(sx, sy, 44, sc, 22);
      circle(sx, sy, 24, sc, 36);
      circle(sx, sy, 12, sc, 80);
      circle(sx, sy, 6, rgb(mixHex(W->sun, 0xffffff, 0.7f)));
    }
  }

}


// The sun's glow along the horizon and the cloud band, drawn after the land
// and only where the sky still shows (depth 254), blended in integers: most
// of both lie low, right where the hills come up.
static inline uint16_t blendSky(uint32_t p, uint32_t c, uint32_t a) { // a: 0..256 (used in 1/32: the spread word has room for x32)
  a = (a + 4) >> 3;
  if (a > 32) a = 32;
  uint32_t pp = (p | (p << 16)) & 0x07E0F81F, cc = (c | (c << 16)) & 0x07E0F81F;
  uint32_t m = ((pp * (32 - a) + cc * a) >> 5) & 0x07E0F81F;
  return (uint16_t)(m | (m >> 16));
}
static void drawSkyOver() {
  if (s_tod != T_NIGHT) {
    uint16_t sc = rgb(mixHex(W->sun, 0xffffff, 0.2f));
    float strength = s_tod == T_DAY ? 0.5f : 1.0f;
    float sh = tanf(s_cam.roll);
    for (int i = 0; i < FW; i++) {
      float d = wrapAng(s_cam.yaw + atanf((i + 0.5f - FW / 2) / SCALE) - W->sunAz);
      float g = expf(-d * d * 2.5f) * strength;
      if (g < 0.03f) continue;
      int hz = (int)(s_cam.horizon + (i + 0.5f - FW / 2) * sh);
      const int gk = (int)(150 * g * 256 / 255); // in 1/256
      for (int y = hz - 60 > 0 ? hz - 60 : 0; y < hz && y < FH; y++) {
        if (s_depth[y * FW + i] != 254) continue;
        int w = 60 - (hz - y); // (1 - (hz - y) / 60) in 1/60
        uint16_t &p = s_frame[y * FW + i];
        p = blendSky(p, sc, (uint32_t)(gk * w * w / 3600));
      }
    }
  }
  float cr, cg, cb, sr, sg, sb;
  unhex(W->cloud, cr, cg, cb);
  unhex(mixHex(W->skyHorizon, W->shade, 0.35f), sr, sg, sb);
  float shear = tanf(s_cam.roll);
  for (int i = 0; i < FW; i++) {
    float az = s_cam.yaw + atanf((i + 0.5f - FW / 2) / SCALE) + s_t * 0.004f;
    int cx = ((int)(az / (2 * PI_F) * CW * 3 + 100000 * CW)) % CW;
    float hz = s_cam.horizon + (i + 0.5f - FW / 2) * shear;
    for (int y = (int)fmaxf(0, hz - 70); y < (int)fminf(FH, hz - 2); y++) {
      if (s_depth[y * FW + i] != 254) continue; // land in front
      int cy = (int)((hz - y) * 0.56f);
      if (cy >= CH) continue;
      int a = s_clouds[cy * CW + cx];
      if (a < 8) continue;
      uint16_t &p = s_frame[y * FW + i];
      if (s_cloudCol) { p = blendSky(p, s_cloudCol[cy * CW + cx], (uint32_t)((a * 243) >> 8)); continue; }
      int a2 = cy + 2 < CH ? s_clouds[(cy + 2) * CW + cx] : 0;
      float k = clampf(0.62f + (a - a2) / 140.0f, 0.15f, 1);
      p = blend(p, rgb565(lerpf(sr, cr, k), lerpf(sg, cg, k), lerpf(sb, cb, k)), (uint8_t)(a * 0.95f));
    }
  }
}

// ---------------------------------------------------------------------------
// The terrain: a heightmap ray-caster
// ---------------------------------------------------------------------------
//
// All screen columns advance together, depth by depth: at distance z the
// rays cross the map along one line, L = C + f z -/+ r z tanF, so
// neighbouring columns read neighbouring texels. A texel at height h lands
// at y = horizon + roll shear + (camera height - h) SCALE / z and fills its
// column down to what nearer ground already covered (a y-buffer). Close up
// four texels are blended; each span shades from its own colour to the
// nearer sample's below it. Air: haze F = 1 - exp(-k z / zfar) toward the
// world's haze colour, plus mist that lies low, m = mist e^{-(h - sea)/16}
// growing with distance. Water marks its pixels for the reflections.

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

// Ray-cast screen columns [i0, i1). Fixed point throughout: positions in
// 1/256 texel, heights in 1/256 unit, colours blended spread.
#ifdef PC_SIM
long g_simSamples = 0;
#endif
// The march's depth steps and everything that depends only on the depth
// (fog, mist, detail, the map level), made once per world, so the land can
// be drawn in small groups of columns without redoing them per group.
struct ZStep { float z, dz; int16_t fa, mz, dhRow, detAmt, wa; uint8_t lvl, db; int32_t cliffDh; };
// How finely the march steps (see makeZSteps) and where column pairs start.
#ifndef NEAR_DZ0
#define NEAR_DZ0 0.5f // (0.42 before: 9% more steps, no visible difference)
#endif
#ifndef NEAR_GROW
#define NEAR_GROW 1.02f
#endif
#ifndef FAR_PAIR_Z0
#define FAR_PAIR_Z0 80.0f // (60 was visibly blocky; 80 is not)
#endif
#ifndef FAR_PAIR_Z
#define FAR_PAIR_Z FAR_PAIR_Z0 // beyond this depth pairs of columns share a sample (texels are about a pixel there)
#endif
#ifndef FAR_GROW
#define FAR_GROW 1.03f
#endif
static ZStep *s_zs = nullptr; // 420 of them, in PSRAM (read in order; fast memory is short)
static int s_nzs = 0;
static void makeZSteps() {
  float z = 1.4f, dz = NEAR_DZ0;
  s_nzs = 0;
  if (!s_zs) return;
  while (z < ZFAR && s_nzs < 420) {
    ZStep &Z = s_zs[s_nzs++];
    const float zf = z / ZFAR;
    Z.z = z; Z.dz = dz;
    Z.lvl = z > 250 ? 2 : z > 105 ? 1 : 0;
    Z.fa = (int16_t)(255 * (1 - expf(-W->fogDensity * 0.85f * powf(zf, 1.7f))));
    Z.mz = (int16_t)(256 * powf(zf, 1.25f));
    Z.dhRow = (int16_t)(z * 256 / SCALE); // world height per screen row, 1/256 units
    Z.cliffDh = (int32_t)(dz * 1.4f * 256); // rises faster than this per step: a face
    Z.detAmt = z < 80 ? (int16_t)(70 * (1 - z / 80)) : 0;
    Z.wa = (int16_t)(40 + (int)(150 * zf));
    Z.db = (uint8_t)(zf * 250) & 0xFE; // even; odd marks water
    z += dz;
    dz *= z < 80 ? NEAR_GROW : FAR_GROW; // far off, texels are under a pixel: bigger steps
  }
}

#ifndef EDGE_COLS
#define EDGE_COLS (FW / 4) // columns at each side where only every other one is marched (0: none)
#endif
static inline bool edgeSkip(int i) { return (i & 1) && (i < EDGE_COLS || i >= FW - EDGE_COLS); }
// The edge columns that were not marched: each the average of its two
// neighbours (the depth of the left one, for what is drawn over the land).
static void fillEdgeCols() {
  for (int i = 1; i < FW; i += 2) {
    if (!edgeSkip(i)) continue;
    const int l = i - 1, r = i + 1 < FW ? i + 1 : i - 1;
    for (int y = 0; y < FH; y++) {
      uint32_t a = s_frame[y * FW + l], b = s_frame[y * FW + r];
      s_frame[y * FW + i] = (uint16_t)((a & b) + (((a ^ b) & 0xF7DE) >> 1));
      s_depth[y * FW + i] = s_depth[y * FW + l];
    }
  }
}
static void IRAM_ATTR drawTerrainCols(int i0, int i1) {
  const TerrainFrame &T = s_tf;
  const Cam &c = s_cam;
  const uint8_t *csh = s_mem->cshadow, *strata = s_mem->strata, *detail = s_mem->detail;
  int16_t ybuf[FW], pR[FW], pG[FW], pB[FW];
  int32_t pH[FW]; // the last sample's height in each column, to tell a cliff from a slope
  float hcol[FW];
  for (int i = i0; i < i1; i++) { ybuf[i] = FH; pR[i] = -1; hcol[i] = c.horizon + (i + 0.5f - FW / 2) * T.shear; }
  // Sharper middle, softer edges: in the outer quarters of the screen only
  // every other column is marched (the rest are filled in afterwards from
  // their neighbours, see fillEdgeCols). A closed column costs nothing here.
  for (int i = i0; i < i1; i++) if (edgeSkip(i)) ybuf[i] = 0;
  const float OFF = 65536.0f;
  int open = i1 - i0;
  for (int si = 0; si < s_nzs && open > 0; si++) {
    const ZStep &Z = s_zs[si];
    const float z = Z.z;
    const float invz = SCALE / z, half = z * TANF;
    const float lx0 = c.x + T.fx * z - T.rx * half + OFF, ly0 = c.y + T.fy * z - T.ry * half + OFF;
    const float stx = T.rx * 2 * half / FW, sty = T.ry * 2 * half / FW;
    const int lvl = Z.lvl;
    const uint32_t *map = lvl == 2 ? s_mip2 : lvl == 1 ? s_mip1 : s_map;
    const int lm = (N >> lvl) - 1, lsh = 9 - lvl; // row shift: width = 2^lsh
    // Texel coordinates at this level, in 1/256 of a texel.
    int32_t px = (int32_t)((lx0 + stx * (i0 + 0.5f)) * (256 >> lvl)), py = (int32_t)((ly0 + sty * (i0 + 0.5f)) * (256 >> lvl));
    const int32_t dpx = (int32_t)(stx * (256 >> lvl)), dpy = (int32_t)(sty * (256 >> lvl));
    const int fa = Z.fa, mz = Z.mz, dhRow = Z.dhRow, cliffDh = Z.cliffDh, detAmt = Z.detAmt, wa = Z.wa;
    const uint8_t db = Z.db;
    const float camOff = c.h * invz, hk = invz / 256;
    // A column is done once its open rows are all above where even the
    // highest ground could still show from here on (no further sample can).
    const float doneOff = (c.h - s_hmaxAll) * (c.h >= s_hmaxAll ? SCALE / ZFAR : invz);
    const float hb256 = hk * 256; // rows per world unit at this depth
    // Far steps: pairs of columns share one sample (see below).
    const bool pairs = z > FAR_PAIR_Z;
    int lastI = -2, sHf = 0, sR = 0, sG = 0, sB = 0, sWx = 0, sWy = 0;
    bool sW = false;
    open = 0;
    for (int i = i0; i < i1; i++, px += dpx, py += dpy) {
      int yb = ybuf[i];
      if (yb <= 0) continue;
      if (yb <= hcol[i] + doneOff) { ybuf[i] = 0; continue; }
      open++;
      if (s_hmax) {
        // Skip the sample when even the highest ground in its block would not
        // reach this column's open rows (before reading the map).
        int jx0 = (px >> 8) << lvl, jy0 = (py >> 8) << lvl;
        int hb = s_hmax[((jy0 >> 3) & 63) * 64 + ((jx0 >> 3) & 63)];
        if (hcol[i] + camOff - hb * hb256 >= yb) continue;
      }
#ifdef PC_SIM
      g_simSamples += i < FW / 2 ? 1 : 65536;
#endif
      int hf, R, G, B, top, wx, wy;
      bool water;
      if (pairs && (i & 1) && lastI == i - 1) {
        // Far off (texels under a pixel): this column shares its left
        // neighbour's sample - height, colour - but finds its own row.
        hf = sHf; R = sR; G = sG; B = sB; water = sW; wx = sWx; wy = sWy;
        top = (int)(hcol[i] + camOff - (water ? (SEA << 8) : hf) * hk);
        if (top >= yb) continue;
        if (top < 0) top = 0;
      } else {
        int jx = px >> 8, jy = py >> 8, u = px & 255, v = py & 255;
        const uint32_t *r0 = map + ((jy & lm) << lsh), *r1 = map + (((jy + 1) & lm) << lsh);
        uint32_t m00 = r0[jx & lm], m10 = r0[(jx + 1) & lm], m01 = r1[jx & lm], m11 = r1[(jx + 1) & lm];
        // Heights in 1/256 units: whole part and fraction (see making a world).
        int h00 = ((m00 >> 8) & 0xff00) | (m00 >> 24), h10 = ((m10 >> 8) & 0xff00) | (m10 >> 24);
        int h01 = ((m01 >> 8) & 0xff00) | (m01 >> 24), h11 = ((m11 >> 8) & 0xff00) | (m11 >> 24);
        int ha = h00 + (((h10 - h00) * u) >> 8), hb = h01 + (((h11 - h01) * u) >> 8);
        hf = ha + (((hb - ha) * v) >> 8);
        uint32_t u5 = u >> 3, v5 = v >> 3;
        uint32_t cs = lerpSpread(lerpSpread(spread(m00), spread(m10), u5), lerpSpread(spread(m01), spread(m11), u5), v5);
        R = (cs >> 11) & 31; G = (cs >> 21) & 63; B = cs & 31;
        water = hf < (SEA << 8);
        top = (int)(hcol[i] + camOff - (water ? (SEA << 8) : hf) * hk);
        if (top >= yb) continue;
        if (top < 0) top = 0;
        wx = jx << lvl; wy = jy << lvl; // level-0 texel, for ripples and glints
        // Cloud shadows drift over land and water alike.
        int cshd = lvl == 2 ? 0 : csh[(((wy + T.co2) >> 3) & 63) * 64 + (((wx + T.co) >> 3) & 63)]; // (lost in the haze far off)
        if (cshd) { int k = 256 - (cshd >> 1); R = R * k >> 8; G = G * k >> 8; B = B * k >> 8; }
        if (detAmt && !water) {
          int k = 256 + (((int)detail[((py >> 6) & 63) * 64 + ((px >> 6) & 63)] - 128) * detAmt >> 7);
          R = R * k >> 8; G = G * k >> 8; B = B * k >> 8;
        }
        if (water) {
          R += ((T.sR - R) * wa) >> 8; G += ((T.sG - G) * wa) >> 8; B += ((T.sB - B) * wa) >> 8;
          int rp0 = s_ripple[((wy + T.ro) & 63) * 64 + ((wx + T.ro2) & 63)] + s_ripple[((wy - T.ro2 + 17) & 63) * 64 + ((wx - T.ro + 31) & 63)] - 256;
          int rp = rp0 * T.ripAmp >> 4;
          R += rp >> 5; G += rp >> 4; B += rp >> 5;
          // Foam on the shallows, breaking in slow waves toward the shore.
          int dd = (SEA << 8) - hf;
          if (lvl == 0 && dd < 900) {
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
        if (pairs) { sHf = hf; sR = R; sG = G; sB = B; sW = water; sWx = wx; sWy = wy; lastI = i; }
      }
      uint16_t *p = s_frame + top * FW + i;
      uint8_t *d = s_depth + top * FW + i;
      int n = yb - top;
      uint8_t dw = water ? db | 1 : db;
      if (pR[i] < 0 || n < 2 || water) {
        uint16_t col = (uint16_t)((R << 11) | (G << 5) | B);
        for (int y = 0; y < n; y++, p += FW, d += FW) { *p = col; *d = dw; }
      } else {
        // Shade down the span to the nearer sample below: cliffs read as
        // surfaces, not stretched stripes.
        int r8 = R << 8, g8 = G << 8, b8 = B << 8;
        int dr = ((pR[i] << 8) - r8) / n, dg = ((pG[i] << 8) - g8) / n, dbb = ((pB[i] << 8) - b8) / n;
        if (n >= 3 && lvl < 2 && hf - pH[i] > cliffDh) {
          // A steep face: rock strata by world height, and darker toward its
          // foot, where less sky reaches it.
          const uint8_t *st = strata + (((wx + wy * 3) >> 2) & 63);
          int hr = hf, foot = n >= 6 ? (70 << 8) / n : 0, fk = 0;
          int amt = 80 - (fa >> 2);
          for (int y = 0; y < n; y++, p += FW, d += FW, r8 += dr, g8 += dg, b8 += dbb, hr -= dhRow, fk += foot) {
            int k = 256 + (((int)st[((hr >> 7) & 63) << 6] - 128) * amt >> 7) - (fk >> 8);
            int rr = ((r8 >> 8) * k) >> 8, gg = ((g8 >> 8) * k) >> 8, bb = ((b8 >> 8) * k) >> 8;
            *p = (uint16_t)(((rr > 31 ? 31 : rr) << 11) | ((gg > 63 ? 63 : gg) << 5) | (bb > 31 ? 31 : bb));
            *d = dw;
          }
        } else {
          for (int y = 0; y < n; y++, p += FW, d += FW, r8 += dr, g8 += dg, b8 += dbb) {
            *p = (uint16_t)(((r8 >> 8) << 11) | ((g8 >> 8) << 5) | (b8 >> 8));
            *d = dw;
          }
        }
      }
      pR[i] = R; pG[i] = G; pB[i] = B; pH[i] = hf;
      ybuf[i] = top;
    }
  }
}


static const int TCHUNK = 38;
static int s_tNext = 0;
static void terrainChunks(int, int) {
  for (;;) {
    int c = __atomic_fetch_add(&s_tNext, 1, __ATOMIC_ACQ_REL), i0 = c * TCHUNK;
    if (i0 >= FW) break;
    drawTerrainCols(i0, i0 + TCHUNK < FW ? i0 + TCHUNK : FW);
  }
}
// Whether the second core has finished what it was given (without waiting).
static bool workerFree() {
#ifndef PC_SIM
  if (s_async && xSemaphoreTake(s_done, 0) == pdTRUE) s_async = false;
  return !s_async;
#else
  return true;
#endif
}
static void startAsync(Job j) {
#ifndef PC_SIM
  s_job = j; s_jobA = s_jobB = 0;
  s_async = true;
  xSemaphoreGive(s_go);
#else
  j(0, 0);
#endif
}
// The land on both cores: this one starts at once; the second joins as soon
// as it is free, and the two share the rest a group of columns at a time.
static void stealStrips();
static void terrainShared() {
  __atomic_store_n(&s_tNext, 0, __ATOMIC_RELEASE);
  bool handed = false;
  for (;;) {
#ifndef PC_SIM
    if (!handed && s_worker && workerFree()) { startAsync(terrainChunks); handed = true; }
#endif
    int c = __atomic_fetch_add(&s_tNext, 1, __ATOMIC_ACQ_REL), i0 = c * TCHUNK;
    if (i0 >= FW) break;
    drawTerrainCols(i0, i0 + TCHUNK < FW ? i0 + TCHUNK : FW);
  }
  if (!handed) stealStrips();
  uint32_t w0 = micros();
  if (handed) waitAsync();
  s_parWait += micros() - w0;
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
  terrainShared();
}

static inline bool isWater(int y, int i) { return s_depth[y * FW + i] & 1; }

// Reflections, in screen space: a water pixel shows the pixel as far above
// the top of its stretch of water as it is below it - the far shore, the
// mountains and the sky, mirrored - wavering with the ripples, stronger
// toward the distance (Fresnel), darkened a touch.
static void drawReflections() {
  static int8_t wob[FH];
  static uint8_t rowA[FH]; // how strongly each row reflects (all the float work, once per row)
  const int base = (int)(W->reflect * 255);
  for (int y = 0; y < FH; y++) {
    wob[y] = (int8_t)(sinf(y * 1.3f + s_t * 3.1f) * W->ripple * 2.2f);
    float depthK = clampf(1 - (y - s_cam.horizon) / (FH - s_cam.horizon + 1) * 0.55f, 0.35f, 1);
    int a = (int)(base * depthK);
    rowA[y] = (uint8_t)(a > 255 ? 255 : a);
  }
  for (int i = 0; i < FW; i++) {
    int top = -1;
    for (int y = 0; y < FH; y++) {
      if (!isWater(y, i)) { top = -1; continue; }
      if (top < 0) top = y;
      int src = 2 * top - y - 1;
      if (src < 0) src = 0;
      int sx = i + wob[y];
      sx = sx < 0 ? 0 : sx >= FW ? FW - 1 : sx;
      // The mirrored pixel, darkened to 7/8, mixed in by the row's strength:
      // all three channels at once, spread apart in one word.
      uint32_t sv = s_frame[src * FW + sx], pv = s_frame[y * FW + i];
      uint32_t w = rowA[y] >> 3, ws = (w * 7 + 4) >> 3;
      uint32_t sp = (sv | (sv << 16)) & 0x07E0F81F, pp = (pv | (pv << 16)) & 0x07E0F81F;
      uint32_t m = ((pp * (32 - w) + sp * ws) >> 5) & 0x07E0F81F;
      s_frame[y * FW + i] = (uint16_t)(m | (m >> 16));
    }
  }
}

// ---------------------------------------------------------------------------
// Things in the air: projection, depth-tested
// ---------------------------------------------------------------------------

// The camera's turn and tilt, worked out again only when they change (this
// is called some 1500 times a frame, all on the main core).
static float s_pjYaw = 1e9f, s_pjRoll = 1e9f, s_pjFx = 1, s_pjFy = 0, s_pjT = 0;
static bool project(float wx, float wy, float wz, float &sx, float &sy, float &zc) {
  if (s_cam.yaw != s_pjYaw) { s_pjYaw = s_cam.yaw; s_pjFx = cosf(s_pjYaw); s_pjFy = sinf(s_pjYaw); }
  if (s_cam.roll != s_pjRoll) { s_pjRoll = s_cam.roll; s_pjT = tanf(s_pjRoll); }
  float dx = wx - s_cam.x, dy = wy - s_cam.y;
  const float fx = s_pjFx, fy = s_pjFy;
  zc = dx * fx + dy * fy;
  float xc = -dx * fy + dy * fx;
  if (zc < NEAR) return false;
  float iz = SCALE / zc;
  sx = FW / 2 + xc * iz;
  sy = s_cam.horizon + (s_cam.h - wz) * iz + (sx - FW / 2) * s_pjT;
  return true;
}

static inline uint8_t depthByte(float z) { return (uint8_t)clampf(z / ZFAR * 250, 0, 252); }
static inline bool visibleAt(float sx, float sy, float zc) {
  int ix = (int)sx, iy = (int)sy;
  if (ix < 0 || iy < 0 || ix >= FW || iy >= FH) return true;
  return depthByte(zc) < s_depth[iy * FW + ix];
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
// Rings and lanterns are drawn in two parts: the soft glow into the
// half-size land (s_softPart), the bright core over it at full size.
static bool s_softPart = false;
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
  for (int k = 0; k <= 32; k += s_softPart ? 2 : 1) { // the soft glow: half as many, longer segments
    float a = k * 2 * PI_F / 32 + s_t * 0.3f;
    float wx = g.x + ux * cosf(a) * RING_R * grow, wy = g.y + uy * cosf(a) * RING_R * grow, wz = g.z + sinf(a) * RING_R * grow;
    float sx = 0, sy = 0, zc = 0;
    bool ok = project(wx, wy, wz, sx, sy, zc) && zc > 3;
    if (ok && pok && visibleAt((sx + px) / 2, (sy + py) / 2, (zc + pz) / 2)) {
      float w = clampf(1.3f * SCALE / zc, 0.7f, 3.5f);
      float f = 1 - hazeOf(zc) * 0.85f;
      if (s_softPart) line(px, py, sx, sy, w * 2.4f * (g.gate ? 1.6f : 1), rgb(glow), (uint8_t)fminf(255, 70 * f * fade * glowK));
      else line(px, py, sx, sy, w * 0.8f, rgb(core), (uint8_t)(230 * f * fade));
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
  if (s_softPart) {
    circle(sx, sy, fminf(r * 4.4f * reach, 30), rgb(0xff9030), (uint8_t)fminf(255, 12 * fog * flick * gk));
    circle(sx, sy, fminf(r * 3.0f * reach, 20), rgb(0xffa040), (uint8_t)fminf(255, 22 * fog * flick * gk));
    circle(sx, sy, r * 1.9f, rgb(0xffc060), (uint8_t)fminf(255, 50 * fog * flick * gk));
    return;
  }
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
// The sun's glow: wide soft rings of its light over everything near it,
// stronger the lower it stands (dawn, dusk).
static void drawSunGlow() {
  if (s_tod == T_NIGHT || s_sunX < -60 || s_sunX >= FW + 60 || s_sunY < -60 || s_sunY >= FH + 60) return;
  int ix = (int)clampf(s_sunX, 0, FW - 1), iy = (int)clampf(s_sunY, 0, FH - 1);
  if (s_sunX >= 0 && s_sunX < FW && s_sunY >= 0 && s_sunY < FH && s_depth[iy * FW + ix] < 254) return; // behind the land
  float k = s_tod == T_DAY ? 0.6f : 1.0f;
  uint16_t c = rgb(mixHex(W->sun, 0xffffff, 0.35f));
  // Soft anyway: drawn into the half-size land, four times fewer pixels.
  if (s_tod == T_DAY) return;
  Raster::circle(s_sunX, s_sunY, 44, c, (uint8_t)(16 * k));
  Raster::circle(s_sunX, s_sunY, 20, c, (uint8_t)(26 * k));
}

static void drawFlare() {
  if (s_tod == T_NIGHT || s_sunX < 0 || s_sunX >= FW || s_sunY < 0 || s_sunY >= FH) return;
  if (s_depth[(int)s_sunY * FW + (int)s_sunX] < 254) return; // behind the land
  float dx = FW / 2 - s_sunX, dy = FH / 2 - s_sunY;
  float near = 1 - clampf(sqrtf(dx * dx + dy * dy) / 160, 0, 1);
  if (near <= 0) return;
  static const float at[4] = {0.5f, 0.9f, 1.3f, 1.7f}, rr[4] = {5, 10, 4, 14};
  static const uint32_t cols[4] = {0xfff0c0, 0xa0d8ff, 0xffc8a0, 0xc8b0ff};
  for (int k = 0; k < 4; k++) circle(s_sunX + dx * at[k] * 2, s_sunY + dy * at[k] * 2, rr[k], rgb(cols[k]), (uint8_t)(40 * near));
}

// --- the heron -------------------------------------------------------------------------

// The heron, in its own frame (x forward, y right, z up), drawn after
// photographs of a grey heron in flight over a river: long broad wings
// bowed down at the tips, pale ash-grey coverts with a whitish leading edge,
// slate secondaries behind with a ragged trailing edge, black primaries
// spread like fingers; a white head and neck folded back into the
// shoulders, a black stripe over the eye running back into a plume, a long
// yellow bill, and the legs trailing well past the tail. Seen from below,
// the wing is paler. Drawn twice: hard-edged, then with smooth edges, so
// the triangles never show seams and the outline is clean.
//
// The pose:  flap  wingbeat phase        glide  0 beating .. 1 held out, bowed
//            fold  1 = wings folded      legs   0 trailing .. 1 hanging (landing)
//            neck  0 tucked .. 1 stretched up (standing)
struct HeronPose { float flap = 0, glide = 0, fold = 0, legs = 0, neck = 0; };

static void drawHeron(float cx, float cy, float cz, float yaw, float bank, float pitch, const HeronPose &P,
                      bool mirror = false, uint8_t alpha = 255) {
  const float S = 1.12f;
  float b = sinf(P.flap) * (1 - P.glide);           // > 0: wings up
  float bow = P.glide * 0.9f + (b < 0 ? -b * 0.35f : 0); // tips bowed down: a glide, a downstroke
  float fw = b > 0 ? 1 - 0.12f * b : 1;              // a little in on the upstroke
  float(&V)[160][3] = s_mem->heronV;
  int nv = 0;
  auto add = [&](float x, float y, float z) { V[nv][0] = x; V[nv][1] = y; V[nv][2] = z; return nv++; };
  auto mixP = [&](int a, int c, float t) {
    return add(lerpf(V[a][0], V[c][0], t), lerpf(V[a][1], V[c][1], t), lerpf(V[a][2], V[c][2], t));
  };
  // Body.
  int C = add(1.4f, 0, 0.2f), Tp = add(-0.3f, 0, 0.78f), Rp = add(-2.2f, 0, 0.3f), Bl = add(-0.4f, 0, -0.55f);
  int SL = add(-0.3f, -0.75f, 0.15f), SR = add(-0.3f, 0.75f, 0.15f);
  // Neck and head: tucked into the shoulders in flight (the neck a pouch
  // below the breast), stretched up when she stands.
  float nk = P.neck;
  int N1 = add(lerpf(1.7f, 1.45f, nk), 0, lerpf(-0.3f, 0.6f, nk));
  int N2 = add(lerpf(2.35f, 1.85f, nk), 0, lerpf(0.25f, 2.3f, nk));
  float hx = lerpf(2.75f, 2.2f, nk), hz = lerpf(0.62f, 3.5f, nk);
  int NL = add(V[N2][0] - 0.1f, -0.3f, V[N2][2]), NR = add(V[N2][0] - 0.1f, 0.3f, V[N2][2]);
  int Hd = add(hx, 0, hz), HT = add(hx - 0.15f, 0, hz + 0.36f);
  int HL = add(hx + 0.05f, -0.22f, hz + 0.15f), HR = add(hx + 0.05f, 0.22f, hz + 0.15f);
  int BT = add(hx + 2.0f, 0, hz - 0.12f - 0.4f * nk), BU = add(hx + 0.3f, 0, hz + 0.12f);
  int PL = add(hx - 1.5f, 0, hz + 0.05f); // the plume's end
  // Tail.
  int TL = add(-3.2f, -0.6f, 0.38f), TR = add(-3.2f, 0.6f, 0.38f), TC = add(-3.45f, 0, 0.42f);
  // Legs: trailing past the tail, or hanging down and forward to land.
  float lg = P.legs;
  int HipL = add(-1.8f, -0.15f, 0.1f), HipR = add(-1.8f, 0.15f, 0.1f);
  int FtL = add(lerpf(-5.3f, -0.1f, lg), -0.14f - 0.2f * lg, lerpf(0.3f, -4.0f, lg));
  int FtR = add(lerpf(-5.3f, 0.2f, lg), 0.14f + 0.2f * lg, lerpf(0.3f, -3.9f, lg));
  int KnL = add(lerpf(-3.5f, -1.5f, lg), -0.15f, lerpf(0.2f, -2.0f, lg)), KnR = add(lerpf(-3.5f, -1.3f, lg), 0.15f, lerpf(0.2f, -1.9f, lg));
  // Wings.
  const int NSEC = 3;
  int Sh[2], Q1[2], El[2], Q2[2], Wr[2], Q3[2], L1[2], L2[2], L3[2], M1[2], M2[2], M3[2], Pb[2][7], Pn[2][6], Pt[2][6];
  int Sb[2][2][NSEC + 1], St[2][2][NSEC];
  int w0[2], w1[2]; // each wing's vertex range, for folding
  for (int w = 0; w < 2; w++) {
    float s = w ? 1.0f : -1.0f;
    w0[w] = nv;
    Sh[w] = add(0.5f, s * 0.55f, 0.62f);
    Q1[w] = add(-1.7f, s * 0.6f, -0.05f);
    El[w] = add(0.3f, s * 3.3f, 0.75f + b * 0.9f - bow * 0.2f);
    Q2[w] = add(-2.5f, s * 3.4f, 0.0f + b * 0.9f - bow * 0.2f);
    Wr[w] = add(0.6f, s * 5.7f * fw, 0.85f + b * 1.9f - bow * 0.9f);
    Q3[w] = add(-2.2f, s * 6.0f * fw, 0.05f + b * 1.9f - bow * 0.9f);
    // Across the chord: a whitish leading edge, ash coverts, slate behind.
    L1[w] = mixP(Sh[w], Q1[w], 0.16f); L2[w] = mixP(El[w], Q2[w], 0.16f); L3[w] = mixP(Wr[w], Q3[w], 0.16f);
    M1[w] = mixP(Sh[w], Q1[w], 0.5f); M2[w] = mixP(El[w], Q2[w], 0.5f); M3[w] = mixP(Wr[w], Q3[w], 0.5f);
    // The trailing edge of the secondaries: a row of rounded feather ends.
    for (int g = 0; g < 2; g++) {
      int a = g ? Q2[w] : Q1[w], c = g ? Q3[w] : Q2[w];
      for (int k = 0; k <= NSEC; k++) Sb[w][g][k] = mixP(a, c, k / (float)NSEC);
      for (int k = 0; k < NSEC; k++) {
        int m = mixP(a, c, (k + 0.5f) / NSEC);
        V[m][0] -= 0.45f;
        V[m][2] -= 0.05f;
        St[w][g][k] = m;
      }
    }
    // Six primaries: bases along the hand's trailing line, tips fanned from
    // pointing outward to pointing back, drooping at the ends.
    for (int k = 0; k <= 6; k++) {
      float t = k / 6.0f;
      Pb[w][k] = add(lerpf(0.6f, -2.2f, t), s * lerpf(5.7f, 6.0f, t) * fw, lerpf(0.85f, 0.05f, t) + b * 1.9f - bow * 0.9f);
    }
    // The primaries overlap at their bases and part toward the tips: the fingers.
    for (int k = 0; k < 6; k++) Pn[w][k] = mixP(Pb[w][k], Pb[w][k + 1], 0.9f);
    // A covert row over the feathers' bases closes the hand.
    for (int k = 0; k < 6; k++) {
      float a = lerpf(0.15f, 1.0f, k / 5.0f), len = lerpf(2.7f, 1.8f, k / 5.0f);
      float bx = V[Pb[w][k]][0], by = V[Pb[w][k]][1];
      Pt[w][k] = add(bx - sinf(a) * len, by + s * cosf(a) * len * fw,
                     V[Pb[w][k]][2] + b * 0.9f * (1 - k * 0.12f) - 0.2f - bow * 0.8f * (1 - k * 0.1f));
    }
    w1[w] = nv;
  }
  // Folding: each wing point swings back along the body.
  if (P.fold > 0) {
    for (int w = 0; w < 2; w++) {
      float s = w ? 1.0f : -1.0f;
      for (int i = w0[w]; i < w1[w]; i++) {
        float d = fabsf(V[i][1]);
        float fx = 0.5f - d * 0.6f + (V[i][0] - 0.5f) * 0.18f, fy = s * (0.6f + d * 0.03f), fz = 0.7f + (V[i][2] - 0.6f) * 0.1f;
        V[i][0] = lerpf(V[i][0], fx, P.fold); V[i][1] = lerpf(V[i][1], fy, P.fold); V[i][2] = lerpf(V[i][2], fz, P.fold);
      }
    }
  }
  // To the world (and, for the reflection, mirrored in the water).
  float sx[160], sy[160], sz[160], wx[160], wy[160], wz[160];
  float cbk = cosf(bank), sbk = sinf(bank), cp = cosf(pitch), spt = sinf(pitch), cyw = cosf(yaw), syw = sinf(yaw);
  auto toWorld = [&](float x, float y, float z, float &ox, float &oy, float &oz) {
    float y1 = y * cbk - z * sbk, z1 = y * sbk + z * cbk;
    float x2 = x * cp - z1 * spt, z2 = x * spt + z1 * cp;
    ox = x2 * cyw - y1 * syw; oy = x2 * syw + y1 * cyw; oz = z2;
  };
  float ux, uy, uz; // the heron's up, in the world
  toWorld(0, 0, 1, ux, uy, uz);
  if (mirror) uz = -uz;
  for (int i = 0; i < nv; i++) {
    float ox, oy, oz;
    toWorld(V[i][0] * S, V[i][1] * S, V[i][2] * S, ox, oy, oz);
    wx[i] = cx + ox; wy[i] = cy + oy; wz[i] = cz + oz;
    if (mirror) wz[i] = 2 * SEA - wz[i];
    if (!project(wx[i], wy[i], wz[i], sx[i], sy[i], sz[i])) return;
  }
  if (!mirror)
    for (int w = 0; w < 2; w++) { int t = Pt[w][0]; s_tip[w][0] = wx[t]; s_tip[w][1] = wy[t]; s_tip[w][2] = wz[t]; }
  // Colours: top side, under side.
  enum : uint8_t { K_LEAD, K_COV, K_SEC, K_PRI, K_BACK, K_BELLY, K_NECK, K_NECKS, K_CROWN, K_BILL, K_TAIL, K_N };
  static const uint32_t TOPC[K_N] = {0xe2e6ec, 0xa6afbd, 0x5c6576, 0x3a404c, 0x96a0ae, 0xe4e6e8, 0xf2f2f0, 0xd4d7dc, 0x15171c, 0xe8b030, 0x8a94a2};
  static const uint32_t BOTC[K_N] = {0xe8ecf0, 0xc8ced8, 0x8b94a3, 0x3c414c, 0xb4bcc6, 0xe4e6e8, 0xf2f2f0, 0xd4d7dc, 0x15171c, 0xe8b030, 0xa8b0bc};
  smoothOps(!mirror);
  // Legs first: they trail behind and below everything else.
  uint16_t leg = rgb(0x8a6c3c);
  for (int k = 0; k < 2; k++) {
    int h = k ? HipR : HipL, kn = k ? KnR : KnL, f = k ? FtR : FtL;
    float w = clampf(0.55f * SCALE / sz[h] / 6, 0.35f, 1.0f);
    line(sx[h], sy[h], sx[kn], sy[kn], w * 1.2f, leg, alpha);
    line(sx[kn], sy[kn], sx[f], sy[f], w, leg, alpha);
    // Toes.
    float dx = sx[f] - sx[kn], dy = sy[f] - sy[kn];
    for (int t = -1; t <= 1; t++)
      line(sx[f], sy[f], sx[f] + dx * 0.12f + t * dy * 0.06f, sy[f] + dy * 0.12f - t * dx * 0.06f, w * 0.7f, leg, alpha);
  }
  // Triangles, and quads where a band of the wing is one flat strip (one
  // shape to fill instead of two: the full-size replay costs by the row).
  struct T { uint8_t a, b, c, q, k; float d; };
  static T tri[160];
  int nt = 0;
  auto tr = [&](int a, int b2, int c, uint8_t k) { tri[nt++] = {(uint8_t)a, (uint8_t)b2, (uint8_t)c, 255, k, 0}; };
  auto qd = [&](int a, int b2, int c, int d, uint8_t k) { tri[nt++] = {(uint8_t)a, (uint8_t)b2, (uint8_t)c, (uint8_t)d, k, 0}; };
  for (int w = 0; w < 2; w++) {
    qd(Sh[w], El[w], L2[w], L1[w], K_LEAD);   // inner wing: leading edge,
    qd(L1[w], L2[w], M2[w], M1[w], K_COV);    // coverts,
    qd(M1[w], M2[w], Q2[w], Q1[w], K_SEC);    // secondaries
    qd(El[w], Wr[w], L3[w], L2[w], K_LEAD);   // outer wing likewise
    qd(L2[w], L3[w], M3[w], M2[w], K_COV);
    qd(M2[w], M3[w], Q3[w], Q2[w], K_SEC);
    for (int g = 0; g < 2; g++)
      for (int k = 0; k < NSEC; k++) tr(Sb[w][g][k], Sb[w][g][k + 1], St[w][g][k], K_SEC);
    for (int k = 0; k < 6; k++) tr(Pb[w][k], Pn[w][k], Pt[w][k], K_PRI);
  }
  tr(C, Tp, SL, K_BACK); tr(C, Tp, SR, K_BACK); tr(Tp, Rp, SL, K_BACK); tr(Tp, Rp, SR, K_BACK);
  tr(C, Bl, SL, K_BELLY); tr(C, Bl, SR, K_BELLY); tr(Bl, Rp, SL, K_BELLY); tr(Bl, Rp, SR, K_BELLY);
  tr(Rp, TL, TC, K_TAIL); tr(Rp, TR, TC, K_TAIL);
  tr(C, N1, NL, K_NECKS); tr(C, N1, NR, K_NECKS); tr(N1, N2, NL, K_NECK); tr(N1, N2, NR, K_NECK);
  tr(N2, Hd, NL, K_NECK); tr(N2, Hd, NR, K_NECK);
  tr(Hd, HT, HL, K_NECK); tr(Hd, HT, HR, K_NECK);
  tr(HT, HL, PL, K_CROWN); tr(HT, HR, PL, K_CROWN);                    // the stripe running into the plume
  tr(HL, BT, BU, K_BILL); tr(HR, BT, BU, K_BILL); tr(HL, BT, Hd, K_BILL); tr(HR, BT, Hd, K_BILL);
  for (int i = 0; i < nt; i++)
    tri[i].d = tri[i].q != 255 ? (sz[tri[i].a] + sz[tri[i].b] + sz[tri[i].c] + sz[tri[i].q]) * 0.75f : sz[tri[i].a] + sz[tri[i].b] + sz[tri[i].c];
  for (int i = 1; i < nt; i++) // far to near
    for (int j = i; j > 0 && tri[j].d > tri[j - 1].d; j--) { T k = tri[j]; tri[j] = tri[j - 1]; tri[j - 1] = k; }
  // Shade each triangle once.
  static uint16_t col[160];
  for (int i = 0; i < nt; i++) {
    const T &t = tri[i];
    float ax = wx[t.b] - wx[t.a], ay = wy[t.b] - wy[t.a], az = wz[t.b] - wz[t.a];
    float bx = wx[t.c] - wx[t.a], by = wy[t.c] - wy[t.a], bz = wz[t.c] - wz[t.a];
    float nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx, nl = sqrtf(nx * nx + ny * ny + nz * nz) + 1e-6f;
    nx /= nl; ny /= nl; nz /= nl;
    // Which side faces the camera: the normal turned to the heron's up,
    // against the way to the camera.
    if (nx * ux + ny * uy + nz * uz < 0) { nx = -nx; ny = -ny; nz = -nz; }
    float mx = (wx[t.a] + wx[t.b] + wx[t.c]) / 3, my = (wy[t.a] + wy[t.b] + wy[t.c]) / 3, mz = (wz[t.a] + wz[t.b] + wz[t.c]) / 3;
    bool top = nx * (s_cam.x - mx) + ny * (s_cam.y - my) + nz * (s_cam.h - mz) >= 0;
    if (nz < 0) { nx = -nx; ny = -ny; nz = -nz; }
    uint16_t c = litColor(top ? TOPC[t.k] : BOTC[t.k], nx, ny, nz, 0);
    if (mirror) c = blend(c, rgb(W->haze), 70);
    col[i] = c;
  }
  // One pass with smooth edges; each triangle grown by a fraction of a
  // pixel from its middle so neighbours overlap and no seams show. (The
  // reflection is soft already: hard edges.)
  smoothOps(!mirror);
  for (int i = 0; i < nt; i++) {
    const T &t = tri[i];
    const int nv4 = t.q != 255 ? 4 : 3;
    float p[8] = {sx[t.a], sy[t.a], sx[t.b], sy[t.b], sx[t.c], sy[t.c], 0, 0};
    if (nv4 == 4) { p[6] = sx[t.q]; p[7] = sy[t.q]; }
    if (!mirror) {
      float mx = 0, my = 0;
      for (int v = 0; v < nv4; v++) { mx += p[v * 2]; my += p[v * 2 + 1]; }
      mx /= nv4; my /= nv4;
      for (int v = 0; v < nv4; v++) {
        float dx = p[v * 2] - mx, dy = p[v * 2 + 1] - my, d = sqrtf(dx * dx + dy * dy);
        if (d > 1e-3f) { float g = 0.3f / d; p[v * 2] += dx * g; p[v * 2 + 1] += dy * g; }
      }
    }
    poly(p, nv4, col[i], alpha);
  }
  smoothOps(true);
  if (!mirror) {
    // The plume (smooth); after her, things go back to hard edges.
    line(sx[HT], sy[HT], sx[PL], sy[PL], 0.35f, rgb(0x15171c), 200);
  }
  smoothOps(false);
}

// --- the heron and the water -------------------------------------------------------------
//
// Water is no longer the end of a flight. Low over it the heron glides and
// her reflection follows her; skimming it (a few units up) feeds a little
// wind back and leaves a wake of rings; a wingtip or a dip that touches it
// throws up a splash and costs some wind. Only when the wind is gone does
// she come down on it - gliding in, legs down, wings up, and standing in the
// shallows. Each flight starts the same way in reverse: a take-off from the
// water in a burst of spray, legs trailing as she climbs.

static inline bool waterAt(float x, float y) { return heightAt((int)x, (int)y) <= SEA; }

struct Ripple { float x, y, t, life, size; };
static const int NRP = 24;
static Ripple s_rip[NRP];
static int s_ripNext = 0;
struct Drop { float x, y, z, vx, vy, vz, t; };
static const int NDROP = 48;
static Drop s_drop[NDROP];
static int s_dropNext = 0;

static void addRipple(float x, float y, float size, float life = 1.6f) {
  if (!waterAt(x, y)) return;
  s_rip[s_ripNext] = {x, y, 0, life, size};
  s_ripNext = (s_ripNext + 1) % NRP;
}
static void splash(float x, float y, int n, float power) {
  if (!waterAt(x, y)) return;
  for (int i = 0; i < n; i++) {
    float a = frand() * 2 * PI_F, r = frange(0.3f, 1) * power;
    s_drop[s_dropNext] = {x, y, (float)SEA + 0.2f, cosf(a) * r * 3, sinf(a) * r * 3, frange(6, 13) * power, 0};
    s_dropNext = (s_dropNext + 1) % NDROP;
  }
  addRipple(x, y, 1.2f * power, 1.8f);
}
static void resetWater() {
  for (Ripple &r : s_rip) r.life = 0;
  for (Drop &d : s_drop) d.t = 9;
}
static void updateWater(float dt) {
  for (Ripple &r : s_rip) if (r.t < r.life) r.t += dt;
  for (Drop &d : s_drop) {
    if (d.t > 2) continue;
    d.t += dt;
    d.x += d.vx * dt; d.y += d.vy * dt; d.z += d.vz * dt;
    d.vz -= 30 * dt;
    if (d.z < SEA) d.t = 9; // back in the water
  }
}
// Rings on the water: circles on its plane, widening and fading.
static void drawRipples() {
  uint16_t lite = rgb(mixHex(W->haze, 0xffffff, 0.6f)), dark = rgb(mixHex(W->haze, 0x000000, 0.55f));
  for (const Ripple &r : s_rip) {
    if (r.t >= r.life || r.life <= 0) continue;
    float f = r.t / r.life, rad = r.size * (0.6f + 5.0f * sqrtf(f));
    uint8_t a = (uint8_t)(210 * (1 - f) * (1 - f));
    if (a < 6) continue;
    const int SEG = 20;
    float px = 0, py = 0;
    bool ok = false;
    for (int k = 0; k <= SEG; k++) {
      float ang = k * 2 * PI_F / SEG, x, y, z;
      if (!project(r.x + cosf(ang) * rad, r.y + sinf(ang) * rad, SEA, x, y, z)) { ok = false; continue; }
      if (ok && visibleAt(x, y, z)) {
        line(px, py, x, y, 0.5f, lite, a);
        line(px, py + 0.7f, x, y + 0.7f, 0.4f, dark, a / 2);
      }
      px = x; py = y; ok = true;
    }
  }
}
static void drawDrops() {
  uint16_t c = rgb(0xf4f8ff);
  for (const Drop &d : s_drop) {
    if (d.t > 2) continue;
    float x, y, z;
    if (!project(d.x, d.y, d.z, x, y, z) || !visibleAt(x, y, z)) continue;
    float r = clampf(0.5f * SCALE / z / 4, 0.25f, 1.2f);
    circle(x, y, r, c, (uint8_t)(220 * clampf(1 - d.t, 0.2f, 1)));
  }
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
  s_glide = s_fold = s_neck = s_stand = 0; s_legs = 0; s_takeoff = 0; s_landWater = false; s_skimNoted = false;
  resetWater();
  if (bestH <= SEA + 0.5f) {
    // Standing in the water: she takes off the way the land is most open.
    float bestA = s_yaw, bestTop = 1e9f;
    for (int k = 0; k < 16; k++) {
      float a = k * 2 * PI_F / 16, top = 0;
      for (float d = 10; d <= 170; d += 16) top = fmaxf(top, groundAt(bx + cosf(a) * d, by + sinf(a) * d) - d * 0.35f);
      for (float d = 8; d <= CAMB + 8; d += 8) top = fmaxf(top, groundAt(bx - cosf(a) * d, by - sinf(a) * d) - CAMU + 2);
      if (top < bestTop) { bestTop = top; bestA = a; }
    }
    s_yaw = bestA;
    if (bestTop <= SEA + 4) { // room to climb that way: from the water
      s_alt = SEA + 3.2f;
      s_takeoff = 1.6f;
      s_legs = 1;
      splash(s_x, s_y, 14, 1.0f);
    }
  }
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
  s_cam = {s_x - cosf(s_yaw) * CAMB, s_y - sinf(s_yaw) * CAMB, s_alt + CAMU, s_yaw, 0, FH * CAMH};
  s_cam.h = fmaxf(s_cam.h, groundAt(s_cam.x, s_cam.y) + 3);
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
#ifdef PC_SIM
  if (s_simLow && clear <= SEA + 0.5f) want = SEA + 4;
#endif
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
  if (s_takeoff > 0) { s_takeoff -= dt; up = true; down = false; }
  float vzT = up ? 24 : down ? -28 : 0;
  if (s_wind <= 0 && vzT > -9) vzT = -9; // no wind: she can only glide down
  s_vz += (vzT - s_vz) * fminf(1, dt * 3);
  s_alt = fminf(s_alt + s_vz * dt, 245);
  bool overWater = waterAt(s_x, s_y);
  float aboveWater = s_alt - SEA;
  bool skim = overWater && aboveWater < 8;
  // She beats her wings to climb and to hold height, and glides - wings
  // out and bowed - coming down, skimming the water, or out of wind.
  float glideT = s_takeoff <= 0 && (s_wind <= 0 || (!up && (s_vz < -3 || skim))) ? 1 : 0;
  s_glide += (glideT - s_glide) * fminf(1, dt * 3);
  s_flap += dt * (up ? 6.5f : 3.4f) * (1 - 0.85f * s_glide);
  s_legs += ((s_takeoff > 0.6f ? 1.0f : 0.0f) - s_legs) * fminf(1, dt * 2.5f);
  float pace = s_takeoff > 0 ? 1 - 0.45f * s_takeoff / 1.6f : 1; // slow off the water
  float px = s_x, py = s_y;
  s_x += cosf(s_yaw) * s_speed * pace * dt;
  s_y += sinf(s_yaw) * s_speed * pace * dt;
  // The water round her: spray as she takes off, a wake as she skims, a
  // ring wherever a wingtip touches.
  s_wakeT -= dt; s_tipT -= dt;
  if (overWater && aboveWater < 9 && s_wakeT <= 0) {
    if (s_takeoff > 0) {
      splash(s_x, s_y, 6, 0.8f);
      for (int w = 0; w < 2; w++) addRipple(s_tip[w][0], s_tip[w][1], 0.9f);
      s_wakeT = 0.16f;
    } else {
      addRipple(s_x - cosf(s_yaw) * 4, s_y - sinf(s_yaw) * 4, 0.7f + 0.08f * (9 - aboveWater), 1.4f);
      s_wakeT = 0.14f;
    }
  }
  for (int w = 0; w < 2; w++)
    if (s_tipT <= 0 && s_tip[w][2] < SEA + 0.3f && waterAt(s_tip[w][0], s_tip[w][1])) {
      splash(s_tip[w][0], s_tip[w][1], 4, 0.45f);
      s_tipT = 0.25f;
    }
  // Skimming: the air pressed between wing and water carries her, and a
  // little wind comes back.
  if (control && s_mode == Mode::Play && skim && aboveWater > 1.2f && s_takeoff <= 0 && s_wind > 0) {
    s_wind = fminf(1, s_wind + dt * 0.03f);
    if (!s_skimNoted) { s_skimNoted = true; note("Skimming the water"); }
  }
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
    if (s_alt < g + 1.2f) {
      if (g > SEA + 0.5f) crash("She brushed the land.");
      else if (s_wind <= 0) { s_landWater = true; splash(s_x, s_y, 16, 1.1f); crash("She came down on the water."); }
      else { // a dip: spray, a jolt, wet wings
        splash(s_x, s_y, 14, 1.0f);
        s_alt = g + 1.3f;
        s_vz = 16;
        s_wind = fmaxf(0, s_wind - 0.1f);
        s_speed *= 0.93f;
        s_shake = 0.2f;
        RunAudio::fx(RunAudio::Bonk);
        note("Splash! Wet wings");
      }
    }
  }
}

// Coming down on the water: she slows, drops her legs, raises her wings to
// brake, stands in the shallows, folds her wings and lifts her head.
static void landStep(float dt) {
  float t = s_modeT;
  s_speed *= expf(-dt * 2.2f);
  s_x += cosf(s_yaw) * s_speed * dt;
  s_y += sinf(s_yaw) * s_speed * dt;
  s_alt += (SEA + 3.0f - s_alt) * fminf(1, dt * 3);
  s_vz = 0;
  s_bank *= expf(-dt * 4);
  s_legs += (1 - s_legs) * fminf(1, dt * 5);
  s_glide += (0 - s_glide) * fminf(1, dt * 4);
  if (t < 0.9f) s_flap += (PI_F * 0.5f + 2 * PI_F * floorf(s_flap / (2 * PI_F)) - s_flap) * fminf(1, dt * 6); // wings up
  s_fold += ((t > 0.7f ? 1.0f : 0.0f) - s_fold) * fminf(1, dt * 2.5f);
  s_neck += ((t > 0.9f ? 1.0f : 0.0f) - s_neck) * fminf(1, dt * 2);
  s_stand += (1 - s_stand) * fminf(1, dt * 2.5f);
  float cy = s_yaw + 1.1f * fminf(1, t / 2.5f), k = fminf(1, dt * 1.5f);
  s_cam.yaw += wrapAng(cy - s_cam.yaw) * k;
  s_cam.x += (s_x - cosf(s_cam.yaw) * 19 - s_cam.x) * k;
  s_cam.y += (s_y - sinf(s_cam.yaw) * 19 - s_cam.y) * k;
  s_cam.h += (fmaxf(s_alt + 4, groundAt(s_cam.x, s_cam.y) + 3) - s_cam.h) * k;
  s_cam.roll *= expf(-dt * 3);
  s_cam.horizon += (FH * 0.36f - s_cam.horizon) * k;
  s_wakeT -= dt;
  if (s_wakeT <= 0) { addRipple(s_x + frange(-1, 1), s_y + frange(-1, 1), 0.8f, 2.2f); s_wakeT = t < 1 ? 0.12f : 0.7f; }
}

static void updateCamera(float dt) {
  float k = fminf(1, dt * 3.2f);
  s_cam.yaw = s_cam.yaw + wrapAng(s_yaw - s_cam.yaw) * k;
  float tx = s_x - cosf(s_cam.yaw) * CAMB, ty = s_y - sinf(s_cam.yaw) * CAMB;
  s_cam.x += (tx - s_cam.x) * fminf(1, dt * 6);
  s_cam.y += (ty - s_cam.y) * fminf(1, dt * 6);
  float th = fmaxf(s_alt + CAMU, groundAt(s_cam.x, s_cam.y) + 3);
  s_cam.h += (th - s_cam.h) * fminf(1, dt * 5);
  s_cam.roll += (-s_bank * 0.45f - s_cam.roll) * fminf(1, dt * 4);
  s_cam.horizon += (FH * CAMH + s_vz * 0.35f - s_cam.horizon) * fminf(1, dt * 3);
  updateMotes(dt);
  updateFlocks(dt);
}

// ---------------------------------------------------------------------------
// Drawing a frame
// ---------------------------------------------------------------------------

static uint32_t s_usTerrain = 0, s_usThings = 0, s_usPresent = 0;
static uint16_t *s_buf[2] = {nullptr, nullptr};
static int s_cur = 0;

static const int SW = HalfRes::W, SH = HalfRes::H;
static uint32_t s_usStrips = 0;
static uint32_t s_usRender = 0, s_usUpd = 0; // render() per frame, summed (the rest of frame() is the game's update)
static uint32_t s_usPart[4]; // sky, terrain, reflections, grade (us, summed)

static inline uint32_t sp565(uint32_t c) { return (c | (c << 16)) & 0x07E0F81F; }
static inline uint16_t unsp(uint32_t s) { s &= 0x07E0F81F; return (uint16_t)(s | (s >> 16)); }
// Rough brightness, for telling edges: 0..~250.
static inline int luma565(uint32_t c) { return ((c >> 11) << 1) + ((c >> 5) & 63) * 2 + (c & 31); }

// --- haze and colour grading ---------------------------------------------------------------
//
// One pass over the half-size land before it is enlarged:
// 1. A grade, per time of day: a gentle S-curve on each channel (deeper
//    shadows, brighter lights, a little more colour) and the darkest tones
//    lifted toward the hour's own tint - cool at midday and night, rose at
//    dawn, amber at dusk. Three small tables, made with the world.
// 2. Haze by distance: far land fades toward the air's colour, and toward
//    the sun's colour in the columns near the sun (light scattered in the
//    air), so ranges stack up in layers of paler blue and gold.
static uint8_t s_gR[32], s_gG[64], s_gB[32];
static uint8_t s_hazeA[256];   // haze weight (0..32) by depth byte
static uint8_t s_sunA[FW];     // how much of the haze is sunlight, per column (0..32)

static void makeGrade() {
  struct G { float contrast, lift; uint32_t tint; };
  static const G GR[4] = {{0.22f, 0.05f, 0x2a3a58}, {0.18f, 0.08f, 0x5a3456}, {0.28f, 0.08f, 0x5a3018}, {0.14f, 0.07f, 0x142456}};
  const G &g = GR[s_tod & 3];
  float tr, tg, tb;
  unhex(g.tint, tr, tg, tb);
  auto curve = [&](float c, float tint) {
    float s = c * c * (3 - 2 * c);             // S-curve
    c = lerpf(c, s, g.contrast);
    float lift = g.lift * (1 - c) * (1 - c);   // only the darks
    return clampf(c * (1 - lift) + tint / 255 * lift, 0, 1);
  };
  for (int i = 0; i < 32; i++) {
    s_gR[i] = (uint8_t)(curve(i / 31.0f, tr) * 31 + 0.5f);
    s_gB[i] = (uint8_t)(curve(i / 31.0f, tb) * 31 + 0.5f);
  }
  for (int i = 0; i < 64; i++) s_gG[i] = (uint8_t)(curve(i / 63.0f, tg) * 63 + 0.5f);
  const float far = s_tod == T_NIGHT ? 7 : 11;
  for (int d = 0; d < 256; d++) {
    float f = clampf(d / 252.0f, 0, 1);
    s_hazeA[d] = d >= 254 ? 0 : (uint8_t)(far * f * f + 0.5f);
  }
}

static void gradeSun() {
  // The sun's columns: a wide soft bump round the sun's place on screen.
  const bool sunUp = s_tod != T_NIGHT;
  for (int i = 0; i < FW; i++) {
    float dx = (i - s_sunX) / 70.0f;
    s_sunA[i] = sunUp ? (uint8_t)(32 * expf(-dx * dx) * (s_tod == T_DAY ? 0.5f : 1.0f)) : 0;
  }
}
// Grades rows [y0, y1) (gradeSun first).
static void gradeHaze(int y0, int y1) {
  const uint32_t hz = sp565(rgb(W->haze)), sn = sp565(rgb(mixHex(W->sun, W->haze, 0.3f)));
  for (int y = y0; y < y1; y++) {
    uint16_t *row = s_frame + y * FW;
    const uint8_t *dep = s_depth + y * FW;
    for (int i = 0; i < FW; i++) {
      uint32_t c = row[i];
      c = ((uint32_t)s_gR[c >> 11] << 11) | ((uint32_t)s_gG[(c >> 5) & 63] << 5) | s_gB[c & 31];
      uint32_t a = s_hazeA[dep[i]];
      if (a) {
        uint32_t s = s_sunA[i];
        uint32_t h = (hz * (32 - s) + sn * s) >> 5 & 0x07E0F81F; // the air's colour here
        c = unsp((sp565(c) * (32 - a) + h * a) >> 5);
      }
      row[i] = (uint16_t)c;
    }
  }
}

// The land, twice the size: linear between the frame's pixels across and
// down (each frame pixel stays where it was; the new pixels between are
// the average of their two or four neighbours). No stair-steps, slopes and
// skylines stay smooth, and an average of two RGB565 pixels is three
// operations: (a & b) + (((a ^ b) & 0xF7DE) >> 1).
static inline uint32_t avg565(uint32_t a, uint32_t b) { return (a & b) + (((a ^ b) & 0xF7DE) >> 1); }

// --- strips: the full-size screen, a few panel rows at a time ------------------------------
//
// The panel is portrait: each of its 456 rows is one screen column, 280
// pixels from top to bottom of the screen (bottom to top when the board is
// flipped). The screen is made in strips of STRIP_H panel rows on both
// cores, each taking the next strip from a shared counter: the land's
// column is enlarged straight into each row, the recorded picture is drawn
// over it turned a quarter round (the panel's way), and the strip is sent.
// Strips follow each other in the panel's own order, so the whole frame
// goes out through one window, each strip queued as soon as the last is
// out. Everything stays in fast memory; no full-size picture is kept.

static const int STRIP_H = 8, STRIPS = SW / STRIP_H, SLOTS = 4; // at most; s_nSlots are in use
static int s_nSlots = SLOTS;
static volatile bool s_stripsOn = false; // the second core is making the last frame's strips
static uint16_t *s_port[SLOTS] = {}; // strips, in the panel's order (and byte order, for DMA)
static int s_nextStrip = 0;
static volatile int s_sentStrips = 0; // strips wholly out: their slots are free
static volatile uint8_t s_ready[STRIPS];
static bool s_flip = false;           // this frame: the board is upside down
#ifndef PC_SIM
static Arduino_ESP32QSPI *s_bus = nullptr; // the DMA path, when the slots are DMA-capable
#endif

// Screen (full size, continuous) -> panel: a quarter turn.
static inline void toPanel(float X, float Y, float &px, float &py) {
  if (s_flip) { px = SH - Y; py = X; }
  else { px = Y; py = SW - X; }
}
// The screen columns [x0, x1) a strip of panel rows [r0, r0 + STRIP_H) shows.
static inline void stripCols(int r0, int &x0, int &x1) {
  if (s_flip) { x0 = r0; x1 = r0 + STRIP_H; }
  else { x0 = SW - r0 - STRIP_H; x1 = SW - r0; }
}

// One strip's land: each panel row is a screen column, enlarged from the
// frame (half columns averaged across, half rows averaged down).
__attribute__((optimize("O3"))) static void IRAM_ATTR upscaleStrip(uint16_t *out, int r0) {
  uint16_t col[FH + 1];
  for (int r = 0; r < STRIP_H; r++) {
    int py = r0 + r, X = s_flip ? py : SW - 1 - py;
    int sx = X >> 1;
    // s_back holds the frame column by column: each read runs straight on.
    const uint16_t *src = s_back + sx * FH;
    if ((X & 1) && sx + 1 < FW) { const uint16_t *s2 = src + FH; for (int sy = 0; sy < FH; sy++) col[sy] = (uint16_t)avg565(src[sy], s2[sy]); }
    else for (int sy = 0; sy < FH; sy++) col[sy] = src[sy];
    col[FH] = col[FH - 1];
    // Two screen pixels a store: the frame pixel and the one between it and
    // the next (rows are 4-byte aligned: 280 pixels).
    uint32_t *o = (uint32_t *)(out + r * SH);
    if (!s_flip) {
      for (int sy = 0; sy < FH; sy++) { uint32_t a = col[sy]; o[sy] = a | (avg565(a, col[sy + 1]) << 16); }
    } else {
      for (int sy = 0; sy < FH; sy++) { uint32_t a = col[sy]; o[FH - 1 - sy] = avg565(a, col[sy + 1]) | (a << 16); }
    }
  }
}

// A glyph pixel (a px square at screen x, y) into the strip, turned.
static void glyphStrip(uint16_t *buf, int r0, int lx, int ly, unsigned char ch, int px, uint16_t col) {
  for (int cx = 0; cx < 5; cx++) {
    uint8_t bits = font[ch * 5 + cx];
    for (int cy = 0; cy < 8; cy++, bits >>= 1) {
      if (!(bits & 1)) continue;
      int X0 = lx + cx * px, Y0 = ly + cy * px;
      // Panel rows [ra, rb), columns [ca, cb) of this square.
      int ra, rb, ca, cb;
      if (s_flip) { ra = X0; rb = X0 + px; ca = SH - Y0 - px; cb = SH - Y0; }
      else { ra = SW - X0 - px; rb = SW - X0; ca = Y0; cb = Y0 + px; }
      if (ra < r0) ra = r0;
      if (rb > r0 + STRIP_H) rb = r0 + STRIP_H;
      if (ca < 0) ca = 0;
      if (cb > SH) cb = SH;
      for (int r = ra; r < rb; r++) {
        uint16_t *row = buf + (r - r0) * SH;
        for (int c = ca; c < cb; c++) row[c] = col;
      }
    }
  }
}

// A convex polygon with smooth edges into a strip (panel coordinates,
// opaque): Raster's smooth polygon, with each edge's slope found once and
// the edge pixels blended in integers.
static inline uint16_t blend32(uint32_t d, uint32_t c, uint32_t t) { // t: 0..32
  return unsp((sp565(d) * (32 - t) + sp565(c) * t) >> 5);
}
// floor and ceil without the library call (exact for the values met here).
static inline int ifloorF(float x) { int i = (int)x; return i - (x < (float)i); }
static inline int iceilF(float x) { int i = (int)x; return i + (x > (float)i); }
static void IRAM_ATTR rampRow(uint16_t *p, float l0, float l1, float q0, float q1, uint16_t c, float a) {
  if (l1 - l0 < 1) { float m = (l0 + l1) * 0.5f; l0 = m - 0.5f; l1 = m + 0.5f; }
  if (q1 - q0 < 1) { float m = (q0 + q1) * 0.5f; q0 = m - 0.5f; q1 = m + 0.5f; }
  if (q1 < -1 || l0 > SH + 1) return;
  int x0 = ifloorF(l0), x1 = iceilF(q1);
  if (x0 < 0) x0 = 0;
  if (x1 > SH) x1 = SH;
  if (x1 <= x0) return;
  int m0 = iceilF(l1 - 0.5f), m1 = ifloorF(q0 - 0.5f) + 1;
  if (m1 <= m0) m0 = m1 = x1;
  if (m0 < x0) m0 = x0;
  if (m0 > x1) m0 = x1;
  if (m1 < m0) m1 = m0;
  if (m1 > x1) m1 = x1;
  const float il = a * 32 / (l1 - l0), ir = a * 32 / (q1 - q0); // coverage x alpha, in 1/32
  for (int x = x0; x < m0; x++) {
    float xc = x + 0.5f, cl = (xc - l0) * il, cr = (q1 - xc) * ir, cv = cl < cr ? cl : cr;
    int t = (int)(cv + 0.5f);
    if (t >= 32) p[x] = c; else if (t > 0) p[x] = blend32(p[x], c, (uint32_t)t);
  }
  int ai = (int)(a * 32 + 0.5f);
  if (ai >= 32) for (int x = m0; x < m1; x++) p[x] = c;
  else if (ai > 0) for (int x = m0; x < m1; x++) p[x] = blend32(p[x], c, (uint32_t)ai);
  for (int x = m1; x < x1; x++) {
    float xc = x + 0.5f, cl = (xc - l0) * il, cr = (q1 - xc) * ir, cv = cl < cr ? cl : cr;
    int t = (int)(cv + 0.5f);
    if (t >= 32) p[x] = c; else if (t > 0) p[x] = blend32(p[x], c, (uint32_t)t);
  }
}
static void IRAM_ATTR aaPolyStrip(uint16_t *buf, int r0, const float *xy, int n, uint16_t c) {
  float ymin = xy[1], ymax = xy[1];
  for (int i = 1; i < n; i++) { float y = xy[i * 2 + 1]; if (y < ymin) ymin = y; if (y > ymax) ymax = y; }
  int ra = ifloorF(ymin), rb = ifloorF(ymax);
  if (ra < r0) ra = r0;
  if (rb > r0 + STRIP_H - 1) rb = r0 + STRIP_H - 1;
  if (ra > rb) return;
  // Each sloping edge: its top, bottom, x at the top, and dx/dy.
  float elo[16], ehi[16], ex[16], es[16];
  int ne = 0;
  for (int i = 0; i < n; i++) {
    int j = i + 1 < n ? i + 1 : 0;
    float x0 = xy[i * 2], y0 = xy[i * 2 + 1], x1 = xy[j * 2], y1 = xy[j * 2 + 1];
    if (y0 == y1) continue;
    if (y0 > y1) { float t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; }
    elo[ne] = y0; ehi[ne] = y1; ex[ne] = x0; es[ne] = (x1 - x0) / (y1 - y0); ne++;
  }
  auto edges = [&](float y, float &l, float &r) {
    l = 1e9f; r = -1e9f;
    for (int e = 0; e < ne; e++)
      if (y >= elo[e] && y <= ehi[e]) { float x = ex[e] + (y - elo[e]) * es[e]; if (x < l) l = x; if (x > r) r = x; }
    return r >= l;
  };
  for (int yi = ra; yi <= rb; yi++) {
    float ya = yi > ymin ? (float)yi : ymin, yb = yi + 1 < ymax ? (float)(yi + 1) : ymax;
    float fy = yb - ya;
    if (fy <= 0.002f) continue;
    float la, rta, lb, rtb;
    if (!edges(ya + 0.001f, la, rta) || !edges(yb - 0.001f, lb, rtb)) continue;
    float l0 = la < lb ? la : lb, l1 = la < lb ? lb : la, q0 = rta < rtb ? rta : rtb, q1 = rta < rtb ? rtb : rta;
    for (int i = 0; i < n; i++) {
      float vy = xy[i * 2 + 1];
      if (vy > ya && vy < yb) { float vx = xy[i * 2]; if (vx < l0) l0 = vx; if (vx > q1) q1 = vx; }
    }
    if (l1 > q1) l1 = q1;
    if (q0 < l0) q0 = l0;
    rampRow(buf + (yi - r0) * SH, l0, l1, q0, q1, c, fy);
  }
}

static inline int coreNo();
static uint32_t s_kindCyc[8], s_kindN[7]; // main core: replay cycles by op kind (7: smooth polys)
// The recorded picture, turned onto the strip.
static void replayStrip(uint16_t *buf, int r0) {
  Raster::target(buf, SH, STRIP_H, r0);
  Raster::setScale(1);
  int sx0, sx1;
  stripCols(r0, sx0, sx1);
  const float turn = s_flip ? PI_F / 2 : -PI_F / 2;
  uint8_t sm = 2;
  for (int k = 0; k < s_rN; k++) {
    const Op &o = s_rOps[k];
    if (o.x1 < sx0 || o.x0 >= sx1) continue;
    const float *f = s_rF + o.at;
    if (o.kind != OP_TEXT && o.size != sm) { sm = o.size; Raster::smooth(sm); }
#ifndef PC_SIM
    uint32_t cc0 = xthal_get_ccount();
#endif
    switch (o.kind) {
      case OP_POLY: {
        float p[32];
        for (int i = 0; i < o.n; i++) toPanel(f[i * 2] * 2, f[i * 2 + 1] * 2, p[i * 2], p[i * 2 + 1]);
        if (o.size && o.a == 255) aaPolyStrip(buf, r0, p, o.n, o.c);
        else Raster::poly(p, o.n, o.c, o.a);
        break;
      }
      case OP_LINE: {
        float ax, ay, bx, by;
        toPanel(f[0] * 2, f[1] * 2, ax, ay); toPanel(f[2] * 2, f[3] * 2, bx, by);
        Raster::line(ax, ay, bx, by, f[4] * 2, o.c, o.a);
        break;
      }
      case OP_ELLIPSE: {
        float cx, cy;
        toPanel(f[0] * 2, f[1] * 2, cx, cy);
        Raster::ellipse(cx, cy, f[3] * 2, f[2] * 2, o.c, o.a);
        break;
      }
      case OP_ELLROT: {
        float cx, cy;
        toPanel(f[0] * 2, f[1] * 2, cx, cy);
        Raster::ellipseRot(cx, cy, f[2] * 2, f[3] * 2, f[4] + turn, o.c, o.a);
        break;
      }
      case OP_RECT:
      case OP_RRECT: {
        float ax, ay, bx, by;
        toPanel(f[0] * 2, f[1] * 2, ax, ay); toPanel((f[0] + f[2]) * 2, (f[1] + f[3]) * 2, bx, by);
        float x = fminf(ax, bx), y = fminf(ay, by), w = fabsf(bx - ax), h = fabsf(by - ay);
        if (o.kind == OP_RECT) Raster::rect(x, y, w, h, o.c, o.a);
        else Raster::roundRect(x, y, w, h, f[4] * 2, o.c, o.a);
        break;
      }
      case OP_TEXT: {
        const char *s = s_rC + o.str;
        int x = (int)f[0] * 2, y = (int)f[1] * 2, px = 2 * (int)f[2], cw = 6 * px;
        // Only the letters in this strip's columns (with the shadow's 2).
        int len = (int)strlen(s), i0 = (sx0 - x - 2) / cw - 1, i1 = (sx1 - x) / cw + 1;
        if (i0 < 0) i0 = 0;
        if (i1 > len) i1 = len;
        if (o.n) for (int i = i0; i < i1; i++) glyphStrip(buf, r0, x + 2 + i * cw, y + 2, (unsigned char)s[i], px, 0);
        for (int i = i0; i < i1; i++) glyphStrip(buf, r0, x + i * cw, y, (unsigned char)s[i], px, o.c);
        break;
      }
    }
#ifndef PC_SIM
    if (coreNo() == 1) { s_kindCyc[o.kind + (o.size && o.kind == OP_POLY ? 7 : 0)] += xthal_get_ccount() - cc0; s_kindN[o.kind]++; }
#endif
  }
  Raster::smooth(false);
}

static volatile uint32_t s_prof[2][4]; // per core: upscale, replay, byte swap, wait (us)
static uint32_t s_spin[4]; // main: sending us, idle loops; frame: wait for the second core us, soft us
static inline int coreNo() {
#ifndef PC_SIM
  return xPortGetCoreID() & 1;
#else
  return 0;
#endif
}

static void drawStrip(int k, uint16_t *port) {
  const int r0 = k * STRIP_H, cn = coreNo();
  uint32_t q0 = micros();
  upscaleStrip(port, r0);
  uint32_t q1 = micros();
  replayStrip(port, r0);
  uint32_t q2 = micros();
#ifndef PC_SIM
  if (s_bus) { // the panel's byte order, for DMA
    uint32_t *w = (uint32_t *)port;
    for (int i = 0; i < STRIP_H * SH / 2; i++) { uint32_t v = w[i]; w[i] = ((v & 0x00ff00ff) << 8) | ((v >> 8) & 0x00ff00ff); }
  }
#endif
  uint32_t q3 = micros();
  s_prof[cn][0] += q1 - q0; s_prof[cn][1] += q2 - q1; s_prof[cn][2] += q3 - q2;
}

// Strips queued to the bus, and how many of them are out. The driver sends
// queued strips from its interrupt, so this core never waits on the wire.
static int s_queued = 0, s_out = 0, s_lostQueue = 0;
static inline void collectSent() {
#ifndef PC_SIM
  if (s_bus) { s_out += s_bus->pixelsCollect(false); return; }
#endif
  s_out = s_queued;
}
static void sendStrip(int k) {
#ifndef PC_SIM
  if (s_bus) {
    // Queued, it goes out by itself; if the driver won't queue it, it goes
    // the waiting way (and counts as out at once).
    if (s_bus->pixelsQueueAsync(s_port[k % s_nSlots], STRIP_H * SH)) s_queued++;
    else { s_bus->pixelsQueue(s_port[k % s_nSlots], STRIP_H * SH); while (!s_bus->pixelsIdle()) {} s_queued++; s_out++; s_lostQueue++; }
    return;
  }
#endif
  s_panel->draw16bitRGBBitmap(0, k * STRIP_H, s_port[k % s_nSlots], SH, STRIP_H);
  s_queued++;
}

static inline int takeStrip() { return __atomic_fetch_add(&s_nextStrip, 1, __ATOMIC_ACQ_REL); }
static inline bool stripReady(int k) { return __atomic_load_n(&s_ready[k], __ATOMIC_ACQUIRE); }
static void drawTaken(int k) {
  drawStrip(k, s_port[k % s_nSlots]);
  __atomic_store_n(&s_ready[k], 1, __ATOMIC_RELEASE);
}

// On the second core: take strips until none are left.
static void stripJob(int, int) {
  for (;;) {
    int k = takeStrip();
    if (k >= STRIPS) break;
    uint32_t w0 = micros();
    while (k - SLOTS >= s_sentStrips) {} // its slot is still waiting to go out
    s_prof[0][3] += micros() - w0;
    drawTaken(k);
  }
}

#ifdef PC_SIM
bool g_opStats = false;
static void opStats() {
  int cnt[7] = {0};
  for (int k = 0; k < s_nOps; k++) cnt[s_ops[k].kind]++;
  const char *nm[7] = {"poly", "line", "ellipse", "ellrot", "rect", "rrect", "text"};
  for (int i = 0; i < 7; i++) printf("  %-8s n=%4d\n", nm[i], cnt[i]);
}
#endif

// On the second core: the whole screen from the last frame, strip by strip,
// each queued to the panel as soon as it is made (two at most in flight).
// Takes the next strip, if its slot is free, and draws it (on either core).
static bool takeFreeStrip(bool second) {
  int n = __atomic_load_n(&s_nextStrip, __ATOMIC_ACQUIRE);
  if (n >= STRIPS || n - s_nSlots >= __atomic_load_n(&s_sentStrips, __ATOMIC_ACQUIRE)) return false;
  if (!__atomic_compare_exchange_n(&s_nextStrip, &n, n + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
  (void)second;
  drawTaken(n);
  return true;
}
// The main core, its share of the land done: helps with the last frame's
// strips while the second core still has some to make.
static void stealStrips() {
  if (!__atomic_load_n(&s_stripsOn, __ATOMIC_ACQUIRE)) return;
  uint32_t t0 = micros();
  while (__atomic_load_n(&s_stripsOn, __ATOMIC_ACQUIRE) && __atomic_load_n(&s_nextStrip, __ATOMIC_ACQUIRE) < STRIPS) takeFreeStrip(false);
  s_spin[0] += micros() - t0;
  // Drawing strips moved this core's raster target: back to the frame.
  Raster::target(s_frame, FW, FH);
  Raster::setScale(1);
  Raster::smooth(false);
}

static void stripsAll(int, int) {
  uint32_t t0 = micros();
  s_flip = s_gfx->flipped();
#ifndef PC_SIM
  if (s_bus) {
    Arduino_TFT *tft = static_cast<Arduino_TFT *>(s_panel);
    tft->startWrite();
    tft->writeAddrWindow(0, 0, SH, SW);
    s_bus->pixelsBegin();
  }
#endif
  s_queued = s_out = 0;
  memset((void *)s_ready, 0, sizeof(s_ready));
  __atomic_store_n(&s_sentStrips, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&s_nextStrip, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&s_stripsOn, true, __ATOMIC_RELEASE);
  while (s_out < STRIPS) {
    collectSent();
    __atomic_store_n(&s_sentStrips, s_out, __ATOMIC_RELEASE); // those slots are free
    if (s_queued < STRIPS && s_queued - s_out < 2 && stripReady(s_queued)) { sendStrip(s_queued); continue; }
    if (takeFreeStrip(true)) continue;
  }
  __atomic_store_n(&s_stripsOn, false, __ATOMIC_RELEASE);
#ifndef PC_SIM
  if (s_bus) {
    s_bus->pixelsEnd();
    static_cast<Arduino_TFT *>(s_panel)->endWrite();
  }
#endif
  s_usPresent += micros() - t0;
}

static volatile bool s_copied = true; // the frame has been copied for the strips: free to draw over
static void copyAndStrips(int, int) {
  // Turned to columns (in 16 x 16 tiles, so each write fills whole cache lines).
  for (int ty = 0; ty < FH; ty += 16)
    for (int tx = 0; tx < FW; tx += 16) {
      const int ye = ty + 16 < FH ? ty + 16 : FH, xe = tx + 16 < FW ? tx + 16 : FW;
      for (int x = tx; x < xe; x++) {
        uint16_t *d = s_back + x * FH;
        const uint16_t *sp = s_frame + x;
        for (int y = ty; y < ye; y++) d[y] = sp[y * FW];
      }
    }
  __atomic_store_n(&s_copied, true, __ATOMIC_RELEASE);
  stripsAll(0, 0);
}

static void renderStrips() {
#ifdef PC_SIM
  if (g_opStats) { opStats(); g_opStats = false; }
#endif
  uint32_t t0 = micros();
  s_flip = s_gfx->flipped();
  bool both = true;
#ifdef PC_SIM
  both = false;
#endif
  memset((void *)s_ready, 0, sizeof(s_ready));
  s_sentStrips = 0;
  __atomic_store_n(&s_nextStrip, 0, __ATOMIC_RELEASE);
#ifndef PC_SIM
  if (s_bus) { // one window for the whole frame, filled strip by strip
    Arduino_TFT *tft = static_cast<Arduino_TFT *>(s_panel);
    tft->startWrite();
    tft->writeAddrWindow(0, 0, SH, SW);
    s_bus->pixelsBegin();
  }
#endif
  if (both) runAsync(stripJob);
  // This core queues each strip, in order, as soon as it is made (two at
  // most in flight), and between those makes strips itself.
  s_queued = s_out = 0;
  uint32_t lastOut = millis();
  int seen = 0;
  while (s_out < STRIPS) {
    if (s_out != seen) { seen = s_out; lastOut = millis(); }
    else if (millis() - lastOut > 300) { // the driver lost a strip: don't hang on it
      Serial.printf("Crane: strips stalled at %d of %d (queued %d)\n", s_out, STRIPS, s_queued);
      break;
    }
    uint32_t c0 = micros();
    collectSent();
    s_spin[1] += micros() - c0;
    s_sentStrips = s_out; // those slots are free
    if (s_queued < STRIPS && s_queued - s_out < 2 && stripReady(s_queued)) {
      uint32_t q = micros();
      sendStrip(s_queued);
      s_spin[0] += micros() - q;
      continue;
    }
    int n = __atomic_load_n(&s_nextStrip, __ATOMIC_ACQUIRE);
    if (n < STRIPS && n - SLOTS < s_sentStrips &&
        __atomic_compare_exchange_n(&s_nextStrip, &n, n + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      drawTaken(n);
      continue;
    }
  }
  if (both) waitAsync();
#ifndef PC_SIM
  if (s_bus) {
    s_bus->pixelsEnd();
    static_cast<Arduino_TFT *>(s_panel)->endWrite();
  }
#endif
  s_usPresent += micros() - t0;
}

// The second core mirrors the water, says so, and grades the top half; the
// main core grades the bottom half once the mirroring is done (gradeLower).
static volatile bool s_reflDone = false;
static void reflectGradeJob(int, int) {
  uint32_t a = micros();
  drawReflections();
  gradeSun();
  __atomic_store_n(&s_reflDone, true, __ATOMIC_RELEASE);
  uint32_t b = micros();
  gradeHaze(0, FH / 2);
  s_usPart[2] += b - a; s_usPart[3] += micros() - b;
}
static void gradeLower() {
  while (!__atomic_load_n(&s_reflDone, __ATOMIC_ACQUIRE)) {}
  gradeHaze(FH / 2, FH);
}

// The soft things, into the half-size land once it is mirrored and graded:
// smoke, the heron's shadow, the sun's glow, rings on the water, the glow of
// rings and lanterns, and her reflection.
static bool s_hudBar = false; // the HUD's translucent band, drawn soft
static void drawSoft() {
  if (s_hudBar) Raster::rect(0, 0, FW, 13, rgb(0x000000), 80); // the HUD's band: soft, and four times fewer pixels here
  s_hudBar = false;
  // Soft things stay in the half-size land: smoke and the heron's shadow.
  drawSmoke();
  float gz = groundAt(s_x, s_y), ssx, ssy, szc;
  // (Over water her reflection takes the shadow's place.)
  if (s_mode != Mode::Dying && gz > SEA + 0.5f && project(s_x, s_y, gz, ssx, ssy, szc)) {
    float r = 5.5f * SCALE / szc;
    float a = clampf(1 - (s_alt - gz) / 90, 0.15f, 0.6f);
    Raster::ellipse(ssx, ssy, r, r * 0.32f, rgb(0x000000), (uint8_t)(110 * a));
  }
  drawSunGlow();
  {
    // The water's rings and her reflection are soft things: into the land.
    float tumA = s_mode == Mode::Dying && !s_landWater ? s_modeT : 0;
    HeronPose rp;
    rp.flap = s_flap; rp.glide = s_glide; rp.fold = s_fold; rp.legs = s_legs; rp.neck = s_neck;
    float rz = s_alt - tumA * tumA * 8;
    drawRipples();
    s_softPart = true;
    if (s_mode != Mode::Ending)
      for (const Ring &g : s_ring) if (g.on) drawRing(g);
    for (const Lantern &l : s_lan) if (l.on) drawLantern(l);
    s_softPart = false;
    if (waterAt(s_x, s_y) && rz - SEA < 45 && tumA == 0)
      drawHeron(s_x, s_y, rz, s_yaw, s_bank, clampf(s_vz * 0.012f, -0.35f, 0.35f) + s_stand * 0.6f, rp, true,
                (uint8_t)(130 * (1 - (rz - SEA) / 45)));
  }
}

static uint32_t s_tl[4]; // main core: waiting for the copy, waiting to start the mirroring, the HUD/text, the hand-off (us, summed)
static void drawWorld() {
  uint32_t tw = micros();
  while (!__atomic_load_n(&s_copied, __ATOMIC_ACQUIRE)) {} // the last frame, copied for its strips
  uint32_t t0 = micros();
  s_tl[0] += t0 - tw;
  drawSky();
  uint32_t ta = micros();
  drawTerrain();
  fillEdgeCols();
  drawSkyOver();
  uint32_t tb = micros();
  // The second core mirrors the water and grades the land while this one
  // records everything drawn over it (which reads only the depths).
  s_reflDone = false;
  runAsync(reflectGradeJob);
  uint32_t t1 = micros();
  s_tl[1] += t1 - tb;
  s_usPart[0] += ta - t0; s_usPart[1] += tb - ta;
  // Everything else is recorded, to be drawn at full size over the
  // enlarged land strip by strip (see Strips).
  s_record = true;
  // Hard edges are already fine at full size and cost far less to replay;
  // only the heron gets smooth ones (drawHeron turns them on and off).
  smoothOps(false);
  for (const Boat &b : s_boat) if (b.on) drawBoat(b);
  drawFlocks();
  if (s_mode != Mode::Ending)
    for (const Ring &g : s_ring) if (g.on) drawRing(g);
  for (const Lantern &l : s_lan) if (l.on) drawLantern(l);
  drawMotes();
  bool flying = s_mode == Mode::Play || s_mode == Mode::Ending || s_mode == Mode::Clear;
  float trail = flying ? fminf(1, clampf((fabsf(s_bank) - 0.3f) * 2.2f, 0, 1) + 0.6f * clampf((-s_vz - 14) / 14, 0, 1)) : 0;
  drawTrails(trail);
  float tum = s_mode == Mode::Dying && !s_landWater ? s_modeT : 0;
  HeronPose hp;
  hp.flap = s_flap; hp.glide = s_glide; hp.fold = s_fold; hp.legs = s_legs; hp.neck = s_neck;
  float hz = s_alt - tum * tum * 8, hyaw = s_yaw + tum * 3, hbank = s_bank + tum * 5;
  float hpitch = clampf(s_vz * 0.012f, -0.35f, 0.35f) + tum * 2 + s_stand * 0.6f;
  drawHeron(s_x, s_y, hz, hyaw, hbank, hpitch, hp);
  drawDrops();
  pushTrail();
  drawFlare();
  static uint32_t lastUs = 0;
  uint32_t nowUs = micros();
  float dt = s_benchDet ? 1 / 30.0f : lastUs ? clampf((nowUs - lastUs) / 1e6f, 0, 0.1f) : 0.03f;
  lastUs = nowUs;
  float rush = s_mode == Mode::Play ? clampf((-s_vz - 10) / 18, 0, 1) * 0.8f + s_boost * 0.7f : 0;
  drawStreaks(rush, dt);
  if (s_flash > 0) rect(0, 0, FW, FH, rgb(s_flashCol), (uint8_t)(110 * s_flash));
  s_usTerrain += t1 - t0;
  s_usThings += micros() - t1;
}

static void drawHud() {
  char b[32];
  s_hudBar = true;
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
  target(s_frame, FW, FH);
  setScale(1);
  Raster::smooth(false);
  s_txtK = 1;
  s_record = false;
  listReset();
  s_frameNo++;
  Cam saved = s_cam;
  if (s_shake > 0) { // a jolt: a ring, a crash
    float k = s_shake * s_shake * 10;
    s_cam.horizon += frange(-k, k);
    s_cam.roll += frange(-k, k) * 0.01f;
  }
  drawWorld();
  s_cam = saved;
  uint32_t tx0 = micros();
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
        wrapC(FW / 2, y + 4, "LEFT/RIGHT turn, UP/DOWN climb and dive. Skim the water, never touch the land.", 34, rgb(0xc8d8f0));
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
  // The list is done; once the land is mirrored and graded, the soft things
  // go into it, then the screen is made and sent in strips.
  s_record = false;
  uint32_t w0 = micros();
  s_tl[2] += w0 - tx0;
  gradeLower();
  waitAsync();
  uint32_t w1 = micros();
  Raster::smooth(false);
  drawSoft();
  s_spin[2] += w1 - w0; s_spin[3] += micros() - w1;
  // Hand this frame to the second core: it enlarges the land and draws the
  // list strip by strip while this core goes on to the next frame.
  uint32_t th0 = micros();
  waitAsync(); // (the mirroring and grading: done)
  s_rOps = s_ops; s_rF = s_fpool; s_rC = s_cpool; s_rN = s_nOps;
  s_list ^= 1;
  s_ops = s_opsB[s_list]; s_fpool = s_fpoolB[s_list]; s_cpool = s_cpoolB[s_list];
  s_nOps = s_nF = s_nCh = 0;
  // The second core copies the frame, says so, and makes the strips; this
  // core goes on (the next frame's land waits only for the copy).
  __atomic_store_n(&s_copied, false, __ATOMIC_RELEASE);
#ifndef PC_SIM
  if (s_worker) startAsync(copyAndStrips);
  else copyAndStrips(0, 0);
#else
  copyAndStrips(0, 0);
#endif
  s_front = s_frame;
  s_tl[3] += micros() - th0;
}

static void buildWorld(int which, int tod) {
  waitAsync();
  uint32_t t0 = millis();
  makeWorld(which, tod);
  makeSkyTables();
  if (s_cloudCol) {
    float cr, cg, cb, sr, sg, sb;
    unhex(W->cloud, cr, cg, cb);
    unhex(mixHex(W->skyHorizon, W->shade, 0.35f), sr, sg, sb);
    for (int cy = 0; cy < CH; cy++)
      for (int cx = 0; cx < CW; cx++) {
        int a = s_clouds[cy * CW + cx], a2 = cy + 2 < CH ? s_clouds[(cy + 2) * CW + cx] : 0;
        float k = clampf(0.62f + (a - a2) / 140.0f, 0.15f, 1);
        s_cloudCol[cy * CW + cx] = rgb565(lerpf(sr, cr, k), lerpf(sg, cg, k), lerpf(sb, cb, k));
      }
  }
  makeGrade();
  makeZSteps();
  s_built = true;
  Serial.printf("Crane: %s (%s) made in %lu ms\n", W->name, TOD_NAME[tod], (unsigned long)(millis() - t0));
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

// Fast internal memory only if plenty is left for everything else.
static void *fastOnly(size_t n) {
#ifndef PC_SIM
  if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < n + 20 * 1024) return nullptr;
#endif
  return heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

static void freeStrips() {
  for (int k = 0; k < SLOTS; k++) { heap_caps_free(s_port[k]); s_port[k] = nullptr; }
  for (int k = 0; k < 2; k++) {
    heap_caps_free(s_opsB[k]); s_opsB[k] = nullptr;
    heap_caps_free(s_fpoolB[k]); s_fpoolB[k] = nullptr;
    heap_caps_free(s_cpoolB[k]); s_cpoolB[k] = nullptr;
  }
  s_ops = nullptr; s_fpool = nullptr; s_cpool = nullptr; s_rOps = nullptr; s_rN = 0;
  heap_caps_free(s_back); s_back = nullptr;
  heap_caps_free(s_zs); s_zs = nullptr; s_nzs = 0;
  heap_caps_free(s_hmax); s_hmax = nullptr;
#ifndef PC_SIM
  s_bus = nullptr;
#endif
}

bool enter(LandscapeGFX *gfx, Arduino_GFX *panel) {
  if (s_active) return true;
#ifndef PC_SIM
  // The second core's helper first, while fast memory is plentiful: its
  // stack holds the land's per-column arrays, and in PSRAM (where a late
  // stack can land) that core drew its half of the land half as fast.
  if (!s_worker) {
    s_go = xSemaphoreCreateBinary();
    s_done = xSemaphoreCreateBinary();
    if (xTaskCreatePinnedToCore(workerTask, "crane3d", 6144, nullptr, 2, &s_worker, 0) != pdPASS) s_worker = nullptr;
  }
  Serial.printf("Crane: helper task %s\n", s_worker ? "on the second core" : "missing (one core)");
#endif
  s_gfx = gfx;
  s_panel = panel;
  const size_t FB = (size_t)FW * FH * 2;
  s_buf[0] = (uint16_t *)heap_caps_malloc(FB, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!s_buf[0]) s_buf[0] = (uint16_t *)heap_caps_malloc(FB, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_depth = (uint8_t *)heap_caps_malloc((size_t)FW * FH, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!s_depth) s_depth = (uint8_t *)heap_caps_malloc((size_t)FW * FH, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_mem = (Mem *)heap_caps_calloc(1, sizeof(Mem), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!s_mem) s_mem = (Mem *)heap_caps_calloc(1, sizeof(Mem), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_map = (uint32_t *)heap_caps_malloc((size_t)N * N * 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_clouds = (uint8_t *)heap_caps_malloc(CW * CH, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_cloudCol = (uint16_t *)heap_caps_malloc(CW * CH * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); // (without it, the slow way)
  s_mip1 = (uint32_t *)heap_caps_malloc((size_t)N * N, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  // The second frame (sending one while drawing the other) and the far map
  // go in fast memory when there's room; without them it all still works.
#ifndef PC_SIM
  Serial.printf("Crane: internal free %u, largest block %u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
#endif
  // The strips (fast DMA memory when there is room) and the display list (PSRAM).
  s_buf[1] = nullptr;
  bool dma = true;
  s_nSlots = 0;
  for (int k = 0; k < SLOTS; k++) {
    s_port[k] = (uint16_t *)heap_caps_malloc(SH * STRIP_H * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_port[k]) break;
    s_nSlots++;
  }
  if (s_nSlots < 3) { // not enough fast memory: the slow way
    dma = false;
    for (int k = 0; k < SLOTS; k++) { heap_caps_free(s_port[k]); s_port[k] = nullptr; }
    for (int k = 0; k < 3; k++) s_port[k] = (uint16_t *)heap_caps_malloc(SH * STRIP_H * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_nSlots = 3;
  }
#ifndef PC_SIM
  s_bus = dma ? HalfRes::fastBus() : nullptr;
#endif
  for (int k = 0; k < 2; k++) {
    s_opsB[k] = (Op *)heap_caps_malloc(sizeof(Op) * MAXOPS, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_fpoolB[k] = (float *)heap_caps_malloc(sizeof(float) * MAXF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_cpoolB[k] = (char *)heap_caps_malloc(MAXCH, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  s_back = (uint16_t *)heap_caps_calloc(1, (size_t)FW * FH * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_list = 0;
  s_ops = s_opsB[0]; s_fpool = s_fpoolB[0]; s_cpool = s_cpoolB[0];
  s_rOps = s_opsB[1]; s_rF = s_fpoolB[1]; s_rC = s_cpoolB[1]; s_rN = 0;
  s_zs = (ZStep *)heap_caps_malloc(sizeof(ZStep) * 420, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_hmax = (uint8_t *)heap_caps_malloc(64 * 64, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); // (without it, no skipping)
  bool stripsOk = s_zs && s_opsB[0] && s_opsB[1] && s_fpoolB[0] && s_fpoolB[1] && s_cpoolB[0] && s_cpoolB[1] && s_back;
  for (int k = 0; k < s_nSlots; k++) stripsOk = stripsOk && s_port[k];
  if (!stripsOk) {
    freeStrips();
    heap_caps_free(s_buf[0]); s_buf[0] = nullptr; // so the check below gives up cleanly
  }
  bool mipFast = (s_mip2 = (uint32_t *)fastOnly((size_t)N * N / 4)) != nullptr;
  if (!s_mip2) s_mip2 = (uint32_t *)heap_caps_malloc((size_t)N * N / 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_buf[0] || !s_depth || !s_map || !s_clouds || !s_mip1 || !s_mip2 || !s_mem) {
    heap_caps_free(s_mem); s_mem = nullptr;
    heap_caps_free(s_mip1); s_mip1 = nullptr;
    heap_caps_free(s_mip2); s_mip2 = nullptr;
    heap_caps_free(s_buf[0]); heap_caps_free(s_buf[1]); s_buf[0] = s_buf[1] = nullptr;
    heap_caps_free(s_depth); s_depth = nullptr;
    heap_caps_free(s_map); s_map = nullptr;
    heap_caps_free(s_clouds); s_clouds = nullptr;
    Serial.println("Crane: not enough memory");
    return false;
  }
#ifndef PC_SIM
  Serial.printf("Crane: %d send slots %s, bus %s, far map %s\n", s_nSlots, dma ? "DMA" : "PSRAM (slow path)", s_bus ? "fast (queued DMA)" : "none (slow draw calls)",
                mipFast ? "in fast memory" : "in PSRAM");
#endif
#ifndef PC_SIM
  Serial.printf("Crane: after allocating, internal free %u, largest block %u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
#endif
  s_cur = 0;
  s_frame = s_buf[0];
  s_front = nullptr;
  s_prefs.begin("crane", false);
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
  s_benchDet = false;
  s_benchSeed = 0;
  setMode(Mode::Title);
  s_exit = false;
  RunAudio::start();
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
  heap_caps_free(s_buf[0]); heap_caps_free(s_buf[1]);
  s_buf[0] = s_buf[1] = nullptr;
  s_frame = s_front = nullptr;
  freeStrips();
  HalfRes::release();
  heap_caps_free(s_depth); s_depth = nullptr;
  heap_caps_free(s_map); s_map = nullptr;
  heap_caps_free(s_clouds); s_clouds = nullptr;
  heap_caps_free(s_cloudCol); s_cloudCol = nullptr;
  heap_caps_free(s_mip1); s_mip1 = nullptr;
  heap_caps_free(s_mip2); s_mip2 = nullptr;
  heap_caps_free(s_mem); s_mem = nullptr;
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
const uint16_t *frameBuffer() { return s_front ? s_front : s_frame; }

// Bench: first press, the pilot flies the world on show; each press after
// makes and flies the next world.
void benchAutopilot() {
  // First press: Maple Hollow at midday (the same land every time, to
  // compare builds); each press after: the next world.
  s_story = false;
  s_benchSeed = 0x5EED1234u; // the same land every time
  buildWorld(s_auto ? (s_world + 1) & 3 : 0, T_DAY);
  s_auto = true;
  // The same flight every time: a fixed seed and (in frame) a fixed step.
  s_benchDet = true;
  s_benchN = 0;
  s_rng = 0x2545F491u;
  s_t = 0; s_clock = 0; s_frameNo = 0; // the clock too: clouds, ripples and glints follow it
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
  uint32_t tf0 = micros();
  static uint32_t last = 0, perfAt = 0, frames = 0;
  uint32_t now = millis();
  float dt = last ? (now - last) / 1000.0f : 0.03f;
  last = now;
  if (dt > 0.1f) dt = 0.1f;
  if (s_benchDet) dt = 1 / 30.0f;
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
#ifdef PC_SIM
  if (s_frozen) {
  } else
#endif
  if (play || s_mode == Mode::Title || s_mode == Mode::Story || s_mode == Mode::Clear || s_mode == Mode::Ending) {
    s_clock += dt;
    updateFlight(dt, play);
    updateCamera(dt);
  } else if (s_mode == Mode::Dying && s_landWater) {
    landStep(dt);
    if (s_modeT > 2.6f) setMode(Mode::Over);
  } else if (s_mode == Mode::Dying && s_modeT > 1.6f) {
    setMode(Mode::Over);
  }
  if (s_mode == Mode::Over && s_landWater) landStep(dt);
  updateWater(dt);
  if (s_auto && s_mode == Mode::Over && s_modeT > 2) { newFlight(); setMode(Mode::Play); }
  uint32_t tr0 = micros();
  s_usUpd += tr0 - tf0;
  // Bench: the same frames of the same flight, timed (frames 30-330, after
  // the take-off; printed once).
  if (s_benchDet) {
    if (s_benchN == 30) s_benchAt = millis();
    if (s_benchN == 330)
      Serial.printf("Crane bench frames 30-330: %.2f ms/frame (%.1f fps), heron at %.2f %.2f %.2f, world %d tod %d\n", (millis() - s_benchAt) / 300.0f,
                    300000.0f / (millis() - s_benchAt), s_x, s_y, s_alt, s_world, (int)s_tod);
    s_benchN++;
  }
  render();
  s_usRender += micros() - tr0;

  frames++;
  if (now - perfAt > 4000) {
    if (perfAt)
    {
      uint32_t f = frames ? frames : 1;
      Serial.printf("Crane: %.1f fps  land %lu  things %lu  strips %lu us | main up %lu replay %lu turn %lu wait %lu | second up %lu replay %lu turn %lu wait %lu | ops %d\n",
                    frames * 1000.0f / (now - perfAt), (unsigned long)(s_usTerrain / f), (unsigned long)(s_usThings / f), (unsigned long)(s_usPresent / f),
                    (unsigned long)(s_prof[1][0] / f), (unsigned long)(s_prof[1][1] / f), (unsigned long)(s_prof[1][2] / f), (unsigned long)(s_prof[1][3] / f),
                    (unsigned long)(s_prof[0][0] / f), (unsigned long)(s_prof[0][1] / f), (unsigned long)(s_prof[0][2] / f), (unsigned long)(s_prof[0][3] / f), s_nOps);
    }
    Serial.printf("Crane land parts us: sky %lu terrain %lu reflect %lu grade %lu\n", (unsigned long)(s_usPart[0] / (frames ? frames : 1)),
                  (unsigned long)(s_usPart[1] / (frames ? frames : 1)), (unsigned long)(s_usPart[2] / (frames ? frames : 1)), (unsigned long)(s_usPart[3] / (frames ? frames : 1)));
    Serial.printf("Crane frame: update %lu, render %lu us of %lu\n", (unsigned long)(s_usUpd / (frames ? frames : 1)), (unsigned long)(s_usRender / (frames ? frames : 1)), (unsigned long)((now - perfAt) * 1000 / (frames ? frames : 1)));
    s_usRender = 0; s_usUpd = 0;
    Serial.printf("Crane parallel us: main half %lu, waiting %lu\n", (unsigned long)(s_parMain / (frames ? frames : 1)), (unsigned long)(s_parWait / (frames ? frames : 1)));
    s_parMain = s_parWait = 0;
#ifndef PC_SIM
    Serial.printf("Crane audio busy %lu us/frame, second core in jobs %lu us/frame\n", (unsigned long)(RunAudio::takeBusyUs() / (frames ? frames : 1)), (unsigned long)(s_workerBusy / (frames ? frames : 1)));
    s_workerBusy = 0;
#endif
    Serial.printf("Crane main waits/extra us: copy %lu, start mirroring %lu, HUD/text %lu, hand-off %lu\n", (unsigned long)(s_tl[0] / (frames ? frames : 1)), (unsigned long)(s_tl[1] / (frames ? frames : 1)), (unsigned long)(s_tl[2] / (frames ? frames : 1)), (unsigned long)(s_tl[3] / (frames ? frames : 1)));
    memset(s_tl, 0, sizeof(s_tl));
    Serial.printf("Crane main: sending %lu us, collecting %lu us, waiting for grade %lu us, soft %lu us\n", (unsigned long)(s_spin[0] / (frames ? frames : 1)),
                  (unsigned long)(s_spin[1] / (frames ? frames : 1)), (unsigned long)(s_spin[2] / (frames ? frames : 1)), (unsigned long)(s_spin[3] / (frames ? frames : 1)));
    memset(s_spin, 0, sizeof(s_spin));
    {
      uint32_t f = frames ? frames : 1;
      Serial.printf("Crane replay us/frame (main): poly %lu smooth-poly %lu line %lu ellipse %lu ellrot %lu rect %lu rrect %lu text %lu | n %lu %lu %lu %lu %lu %lu %lu\n",
                    (unsigned long)(s_kindCyc[0] / 240 / f), (unsigned long)(s_kindCyc[7] / 240 / f), (unsigned long)(s_kindCyc[1] / 240 / f), (unsigned long)(s_kindCyc[2] / 240 / f),
                    (unsigned long)(s_kindCyc[3] / 240 / f), (unsigned long)(s_kindCyc[4] / 240 / f), (unsigned long)(s_kindCyc[5] / 240 / f), (unsigned long)(s_kindCyc[6] / 240 / f),
                    (unsigned long)(s_kindN[0] / f), (unsigned long)(s_kindN[1] / f), (unsigned long)(s_kindN[2] / f), (unsigned long)(s_kindN[3] / f),
                    (unsigned long)(s_kindN[4] / f), (unsigned long)(s_kindN[5] / f), (unsigned long)(s_kindN[6] / f));
      memset(s_kindCyc, 0, sizeof(s_kindCyc)); memset(s_kindN, 0, sizeof(s_kindN));
    }
    memset(s_usPart, 0, sizeof(s_usPart));
    memset((void *)s_prof, 0, sizeof(s_prof));
    perfAt = now; frames = 0; s_usTerrain = s_usThings = s_usPresent = 0;
  }
}

#ifdef PC_SIM
void debugPosePrint() { printf("POSE %.2f %.2f %.2f %.4f mode %d\n", s_x, s_y, s_alt, s_yaw, (int)s_mode); }
void debugPose(float x, float y, float alt, float yaw) {
  s_x = x; s_y = y; s_alt = alt; s_yaw = yaw; s_bank = 0; s_vz = 0;
  s_cam = {x - cosf(yaw) * CAMB, y - sinf(yaw) * CAMB, alt + CAMU, yaw, 0, FH * CAMH};
  s_mode = Mode::Play; s_noteT = 0; s_frozen = true;
}
// Sim-only knobs: "go" resumes flight, "flap<f>" sets the wing phase,
// "low" flies the pilot down to the water, "auto0"/"auto1" the pilot off/on.
void debugCmd(const char *c) {
  if (!strcmp(c, "go")) s_frozen = false;
  else if (!strncmp(c, "flap", 4)) s_flap = (float)atof(c + 4);
  else if (!strcmp(c, "low")) s_simLow = true;
  else if (!strcmp(c, "stats")) g_opStats = true;
  else if (!strncmp(c, "auto", 4)) s_auto = c[4] == '1';
  else if (!strncmp(c, "wind", 4)) s_wind = (float)atof(c + 4);
  else if (!strncmp(c, "glide", 5)) s_glide = (float)atof(c + 5);
  else if (!strncmp(c, "bank", 4)) s_bank = (float)atof(c + 4);
  else if (!strncmp(c, "legs", 4)) s_legs = (float)atof(c + 4);
  else if (!strncmp(c, "fold", 4)) s_fold = (float)atof(c + 4);
  else if (!strncmp(c, "neck", 4)) s_neck = (float)atof(c + 4);
  else if (!strncmp(c, "stand", 5)) s_stand = (float)atof(c + 5);
  else if (!strncmp(c, "camyaw", 6)) s_cam.yaw += (float)atof(c + 6);
}
const uint32_t *debugMap() { return s_map; }
int debugMode() { return (int)s_mode; }
void debugBuild(int w, int tod) { s_story = false; buildWorld(w, tod); s_auto = true; newFlight(); setMode(Mode::Play); }
#endif

} // namespace Crane
