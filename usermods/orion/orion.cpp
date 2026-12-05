#include "wled.h"

#include "core/conductor.h"
#include "core/looks.h"
#include "core/player.h"
#include "core/room.h"
#include "core/wire.h"
#include "music.h"

// Metadata string format: https://kno.wled.ge/interfaces/json-api/#effect-metadata

static void mode_static(void) {
  SEGMENT.fill(SEGCOLOR(0));
}
#define FX_FALLBACK_STATIC { mode_static(); return; }

/*
 * WLED applies colour gamma (2.8 here) to every pixel and then scales the
 * result by master brightness in the bus. A dim preset therefore has a
 * handful of output levels left, and a slow wave crawls across them one
 * visible step at a time. This effect keeps master brightness at 255 and does
 * the dimming itself, in 16-bit linear light dithered in time to 8-bit output
 * levels.
 *
 * Run it with master brightness 255; anything lower re-quantises after gamma.
 */

#define OA_SHIFT 16
#define OA_ONE   (1L << OA_SHIFT)
#define OA_MAX_WAVES 12

class OrionWave {
  private:
    int32_t  center;
    int32_t  step;
    uint32_t width;
    uint16_t ttl;
    uint16_t age;
    uint16_t alpha;
    uint32_t env;
    uint16_t lin[3];
    bool     alive;

  public:
    void init(uint32_t len, uint32_t color, uint8_t widthSlider) {
      // Linear light: what the gamma stage would have produced for this colour.
      lin[0] = (uint16_t)gamma8(R(color)) << 8;
      lin[1] = (uint16_t)gamma8(G(color)) << 8;
      lin[2] = (uint16_t)gamma8(B(color)) << 8;
      ttl   = hw_random16(1500, 3600);            // 25 s to 60 s at 60 fps
      age   = 0;
      alpha = hw_random16(OA_ONE * 3 / 5, OA_ONE - 1);
      uint32_t minW = (len * OA_ONE) / 12;
      uint32_t maxW = (len * OA_ONE * 45) / 100;
      width = minW + (uint64_t)(maxW - minW) * widthSlider / 255;
      if (width < OA_ONE * 2) width = OA_ONE * 2;
      bool left = hw_random8() & 1;
      center = left ? (int32_t)(len * OA_ONE + width) : -(int32_t)width;
      int32_t base = hw_random16(OA_ONE * 4 / 100, OA_ONE * 12 / 100);
      step = left ? -base : base;
      alive = true;
    }

    void update(uint32_t len, uint8_t speed) {
      int32_t s = (int32_t)(((int64_t)step * (1 + speed)) >> 8);
      if (s == 0) s = step > 0 ? 1 : -1;
      center += s;
      age++;
      if (age >= ttl) { alive = false; env = 0; return; } // retire before the envelope can underflow
      if (step < 0 && center < -(int32_t)width) { alive = false; env = 0; return; }
      if (step > 0 && center > (int32_t)(len * OA_ONE + width)) { alive = false; env = 0; return; }
      uint32_t half = ttl >> 1;
      env = (age < half) ? ((uint32_t)age << OA_SHIFT) / half
                         : ((uint32_t)(ttl - age) << OA_SHIFT) / half;
      if (env >= OA_ONE) env = OA_ONE - 1;
      env = ((uint64_t)env * alpha) >> OA_SHIFT;
    }

    void accumulate(uint32_t i, uint32_t acc[3]) const {
      if (!alive) return;
      int32_t offset = (int32_t)(i << OA_SHIFT) - center;
      if (offset < 0) offset = -offset;
      if ((uint32_t)offset >= width) return;
      uint32_t x  = ((uint64_t)offset << OA_SHIFT) / width;
      uint32_t x2 = ((uint64_t)x * x) >> OA_SHIFT;
      uint32_t f  = OA_ONE - x2;
      f = ((uint64_t)f * f) >> OA_SHIFT;
      f = ((uint64_t)f * env) >> OA_SHIFT;
      for (int c = 0; c < 3; c++) acc[c] += ((uint64_t)lin[c] * f) >> OA_SHIFT;
    }

    bool stillAlive() const { return alive; }
};

static void mode_orion_aurora(void) {
  const unsigned count = map(SEGMENT.intensity, 0, 255, 1, OA_MAX_WAVES);
  if (!SEGENV.allocateData(sizeof(OrionWave) * OA_MAX_WAVES)) FX_FALLBACK_STATIC;
  OrionWave* waves = reinterpret_cast<OrionWave*>(SEGENV.data);
  const uint32_t len = SEGLEN;

  for (unsigned j = 0; j < count; j++) {
    if (!waves[j].stillAlive()) {
      waves[j].init(len, SEGMENT.color_from_palette(hw_random8(), false, false, hw_random8(0, 3)), SEGMENT.custom2);
    }
    waves[j].update(len, SEGMENT.speed);
  }

  const uint32_t level = 2 + ((uint32_t)SEGMENT.custom1 * 253) / 255;
  // A pixel that switches between off and level 1 is the most visible step
  // there is; a floor turns that edge into a 1-to-2 ramp instead.
  const uint32_t floorLevel = ((uint32_t)SEGMENT.custom3 * 6 + 15) / 31; // custom3 is a 5-bit slider
  const uint32_t span = level > floorLevel ? level - floorLevel : 0;
  uint32_t floorC[3] = {floorLevel, floorLevel, floorLevel};
  {
    const uint32_t bg = SEGCOLOR(1);
    const uint32_t bgl[3] = {gamma8(R(bg)), gamma8(G(bg)), gamma8(B(bg))};
    const uint32_t bgmax = max(bgl[0], max(bgl[1], bgl[2]));
    if (bgmax) for (int c = 0; c < 3; c++) floorC[c] = (bgl[c] * floorLevel + bgmax / 2) / bgmax;
  }
  const bool dither = SEGMENT.check1;
  const uint32_t frame = SEGENV.call;

  for (uint32_t i = 0; i < len; i++) {
    uint32_t acc[3] = {0, 0, 0};
    for (unsigned j = 0; j < count; j++) waves[j].accumulate(i, acc);

    uint8_t out[3];
    // Ordered temporal dither: per-pixel phase so neighbours never blink together.
    const uint32_t threshold = (i * 97 + frame * 181) & 0xFF;
    for (int c = 0; c < 3; c++) {
      uint32_t v = acc[c];
      if (v > 0xFFFF) v = 0xFFFF;
      v = (v * span) / 255;
      uint32_t o = v >> 8;
      if (dither && (v & 0xFF) > threshold) o++;
      else if (!dither) o = (v + 128) >> 8;
      o += floorC[c];
      if (o > 255) o = 255;
      out[c] = gamma8inv((uint8_t)o);          // pre-compensate for gamma32 in show()
    }
    SEGMENT.setPixelColor(i, RGBW32(out[0], out[1], out[2], 0));
  }
}
static const char _data_FX_MODE_ORION_AURORA[] PROGMEM = "Orion Aurora@!,Waves,Level,Width,Floor,Dither;,Floor colour;!;;sx=150,ix=46,c1=40,c2=96,c3=5,o1=0,pal=50";

/*
 * Continuous rising 3-octave 2D Perlin hearth with a shared whole-hearth breath.
 * Uses the same 16-bit linear light + temporal dithering approach as Orion Aurora:
 * run with master brightness 255 and set output brightness via the Level (c1) slider.
 * Enable Coals (o1) on a lower cabinet segment to sample the deeper coal bed slice
 * from the same phase-locked rising noise field.
 */
namespace orion_fire {

static const uint8_t kPerm[256] = {
  105, 129, 131,  59, 224, 209,  32, 186,  63,   4, 189,  82,  11,   7, 104,  95,
   10, 126, 205, 139, 100, 246, 181, 123,  33, 116, 146, 191,  69, 133, 156,   9,
  231, 157,  80,   0, 221, 216, 111, 211, 252,  90,  98, 172, 151, 194, 161,  37,
  132, 142, 250,  48, 255,  29,  13, 178, 243, 241, 125, 106,  62,  74, 198, 226,
  195, 160,  26, 233,  87, 223,  57,   3,  47,  76, 173, 212, 149, 242,  27, 208,
   66, 210,   6, 235,  85, 150, 164, 143,  44,  36, 141, 183, 168, 253, 204,  75,
   70,  25, 206,  60,  34, 203, 244,  43, 240, 187,  72, 153, 219,  78, 109,  50,
   81, 148, 162, 230, 155, 134, 158, 248,  31,  40, 122, 115, 102, 182, 227, 199,
   52, 213,  64, 185, 220,  23, 222, 176, 225,  14, 192,  89,  15,  17,  96,  86,
  165, 207,  20, 152, 114, 140,  51,  45,  35, 117,  30, 229, 196, 188, 147, 179,
  175,  21, 193, 135, 239,  79, 130, 127,  42, 121, 145, 167, 184, 228,  38, 215,
   71,  46, 214,   8,  39, 144,  67,   2,  92, 180,  94,   5,  88,  24, 136,  55,
  118,   1, 107, 171, 190, 218,  19, 217,  58,  97, 238, 101,  68, 170, 251, 174,
  159, 166,  28, 237,  77, 249, 110,  16,  53, 108, 103, 202, 163,  61,  83, 201,
  120, 254,  93, 137, 197, 113,  22,  41,  49,  65,  18, 112,  84, 245, 200, 177,
  124,  73, 234,  56, 154,  54, 128, 169,  12, 119,  91, 236, 138, 247, 232,  99,
};

static const float kGrad[16][2] = {
  { 1.000000f,  0.000000f}, { 0.923880f,  0.382683f}, { 0.707107f,  0.707107f}, { 0.382683f,  0.923880f},
  { 0.000000f,  1.000000f}, {-0.382683f,  0.923880f}, {-0.707107f,  0.707107f}, {-0.923880f,  0.382683f},
  {-1.000000f,  0.000000f}, {-0.923880f, -0.382683f}, {-0.707107f, -0.707107f}, {-0.382683f, -0.923880f},
  { 0.000000f, -1.000000f}, { 0.382683f, -0.923880f}, { 0.707107f, -0.707107f}, { 0.923880f, -0.382683f},
};

struct Stop { float pos, r, g; };

// Calibrated linear SK6812 ramps: warm ember-orange troughs, zero yellow peaks (G/R <= 0.13).
static const Stop kHearthRamp[5] = {
  {0.00f, 0.220f, 0.010f},
  {0.25f, 0.380f, 0.024f},
  {0.50f, 0.600f, 0.048f},
  {0.75f, 0.830f, 0.082f},
  {1.00f, 1.000f, 0.122f},
};

static const Stop kCoalRamp[4] = {
  {0.00f, 0.200f, 0.008f},
  {0.35f, 0.420f, 0.022f},
  {0.70f, 0.680f, 0.046f},
  {1.00f, 0.880f, 0.078f},
};

static inline float clamp01(float v) {
  return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static inline float wrap256(double v) {
  return (float)(v - floor(v * (1.0 / 256.0)) * 256.0);
}

static float perlin2d(float x, float y) {
  const float fx = floorf(x);
  const float fy = floorf(y);
  const float xf = x - fx;
  const float yf = y - fy;
  const uint8_t xi = (uint8_t)((int)fx & 255);
  const uint8_t yi = (uint8_t)((int)fy & 255);
  const uint8_t xi1 = (uint8_t)(xi + 1);
  const uint8_t yi1 = (uint8_t)(yi + 1);

  const float u = xf * xf * xf * (xf * (xf * 6.0f - 15.0f) + 10.0f);
  const float v = yf * yf * yf * (yf * (yf * 6.0f - 15.0f) + 10.0f);

  const uint8_t aa = kPerm[(uint8_t)(kPerm[xi]  + yi)]  & 15;
  const uint8_t ba = kPerm[(uint8_t)(kPerm[xi1] + yi)]  & 15;
  const uint8_t ab = kPerm[(uint8_t)(kPerm[xi]  + yi1)] & 15;
  const uint8_t bb = kPerm[(uint8_t)(kPerm[xi1] + yi1)] & 15;

  const float x1 = (kGrad[aa][0] * xf + kGrad[aa][1] * yf) * (1.0f - u)
                 + (kGrad[ba][0] * (xf - 1.0f) + kGrad[ba][1] * yf) * u;
  const float x2 = (kGrad[ab][0] * xf + kGrad[ab][1] * (yf - 1.0f)) * (1.0f - u)
                 + (kGrad[bb][0] * (xf - 1.0f) + kGrad[bb][1] * (yf - 1.0f)) * u;
  return x1 * (1.0f - v) + x2 * v;
}

static void sampleRamp(const Stop* ramp, int count, float h, float& r, float& g) {
  h = clamp01(h);
  for (int i = 0; i < count - 1; i++) {
    if (h <= ramp[i + 1].pos) {
      const float t = (h - ramp[i].pos) / (ramp[i + 1].pos - ramp[i].pos);
      r = ramp[i].r + (ramp[i + 1].r - ramp[i].r) * t;
      g = ramp[i].g + (ramp[i + 1].g - ramp[i].g) * t;
      return;
    }
  }
  r = ramp[count - 1].r;
  g = ramp[count - 1].g;
}

static inline uint8_t linearToGamma(uint8_t lin) {
  if (!gammaCorrectCol) return lin;
  uint8_t x = gamma8inv(lin);
  while (x < 255 && gamma8(x) < lin) x++;
  if (x > 0 && (int)lin - (int)gamma8(x - 1) < (int)gamma8(x) - (int)lin) x--;
  return x;
}

static uint32_t lastNow = 0;
static bool timeInit = false;
static double fireTime = 0.0;

}  // namespace orion_fire

static void mode_orion_fireplace(void) {
  using namespace orion_fire;
  if (!timeInit) {
    lastNow = strip.now;
    timeInit = true;
  } else if (strip.now != lastNow) {
    uint32_t dtMs = strip.now - lastNow;
    if (dtMs > 200) dtMs = 200;
    lastNow = strip.now;
    fireTime += (double)dtMs * 0.001 * ((double)SEGMENT.speed / 128.0);
  }

  const double t = fireTime;
  const bool coals = SEGMENT.check1;
  const float yOff = coals ? 0.0f : 0.55f;
  const float motion = (float)SEGMENT.intensity / 255.0f;
  const float scale = (float)SEGMENT.custom1 / 255.0f;
  const float swing = (0.50f + 0.65f * motion) * 2.35f;

  // Frame-level coordinates wrapped mod 256 (Perlin's exact period) so float precision never degrades.
  const float sway = 0.14f * perlin2d(wrap256(t * 0.16), 7.3f);
  const float y1 = wrap256((double)yOff * 0.65 - t * 0.42);
  const float y2 = wrap256((double)yOff * 1.15 - t * 1.05 + 47.3);
  const float y3 = wrap256((double)yOff * 1.80 - t * 2.35 + 93.7);

  const float globalBreath =
      0.55f * perlin2d(wrap256(t * 0.28), 31.7f)
    + 0.30f * perlin2d(wrap256(t * 0.95 + 17.3), 153.1f)
    + 0.15f * perlin2d(wrap256(t * 2.40 + 41.9), 211.9f);

  const uint32_t len = SEGLEN;
  const uint32_t start = SEGMENT.start;
  const uint32_t frame = SEGENV.call;
  const float invSpan = len > 1 ? 1.0f / (float)(len - 1) : 0.0f;

  for (uint32_t i = 0; i < len; i++) {
    const float xNorm = len > 1 ? (float)i * invSpan : 0.5f;
    const float o1 = perlin2d((xNorm + sway * 0.6f) * 2.8f, y1);
    const float o2 = perlin2d((xNorm + sway) * 6.2f + 11.4f, y2);
    const float o3 = perlin2d((xNorm + sway * 1.3f) * 12.5f + 29.1f, y3);

    const float combined = 0.24f * globalBreath + 0.40f * o1 + 0.25f * o2 + 0.11f * o3;
    float h = clamp01(0.48f + combined * swing);

    float rf, gf;
    if (coals) {
      const float coalEnv = 0.80f + 0.20f * (4.0f * xNorm * (1.0f - xNorm));
      h = clamp01(0.24f + 0.72f * h) * coalEnv;
      sampleRamp(kCoalRamp, 4, h, rf, gf);
    } else {
      const float d = fabsf(xNorm - 0.5f) * 2.0f;
      const float u = 1.0f - d * d;
      const float env = 0.76f + 0.24f * u * u;
      h = clamp01(h * env + 0.08f * (env - 0.76f));
      sampleRamp(kHearthRamp, 5, h, rf, gf);
    }

    const uint32_t base = (start + i) * 97u + frame * 181u;
    const float chans[2] = {rf, gf};
    uint8_t out[2] = {0, 0};
    for (int ch = 0; ch < 2; ch++) {
      const float val = chans[ch] * scale * 255.0f;
      uint8_t lin = 0;
      if (val >= 0.45f) {
        int lo = (int)val;
        const float frac = val - (float)lo;
        const float thresh = (float)((base + (uint32_t)(ch * 53)) & 0xFFu) * (1.0f / 256.0f);
        if (frac > thresh && lo < 255) lo++;
        lin = lo > 255 ? 255 : (uint8_t)lo;
      }
      out[ch] = linearToGamma(lin);
    }
    SEGMENT.setPixelColor(i, RGBW32(out[0], out[1], 0, 0));
  }
}
static const char _data_FX_MODE_ORION_FIREPLACE[] PROGMEM = "Orion Fireplace@Speed,Motion,Level,,,Coals;;;;sx=128,ix=140,c1=199,o1=0";

// The patched AudioReactive keeps its last few raw frames in a ring (um_data slots 8-11): bands,
// a cycle count and the millis() each cycle finished. Reading from the ring, a loop that stalled
// still gets every frame, stamped with when the FFT made it rather than when the loop got to it.
template <class Fn>
static bool eachNewFrame(uint32_t& last, Fn fn) {
  um_data_t* um = nullptr;
  if (!UsermodManager::getUMData(&um, USERMOD_ID_AUDIOREACTIVE) || !um || um->u_size < 12) return false;
  const float* ring = (const float*)um->u_data[8];
  const uint32_t count = *(const volatile uint32_t*)um->u_data[9];
  const uint32_t* ms = (const uint32_t*)um->u_data[10];
  const uint32_t depth = *(const uint32_t*)um->u_data[11];
  // The FFT task may be writing slot `count`; keep one slot of margin behind it.
  uint32_t id = count - last > depth - 2 ? count - (depth - 2) : last;
  for (; id < count; id++) {
    orion::Frame f;
    const uint32_t slot = id % depth;
    memcpy(f.raw, ring + slot * orion::kBands, sizeof f.raw);
    f.id = id + 1;
    f.at = ms[slot];
    f.volume = *(const float*)um->u_data[0];
    fn(f);
  }
  last = count;
  return true;
}

/*
 * Trace: the AudioReactive frames this controller saw, for offline analysis.
 * GET /orion/trace?since=N returns up to 80 frames newer than sequence N still
 * in the ring, one per line:
 *   seq ms fftFrame volumeSmth b0..b15 r0..r15 section kickAct lowRel allRel
 * b is fftResult (0..255) and r the raw linear channel magnitude from the
 * patched AudioReactive (um_data slot 8). The ring keeps r as log2(1 + r) in
 * 1/2048 steps: 0.03% precision over the whole range.
 * A since beyond the newest frame returns just the newest sequence number, so
 * a reader can start from "now". The response is built in RAM, hence the cap.
 * The ring is allocated on the first request, so idle controllers pay nothing.
 * Where the FFT runs (the sender) a frame is a new fftFrame count; receivers
 * have no FFT, so there a frame is a change of the GEQ bands.
 */
struct TraceFrame { uint32_t ms, fftFrame; float vol; uint8_t bands[16]; uint16_t raw[16]; uint8_t section; float kickAct, lowRel, allRel; };
// What the conductor concluded on each recent frame, so a trace can be compared with the simulator
// frame by frame.
struct StepNote { uint32_t frame; uint8_t section; float kickAct, lowRel, allRel; };
static StepNote stepNotes[128];
static constexpr unsigned TRACE_LEN = 512;
static TraceFrame* traceRing = nullptr;
static uint32_t traceSeq = 0;

static void traceAudio() {
  if (!traceRing) return;
  um_data_t* um = nullptr;
  if (!UsermodManager::getUMData(&um, USERMOD_ID_AUDIOREACTIVE) || !um) return;
  const uint8_t* bands = (const uint8_t*)um->u_data[2];
  auto record = [&](uint32_t ms, uint32_t frame, const float* raw) {
    TraceFrame& f = traceRing[traceSeq % TRACE_LEN];
    f.ms = ms;
    f.fftFrame = frame;
    f.vol = *(const float*)um->u_data[0];
    memcpy(f.bands, bands, 16);
    for (int b = 0; b < 16; b++) f.raw[b] = raw ? (uint16_t)min(65535.0f, log2f(1.0f + raw[b]) * 2048.0f + 0.5f) : 0;
    const StepNote& n = stepNotes[frame % 128];
    const bool noted = frame && n.frame == frame;
    f.section = noted ? n.section : 255;
    f.kickAct = noted ? n.kickAct : 0;
    f.lowRel = noted ? n.lowRel : 0;
    f.allRel = noted ? n.allRel : 0;
    traceSeq++;
  };
  static uint32_t lastFrame = 0;
  if (eachNewFrame(lastFrame, [&](const orion::Frame& f) { record(f.at, f.id, f.raw); }) && lastFrame) return;
  static uint8_t lastBands[16];
  if (memcmp(bands, lastBands, 16) == 0) return;
  memcpy(lastBands, bands, 16);
  record(millis(), 0, nullptr);
}

static void serveTrace(AsyncWebServerRequest* request) {
  if (!traceRing) traceRing = (TraceFrame*)calloc(TRACE_LEN, sizeof(TraceFrame));
  if (!traceRing) { request->send(503, "text/plain", "no memory"); return; }
  uint32_t since = request->hasParam("since") ? strtoul(request->getParam("since")->value().c_str(), nullptr, 10) : 0;
  AsyncResponseStream* out = request->beginResponseStream("text/plain");
  if (since > traceSeq) {
    out->printf("%u\n", traceSeq);
    request->send(out);
    return;
  }
  const uint32_t oldest = traceSeq > TRACE_LEN ? traceSeq - TRACE_LEN : 0;
  if (since < oldest) since = oldest;
  const uint32_t end = min(traceSeq, since + 80);
  for (uint32_t seq = since; seq < end; seq++) {
    const TraceFrame& f = traceRing[seq % TRACE_LEN];
    out->printf("%u %u %u %.2f", seq + 1, f.ms, f.fftFrame, f.vol);
    for (int b = 0; b < 16; b++) out->printf(" %u", f.bands[b]);
    for (int b = 0; b < 16; b++) out->printf(" %.1f", exp2f(f.raw[b] / 2048.0f) - 1.0f);
    out->printf(" %u %.3f %.3f %.3f\n", f.section, f.kickAct, f.lowRel, f.allRel);
  }
  request->send(out);
}

/*
 * Presets must use of=0, mi=false, rev=false, grp=1 so segment pixel i is strip pixel start+i.
 *
 * GET /orion/state reports the link and timing. {"orion":{"lead":N}} on /json/state sets the
 * milliseconds the picture is drawn ahead of the clock (not saved).
 */
namespace {

using orion::elapsed;
using orion::Ms;

struct Stat {
  uint32_t last = 0, max = 0;
  float avg = 0;
  void add(uint32_t v) {
    last = v;
    avg += ((float)v - avg) / 16;
    if (v > max) max = v;
  }
};

struct Engine {
  orion::Room room;
  orion::Player player;
  orion::Score last;
  orion::Moment moment;
  unsigned long momentFor = 0;
  bool momentValid = false;
  int leadMs = 40;
  uint32_t frameUs = 0;
  Stat renderUs, stepUs;
  Ms renderedAt = 0;                                   // last frame Orion Party drew here
} engine;

uint8_t toByte(float v) { return (uint8_t)(v * 255.0f + 0.5f); }   // render() already clamps to 0..1

// Upper edges of the buckets /orion/state counts Score inter-arrival times in; one more bucket for the rest.
const uint8_t kGapEdges[8] = {2, 5, 10, 20, 30, 40, 60, 100};

}  // namespace

static void mode_orion_party(void) {
  const uint32_t t0 = micros();
  if (!engine.momentValid || engine.momentFor != strip.now) {
    engine.renderUs.add(engine.frameUs);
    engine.frameUs = 0;
    engine.moment = engine.player.moment(millis(), engine.leadMs);
    engine.momentFor = strip.now;
    engine.renderedAt = millis();
    engine.momentValid = true;
  }
  if (engine.room.size() == 0) {
    SEGMENT.fill(BLACK);
  } else {
    const orion::Params p = {SEGMENT.intensity / 255.0f, SEGMENT.custom3 / 31.0f, SEGMENT.speed / 255.0f,
                             (int)SEGMENT.custom1 - 1, (int)SEGMENT.custom2 - 1};
    const unsigned len = SEGLEN, start = SEGMENT.start;
    for (unsigned i = 0; i < len; i++) {
      const orion::Rgbf c = orion::render(engine.moment, engine.room.at(start + i), p);
      SEGMENT.setPixelColor(i, RGBW32(toByte(c.r), toByte(c.g), toByte(c.b), 0));
    }
  }
  engine.frameUs += micros() - t0;
}
static const char _data_FX_MODE_ORION_PARTY[] PROGMEM = "Orion Party@Speed,Intensity,Look,Palette,Floor;;;;sx=128,ix=204,c1=0,c2=0,c3=3";

static orion_music::State musicState;
static bool musicInited = false;
static unsigned long musicFrameFor = 0;

static void mode_orion_music(void) {
  using namespace orion_music;
  if (!musicInited) {
    musicState.init();
    musicInited = true;
  }
  const uint32_t t0 = micros();
  const Ms nowMs = millis();
  const uint8_t desiredAudioMode = SEGMENT.check2 ? 2 : (SEGMENT.check1 ? 1 : 0);
  musicState.setAudioMode(desiredAudioMode);
  const float speedSlider = (float)SEGMENT.speed * (1.0f / 255.0f);
  const float intensitySlider = (float)SEGMENT.intensity * (1.0f / 255.0f);
  if (musicFrameFor != strip.now) {
    engine.renderUs.add(engine.frameUs);
    engine.frameUs = 0;
    musicFrameFor = strip.now;
    musicState.stepFrame(nowMs, speedSlider, intensitySlider);
  }
  engine.renderedAt = nowMs;  // keeps followers joined to LVR1 for automatic mic fallback

  if (engine.room.size() == 0) {
    SEGMENT.fill(BLACK);
    return;
  }

  auto segLin = [](uint32_t c) -> Rgbw {
    return {
        (float)gamma8(R(c)) * (1.0f / 255.0f),
        (float)gamma8(G(c)) * (1.0f / 255.0f),
        (float)gamma8(B(c)) * (1.0f / 255.0f),
        (float)gamma8(W(c)) * (1.0f / 255.0f),
    };
  };

  const uint8_t effect = SEGMENT.custom1 & 3;
  const uint8_t palId = SEGMENT.custom2;
  const float baseGlow = 0.04f + 0.16f * ((float)SEGMENT.custom3 * (1.0f / 31.0f));
  const float react = 0.35f + 0.65f * intensitySlider;
  const Palette pal = resolvePalette(palId, musicState.tMood, segLin(SEGCOLOR(0)), segLin(SEGCOLOR(1)), segLin(SEGCOLOR(2)));

  const bool playing = musicState.playing;
  const float visBass = musicState.visBass;
  const float visMid = musicState.visMid;
  const float visAir = musicState.visAir;

  // Per-effect precomputed frame values (zero redundant work in the LED loop)
  Rgbw prismCols[kBands];
  float activeBands[kBands];
  const float tSway = (float)fmod(musicState.tSway, 4096.0);
  if (effect == 0) {
    buildPrism12(palId, pal, prismCols);
    for (int k = 0; k < kBands; k++) {
      if (playing) {
        activeBands[k] = musicState.visBands[k] * react;
      } else {
        activeBands[k] = 0.22f + 0.14f * sinf((float)k * 0.65f - tSway * 0.55f);
      }
    }
  }
  const float prismSway = 0.32f * sinf(tSway * 0.27f);

  // Kinetic Arcs frame constants: smooth signed direction (-1..+1) eliminates reversal teleport
  const float dirBlend = fmaxf(-1.0f, fminf(1.0f, musicState.orbitVel * (1.0f / 0.045f)));
  const float headA = 0.55f + 0.30f * visBass;
  const float tailA = 1.65f + 1.10f * visBass;
  const float headB = 0.60f + 0.25f * visMid;
  const float tailB = 1.75f + 1.15f * visMid;
  const float symA = 0.5f * (headA + tailA);
  const float symB = 0.5f * (headB + tailB);
  const float posScaleA = 1.0f / (symA + (headA - symA) * dirBlend);
  const float negScaleA = 1.0f / (symA + (tailA - symA) * dirBlend);
  const float posScaleB = 1.0f / (symB + (headB - symB) * dirBlend);
  const float negScaleB = 1.0f / (symB + (tailB - symB) * dirBlend);
  const float tipScaleA = 1.5f / headA;
  const float tipScaleB = 1.5f / headB;
  const float tipVis = fabsf(dirBlend);
  const float gainA = playing ? (0.18f + 0.86f * visBass * react) : 0.38f;
  const float gainB = playing ? (0.12f + 0.90f * visMid * react) : 0.30f;
  const float tipGain = playing ? (0.04f + 0.78f * visAir * react) : 0.08f;

  // Liquid Aurora frame constants (wrapped mod 256 so Perlin stays exact forever)
  const float tFlow = orion_fire::wrap256(musicState.tFlow);
  const float warpAmp = 1.00f + (playing ? 0.90f * visBass * react : 0.15f);
  const float aurBassG = playing ? (0.18f + 0.92f * visBass * react) : 0.42f;
  const float aurMidG = playing ? (0.12f + 0.96f * visMid * react) : 0.28f;
  const float aurAirG = playing ? (0.03f + 0.82f * visAir * react) : 0.08f;

  // Bioluminescent Ripples precomputed active table
  struct ActiveRip {
    float x, y, rad, invW, maxDist2, gain, ringMix;
    Rgbw col;
  } activeRips[kMaxRipples];
  int activeCount = 0;
  if (effect == 3) {
    for (int i = 0; i < kMaxRipples; i++) {
      const Ripple& r = musicState.ripples[i];
      if (!r.alive) continue;
      const float u = r.age / r.life;
      const float rise = r.age < 0.09f ? r.age * (1.0f / 0.09f) : 1.0f;
      const float fade = (1.0f - u) * sqrtf(1.0f - u);
      const float rad = r.r0 + r.speed * (1.0f - (1.0f - u) * sqrtf(1.0f - u)) * r.life * 0.65f;
      const float w = r.width * (1.0f + 0.45f * u);
      const float maxD = rad + 2.6f * w;
      Rgbw c = r.colorRole == 0 ? pal.c1 : (r.colorRole == 1 ? pal.c2 : (r.colorRole == 2 ? pal.c3 : pal.pearl));
      activeRips[activeCount++] = {r.x, r.y, rad, 1.0f / w, maxD * maxD, r.amp * rise * fade * react, r.ringMix, c};
    }
  }

  const orion::Role role = engine.room.role();
  const float fixtureScale = role == orion::Role::Stage ? 0.72f : (role == orion::Role::Edge ? 0.88f : (role == orion::Role::Band ? 0.92f : 1.0f));
  const unsigned len = SEGLEN, start = SEGMENT.start;
  const uint32_t frame = SEGENV.call;
  const float bgScale = 0.75f + 2.5f * baseGlow;

  for (unsigned i = 0; i < len; i++) {
    const orion::Led& led = engine.room.at(start + i);
    const float rx = led.x - 4.575f;
    const float ry = led.y - 6.87f;
    Rgbw col = {0, 0, 0, 0};

    if (effect == 0) {
      // 0: Spatial Prism (reversed: highs at TV wall, vocals across living ceiling, bass in hall)
      float u;
      if (role == orion::Role::Stage) {
        u = clamp01(led.r * (0.22f / 0.95f));
      } else {
        u = clamp01(0.06f + 0.94f * powf(led.rn, 0.88f));
      }
      const float bpos = (1.0f - u) * 11.0f + prismSway;
      int k0 = (int)floorf(bpos) - 2;
      int k1 = k0 + 5;
      if (k0 < 0) k0 = 0;
      if (k1 > kBands - 1) k1 = kBands - 1;
      float wSum = 0.0f;
      float eLocal = 0.0f;
      for (int k = k0; k <= k1; k++) {
        const float d = ((float)k - bpos) * (1.0f / 1.15f);
        const float wk = fastGauss(d * d);
        if (wk <= 0.0f) continue;
        wSum += wk;
        const float lvl = baseGlow + (1.0f - baseGlow) * activeBands[k];
        col = col + prismCols[k] * (wk * lvl);
        eLocal += wk * activeBands[k];
      }
      if (wSum > 1e-5f) {
        const float invW = 1.0f / wSum;
        col = col * invW;
        eLocal *= invW;
        const float lift = eLocal * eLocal;
        col.r += 0.05f * lift;
        col.g += 0.015f * lift;
        col.w += 0.025f * lift * eLocal;
      }
    } else if (effect == 1) {
      // 1: Kinetic Arcs (two opposing feathered beams with momentum + expanding TV bar)
      if (role == orion::Role::Stage) {
        const float d = clamp01(led.r * (1.0f / 0.92f));
        const float spanA = 0.22f + 0.68f * visBass;
        const float da = fmaxf(0.0f, d - spanA * 0.45f) / (0.24f + 0.22f * visBass);
        const float barA = fastGauss(da * da);
        const float db = d / (0.32f + 0.40f * visMid);
        const float barB = fastGauss(db * db);
        col = pal.bg * (1.15f * bgScale)
            + pal.c2 * (barA * (0.22f + 0.68f * visBass * react))
            + pal.c1 * (barB * (0.12f + 0.42f * visMid * react))
            + pal.pearl * (barA * barB * tipGain * 0.65f);
      } else {
        const float perTurn = fmaxf(5.0f, 6.283185f * sqrtf(rx * rx + ry * ry));
        const float phase = role == orion::Role::Edge ? (-0.07f * dirBlend) : (role == orion::Role::Band ? 0.04f * dirBlend : 0.0f);
        const float posA = musicState.orbitPos + phase;
        const float posB = posA + 0.5f;

        auto evalArc = [&](float pos, float pScale, float nScale, float tipS, float& tipOut) -> float {
          float dt = led.a - pos;
          dt -= floorf(dt + 0.5f);
          const float dm = dt * perTurn;
          const float x = dm >= 0.0f ? (dm * pScale) : (dm * nScale);
          const float dtTip = (dm - 0.10f * dirBlend) * tipS;
          tipOut = fastGauss(dtTip * dtTip) * tipVis;
          return fastGauss(x * x);
        };
        float tipA = 0.0f, tipB = 0.0f;
        const float bodyA = evalArc(posA, posScaleA, negScaleA, tipScaleA, tipA);
        const float bodyB = evalArc(posB, posScaleB, negScaleB, tipScaleB, tipB);
        col = pal.bg * bgScale
            + pal.c1 * (bodyA * gainA)
            + pal.c2 * (bodyB * gainB)
            + pal.pearl * ((tipA + 0.7f * tipB) * tipGain);
      }
      // Soft knee tone-map
      col.r /= (1.0f + 0.28f * col.r);
      col.g /= (1.0f + 0.28f * col.g);
      col.b /= (1.0f + 0.28f * col.b);
      col.w /= (1.0f + 0.28f * col.w);
    } else if (effect == 2) {
      // 2: Liquid Aurora (2D domain-warped Perlin silk curtains)
      const float sx = rx * 0.42f;
      const float sy = ry * 0.52f;
      const float wx = orion_fire::perlin2d(sx + tFlow * 0.45f, sy - tFlow * 0.30f);
      const float wy = orion_fire::perlin2d(sx - tFlow * 0.32f + 5.2f, sy + tFlow * 0.48f + 1.3f);
      const float q1 = orion_fire::perlin2d(sx * 1.15f + warpAmp * wx + tFlow * 0.22f, sy * 1.15f + warpAmp * wy - tFlow * 0.18f);
      const float q2 = orion_fire::perlin2d(sx * 1.65f - 0.85f * wy - tFlow * 0.35f + 11.7f, sy * 1.65f + 0.85f * wx + tFlow * 0.28f + 3.4f);

      const float curtain = clamp01(0.50f + 0.85f * q1 + 0.35f * q2);
      const float veil = smoothstep(0.30f, 0.96f, 1.0f - fabsf(q1 * 1.55f));
      const float crest = smoothstep(0.45f, 0.92f, curtain) * veil;
      const float ridge = smoothstep(0.68f, 0.96f, veil);

      col = pal.bg * (bgScale * (0.75f + 0.35f * visBass))
          + pal.c1 * (smoothstep(0.18f, 0.85f, curtain) * aurBassG)
          + pal.c2 * (veil * (0.45f * aurBassG + 0.55f * aurMidG))
          + pal.c3 * (crest * aurMidG)
          + pal.pearl * (ridge * aurAirG);
      col.r /= (1.0f + 0.32f * col.r);
      col.g /= (1.0f + 0.32f * col.g);
      col.b /= (1.0f + 0.32f * col.b);
      col.w /= (1.0f + 0.32f * col.w);
    } else {
      // 3: Bioluminescent Ripples (2D expanding water-light blooms from synchronized musical onsets)
      const float waterWave = 0.85f + 0.15f * sinf(0.65f * rx - 0.50f * ry + tSway * 0.45f);
      col = pal.bg * (waterWave * bgScale * (0.85f + 0.45f * visBass));
      for (int r = 0; r < activeCount; r++) {
        const ActiveRip& ar = activeRips[r];
        const float dx = rx - ar.x;
        const float dy = ry - ar.y;
        const float d2 = dx * dx + dy * dy;
        if (d2 > ar.maxDist2) continue;
        const float dist = sqrtf(d2);
        const float dr = (dist - ar.rad) * ar.invW;
        const float ring = fastGauss(dr * dr);
        const float dc = dist * ar.invW * 0.86f;
        const float core = fastGauss(dc * dc) * (1.0f - ar.ringMix);
        const float bloom = (ring * ar.ringMix + core) * ar.gain;
        if (bloom > 0.001f) col = col + ar.col * bloom;
      }
      col.r /= (1.0f + 0.30f * col.r);
      col.g /= (1.0f + 0.30f * col.g);
      col.b /= (1.0f + 0.30f * col.b);
      col.w /= (1.0f + 0.30f * col.w);
    }

    // 60 fps ordered temporal dithering + exact SK6812 linear->gamma pre-compensation
    const uint32_t base = (start + i) * 97u + frame * 181u;
    const float chans[4] = {col.r, col.g, col.b, col.w};
    uint8_t out[4] = {0, 0, 0, 0};
    for (int ch = 0; ch < 4; ch++) {
      const float val = clamp01(chans[ch] * fixtureScale) * 255.0f;
      uint8_t lin = 0;
      if (val >= 0.45f) {
        int lo = (int)val;
        const float frac = val - (float)lo;
        const float thresh = (float)((base + (uint32_t)(ch * 53)) & 0xFFu) * (1.0f / 256.0f);
        if (frac > thresh && lo < 255) lo++;
        lin = lo > 255 ? 255 : (uint8_t)lo;
      }
      out[ch] = orion_fire::linearToGamma(lin);
    }
    SEGMENT.setPixelColor(i, RGBW32(out[0], out[1], out[2], out[3]));
  }
  engine.frameUs += micros() - t0;
}
static const char _data_FX_MODE_ORION_MUSIC[] PROGMEM = "Orion Music@Speed,Intensity,Effect,Palette,Glow,No mic,Force mic;;;;sx=128,ix=210,c1=0,c2=0,c3=4";

class OrionUsermod : public Usermod {
  struct Subscriber {
    IPAddress ip;
    uint16_t port = 0;
    Ms lastJoin = 0;
    bool used = false;
  };

  bool routed = false;
  bool conductorRole = false;                          // AudioReactive sync mode is send
  orion::Conductor* conductor = nullptr;
  orion_music::MicAnalyzer micAnalyzer;
  uint32_t lastMicMs = 0;
  uint32_t lastFrameId = 0;
  orion::Frame lastFrame = {};

  WiFiUDP udp;
  bool udpOpen = false;
  Subscriber subs[orion::kMaxSubscribers];
  Ms nextBeacon = 0, nextJoin = 0;
  uint32_t sent = 0, sendFailures = 0;

  IPAddress conductorIp;
  uint8_t beaconEpoch = 0;
  bool haveConductor = false;
  Ms lastBeacon = 0, lastRx = 0, lastAccept = 0;
  bool haveRx = false;
  uint32_t bad = 0, gapHist[9] = {}, gapMax = 0;

  Ms lastLoop = 0, lastPoll = 0;
  uint32_t loopMax = 0;

  void openSocket() {
    udp.stop();
    udpOpen = udp.beginMulticast(IPAddress(239, 0, 0, 1), orion::kPort);
  }

  void conduct(Ms now) {
    bool stepped = false;
    eachNewFrame(lastFrameId, [&](const orion::Frame& f) {
      lastFrame = f;
      const uint32_t t0 = micros();
      engine.last = conductor->step(f);
      engine.stepUs.add(micros() - t0);
      const orion::Conductor::Debug d = conductor->debug();
      stepNotes[f.id % 128] = {f.id, (uint8_t)engine.last.section, d.kickActivity, d.lowRel, d.allRel};
      stepped = true;
    });
    if (!stepped) return;
    const orion::Score& s = engine.last;
    engine.player.acceptOwn(s);
    // Mic fallback (Auto when hub is silent) or forced mic (audioMode == 2).
    orion_music::Packet mpkt = {};
    bool sendMusic = false;
    const bool allowMic = (musicState.audioMode == 2) || (musicState.audioMode == 0 && !musicState.hubActive(now));
    if (allowMic) {
      const float dt = lastMicMs ? fminf((float)(now - lastMicMs) * 0.001f, 0.1f) : 0.023f;
      lastMicMs = now;
      mpkt = micAnalyzer.step(lastFrame.raw, lastFrame.volume, now, dt);
      musicState.accept(mpkt, now);
      sendMusic = true;
    }
    if (!udpOpen) return;
    uint8_t buf[orion::kMaxPacket];
    const size_t n = orion::encode(s, buf, sizeof buf);
    for (Subscriber& sub : subs) {
      if (!sub.used) continue;
      if (elapsed(now, sub.lastJoin) > (int32_t)orion::kSubscriberExpiryMs) { sub.used = false; continue; }
      if (udp.beginPacket(sub.ip, sub.port)) {
        udp.write(buf, n);
        if (udp.endPacket()) { sent++; } else { sendFailures++; }
      } else {
        sendFailures++;
      }
      if (sendMusic && udp.beginPacket(sub.ip, sub.port)) {
        udp.write((const uint8_t*)&mpkt, sizeof(mpkt));
        udp.endPacket();
      }
    }
  }

  void subscribe(IPAddress ip, uint16_t port, Ms now) {
    Subscriber* slot = nullptr;
    for (Subscriber& s : subs)
      if (s.used && s.ip == ip) { slot = &s; break; }
    if (!slot)
      for (Subscriber& s : subs)
        if (!s.used || elapsed(now, s.lastJoin) > (int32_t)orion::kSubscriberExpiryMs) { slot = &s; break; }
    if (!slot) return;
    slot->ip = ip;
    slot->port = port;
    slot->lastJoin = now;
    slot->used = true;
  }

  void follow(const uint8_t* buf, size_t len, Ms now) {
    orion::Score s;
    if (!orion::decode(buf, len, s)) { bad++; return; }
    if (haveRx) {
      const uint32_t gap = (uint32_t)elapsed(now, lastRx);
      size_t b = 0;
      while (b < 8 && gap >= kGapEdges[b]) b++;
      gapHist[b]++;
      if (gap > gapMax) gapMax = gap;
    }
    haveRx = true;
    lastRx = now;
    const uint32_t before = engine.player.stats(now).received;
    engine.player.accept(s, now);
    bool accepted = engine.player.stats(now).received != before;
    if (!accepted && elapsed(now, lastAccept) > 3000) {
      // Scores keep arriving but none is newer: a conductor that restarted into the same epoch with
      // a lower sequence number. Start over from this one.
      engine.player = orion::Player();
      engine.player.accept(s, now);
      accepted = true;
    }
    if (accepted) {
      lastAccept = now;
      engine.last = s;
    }
  }

  void receive(Ms now) {
    uint8_t buf[orion::kMaxPacket];
    for (int n = 0; n < 8; n++) {
      const int len = udp.parsePacket();
      if (len <= 0) return;
      const IPAddress from = udp.remoteIP();
      const uint16_t port = udp.remotePort();
      if (len > (int)sizeof buf) { udp.flush(); continue; }
      udp.read(buf, sizeof buf);
      if (orion_music::isPacket(buf, (size_t)len)) {
        orion_music::Packet mpkt;
        memcpy(&mpkt, buf, sizeof(mpkt));
        musicState.accept(mpkt, now);
        continue;
      }
      switch (orion::classify(buf, len)) {
        case orion::Packet::Score:
          if (!conductor) follow(buf, len, now);
          break;
        case orion::Packet::Join:
          if (conductor) subscribe(from, port, now);
          break;
        case orion::Packet::Beacon:
          if (conductor || !orion::decodeBeacon(buf, len, beaconEpoch)) break;
          if (!haveConductor || !(from == conductorIp)) nextJoin = now;
          conductorIp = from;
          haveConductor = true;
          lastBeacon = now;
          break;
        default:
          break;
      }
    }
  }

  void announce(Ms now) {
    uint8_t buf[orion::kMaxPacket];
    if (conductor) {
      if (elapsed(now, nextBeacon) < 0) return;
      nextBeacon = now + orion::kBeaconMs;
      const size_t n = orion::encodeBeacon(conductor->score().epoch, buf, sizeof buf);
      if (udp.beginMulticastPacket()) {
        udp.write(buf, n);
        udp.endPacket();
      }
    } else if (haveConductor && elapsed(now, engine.renderedAt) < 3000 && elapsed(now, nextJoin) >= 0) {
      // Join only while Orion Party draws here: the conductor then stops streaming to this
      // controller once its subscription expires, instead of sending 43 Scores a second all day.
      nextJoin = now + orion::kJoinMs;
      const size_t n = orion::encodeJoin(buf, sizeof buf);
      if (udp.beginPacket(conductorIp, orion::kPort)) {
        udp.write(buf, n);
        udp.endPacket();
      }
    }
  }

  void loadRoom() {
    File f = WLED_FS.open("/orion-room.json", "r");
    if (!f) return;
    const size_t n = f.size();
    char* text = (char*)malloc(n + 1);
    if (text) {
      const size_t got = f.readBytes(text, n);
      engine.room.parse(text, got);
      free(text);
    }
    f.close();
  }

  void writeState(AsyncWebServerRequest* request) {
    const Ms now = millis();
    const orion::Player::Stats st = engine.player.stats(now);
    const orion::Moment m = engine.player.moment(now, 0);
    const orion::Score s = engine.last;
    AsyncResponseStream* out = request->beginResponseStream("application/json");
    out->printf("{\"role\":\"%s\",\"epoch\":%u,\"seq\":%u,\"received\":%u,\"gaps\":%u,\"offsetMs\":%d,\"ageMs\":%u,"
                "\"millis\":%u,\"beat\":%.4f,\"bpm\":%.2f,\"conf\":%u,\"bar\":%d,\"section\":%u,\"look\":%u,\"palette\":%u,"
                "\"leds\":%u,\"lead\":%d,\"frame\":%u,",
                conductor ? "conductor" : "follower", s.epoch, s.seq, st.received, st.gaps, (int)st.offsetMs,
                st.ageMs, now, m.beat, 60.0f / m.spb, s.grid.conf, (int)m.bar, (unsigned)m.section, m.look,
                m.palette, (unsigned)engine.room.size(), engine.leadMs, lastFrameId);
    if (conductor) {
      const orion::Conductor::Debug d = conductor->debug();
      out->printf("\"volume\":%.1f,\"low\":%u,\"mid\":%u,\"high\":%u,\"level\":%u,\"raw\":[", lastFrame.volume, s.low, s.mid,
                  s.high, s.level);
      for (int b = 0; b < orion::kBands; b++) out->printf("%s%.0f", b ? "," : "", lastFrame.raw[b]);
      out->printf("],\"sent\":%u,\"sendFail\":%u,\"analysis\":{\"onset\":%.3f,\"bpm\":%.2f,\"tempoStrength\":%.3f},"
                  "\"subscribers\":[", sent, sendFailures, d.onset, d.bpm, d.tempoStrength);
      bool first = true;
      for (const Subscriber& sub : subs) {
        if (!sub.used) continue;
        out->printf("%s{\"ip\":\"%s\",\"ageMs\":%u}", first ? "" : ",", sub.ip.toString().c_str(), now - sub.lastJoin);
        first = false;
      }
      out->print("],");
    } else {
      if (haveConductor)
        out->printf("\"conductor\":\"%s\",\"beaconEpoch\":%u,\"beaconAgeMs\":%u,", conductorIp.toString().c_str(),
                    beaconEpoch, now - lastBeacon);
      else
        out->print("\"conductor\":null,");
      out->printf("\"bad\":%u,\"gapMaxMs\":%u,\"arrival\":[", bad, gapMax);
      for (int b = 0; b < 9; b++) out->printf("%s%u", b ? "," : "", gapHist[b]);
      out->print("],");
    }
    out->printf("\"stepUs\":{\"last\":%u,\"avg\":%.0f,\"max\":%u},\"renderUs\":{\"last\":%u,\"avg\":%.0f,\"max\":%u},"
                "\"loopMaxMs\":%u,\"music\":{\"hub\":%s,\"playing\":%s,\"audioMode\":%u,\"ageMs\":%d,\"bass\":%d,\"mid\":%d,\"air\":%d}}",
                engine.stepUs.last, engine.stepUs.avg, engine.stepUs.max, engine.renderUs.last,
                engine.renderUs.avg, engine.renderUs.max, loopMax,
                musicState.hubActive(now) ? "true" : "false",
                musicState.playing ? "true" : "false",
                (unsigned)musicState.audioMode,
                musicState.hasPkt ? (int)(int32_t)(now - musicState.lastPktMs) : -1,
                (int)(musicState.visBass * 100.0f + 0.5f),
                (int)(musicState.visMid * 100.0f + 0.5f),
                (int)(musicState.visAir * 100.0f + 0.5f));
    request->send(out);
    engine.stepUs.max = engine.renderUs.max = loopMax = 0;
  }

 public:
  void setup() override {
    musicState.init();
    musicInited = true;
    strip.addEffect(255, &mode_orion_aurora, _data_FX_MODE_ORION_AURORA);
    strip.addEffect(255, &mode_orion_party, _data_FX_MODE_ORION_PARTY);
    strip.addEffect(255, &mode_orion_fireplace, _data_FX_MODE_ORION_FIREPLACE);
    strip.addEffect(255, &mode_orion_music, _data_FX_MODE_ORION_MUSIC);
    loadRoom();
  }

  // readFromConfig() gets the whole "um" object of cfg.json (cfg.cpp passes doc["um"] to every
  // usermod), so another usermod's settings can be read here, whatever order they load in.
  bool readFromConfig(JsonObject& root) override {
    conductorRole = ((root["AudioReactive"]["sync"]["mode"] | 0) & 1) != 0;
    return true;
  }

  void readFromJsonState(JsonObject& root) override {
    JsonObject o = root["orion"];
    if (!o.isNull() && o["lead"].is<int>()) engine.leadMs = constrain(o["lead"].as<int>(), 0, 500);
  }

  void connected() override {
    openSocket();
    if (routed) return;
    server.on(F("/orion/trace"), HTTP_GET, serveTrace);
    server.on(F("/orion/state"), HTTP_GET, [this](AsyncWebServerRequest* request) { writeState(request); });
    routed = true;
  }

  void onUpdateBegin(bool init) override {
    if (init) {
      udp.stop();
      udpOpen = false;
    } else if (WiFi.status() == WL_CONNECTED) {
      openSocket();
    }
  }

  void addToJsonInfo(JsonObject& root) override {
    JsonObject user = root["u"];
    if (user.isNull()) user = root.createNestedObject("u");
    JsonArray row = user.createNestedArray(F("Orion"));
    char text[48];
    if (conductor) {
      int followers = 0;
      for (const Subscriber& sub : subs) followers += sub.used;
      snprintf(text, sizeof text, "conductor, %d followers", followers);
    } else if (engine.player.hasScore()) {
      snprintf(text, sizeof text, "follower, Score %u ms old", engine.player.stats(millis()).ageMs);
    } else {
      snprintf(text, sizeof text, "follower, no conductor");
    }
    row.add(String(text));
  }

  void loop() override {
    const Ms now = millis();
    if (conductorRole != (conductor != nullptr)) {
      delete conductor;
      conductor = conductorRole ? new orion::Conductor(hw_random8()) : nullptr;
    }
    if (conductor) conduct(now);
    traceAudio();                                      // after the conductor, so its notes are in
    if (now == lastPoll) return;                       // the UDP socket needs no polling faster than 1 kHz
    if (elapsed(now, lastLoop) > (int32_t)loopMax) loopMax = elapsed(now, lastLoop);
    lastLoop = lastPoll = now;
    if (udpOpen) {
      receive(now);
      announce(now);
    }
  }
};

static OrionUsermod orionUsermod;
REGISTER_USERMOD(orionUsermod);
