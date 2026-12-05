#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "core/room.h"
#include "core/types.h"

namespace orion_music {

constexpr int kBands = 12;
constexpr int kMaxRipples = 10;

// 32-byte UDP packet ('O','M',2) sent at ~60 Hz by orion-hub (digital 165 ms lookahead)
// or by LVR1 (microphone fallback when Music Assistant is idle). Carries shared room clocks
// so Kinetic Arcs, Liquid Aurora, Spatial Prism, and Auto palette stay phase-locked across all 4 strips.
struct __attribute__((packed)) Packet {
  uint8_t magic[3];     // 'O', 'M', 2
  uint8_t flags;        // bit 0: playing, bit 1: fromHub
  uint16_t seq;         // incrementing sequence
  uint16_t seed;        // deterministic onset seed for synchronized ripples
  uint8_t bands[12];    // 0..255 log-spaced pink-compensated perceptual bands (35 Hz..10.5 kHz)
  uint8_t onsets[3];    // 0..255 onset triggers [bass, mid, high] (nonzero only on trigger frame)
  uint8_t pad;
  uint16_t orbitPosQ;   // [0, 1) -> 0..65535 (Kinetic Arcs room orbit position)
  int16_t orbitVelQ;    // turns/s * 10000 (signed smooth pendulum velocity)
  uint16_t flowQ;       // [0, 256) -> 0..65535 (Liquid Aurora / sway clock)
  uint16_t moodQ;       // [0, kNumPalettes) -> 0..65535 (Auto palette cycle phase)
};
static_assert(sizeof(Packet) == 32, "OM2 packet must be 32 bytes");

inline bool isPacket(const uint8_t* buf, size_t len) {
  return len == sizeof(Packet) && buf[0] == 'O' && buf[1] == 'M' && buf[2] == 2;
}

struct Rgbw {
  float r, g, b, w;
};

inline Rgbw operator+(Rgbw a, Rgbw b) { return {a.r + b.r, a.g + b.g, a.b + b.b, a.w + b.w}; }
inline Rgbw operator*(Rgbw a, float k) { return {a.r * k, a.g * k, a.b * k, a.w * k}; }
inline Rgbw mix(Rgbw a, Rgbw b, float t) {
  return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.w + (b.w - a.w) * t};
}
inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
inline float smoothstep(float e0, float e1, float x) {
  const float t = clamp01((x - e0) / (e1 - e0));
  return t * t * (3.0f - 2.0f * t);
}
// Fast smooth Gaussian-like kernel (exact 0 beyond |x|>=2.5, zero expf cost on ESP32).
inline float fastGauss(float x2) {
  if (x2 >= 6.0f) return 0.0f;
  const float a = 1.0f - x2 * (1.0f / 6.0f);
  const float a2 = a * a;
  return a2 * a2;
}

// Curated SK6812 linear-calibrated palettes (G scaled for SK6812 ~2.8x green efficiency).
// Every palette works across all four effects: Spatial Prism, Kinetic Arcs, Liquid Aurora, Ripples.
struct Palette {
  Rgbw bg;     // deep negative space / dark water / night sky
  Rgbw c1;     // primary (low-end prism / bass arc / aurora base / bass ripple)
  Rgbw c2;     // secondary (mid prism / vocal arc / aurora veil / vocal ripple)
  Rgbw c3;     // high / crest (upper prism / aurora crest / alt bloom)
  Rgbw pearl;  // luminous accent sheen (leading tip / ridge shimmer / sparkle drop)
};

constexpr int kNumPalettes = 15;

static const Palette kPalettes[kNumPalettes] = {
    // 1. Prism Sunset: midnight indigo + full ruby/amber/rose/violet/sapphire/aqua spectrum
    {{0.006f, 0.012f, 0.055f, 0.0f},
     {0.940f, 0.068f, 0.010f, 0.0f},
     {0.840f, 0.036f, 0.280f, 0.0f},
     {0.080f, 0.095f, 0.880f, 0.0f},
     {0.080f, 0.310f, 0.560f, 0.045f}},
    // 2. Arctic Boreal: midnight sky + boreal teal + aurora violet + rose-magenta + aqua pearl
    {{0.008f, 0.015f, 0.068f, 0.0f},
     {0.005f, 0.215f, 0.260f, 0.0f},
     {0.420f, 0.028f, 0.640f, 0.0f},
     {0.820f, 0.055f, 0.300f, 0.0f},
     {0.120f, 0.295f, 0.380f, 0.050f}},
    // 3. Twilight Amber: obsidian sapphire + cobalt + molten sunset amber-coral + champagne
    {{0.006f, 0.012f, 0.055f, 0.0f},
     {0.025f, 0.140f, 0.900f, 0.0f},
     {0.920f, 0.105f, 0.008f, 0.0f},
     {0.780f, 0.055f, 0.180f, 0.0f},
     {0.850f, 0.210f, 0.065f, 0.050f}},
    // 4. Lagoon Sunset: abyssal teal + seafoam + terracotta coral + deep cobalt + sunlit mist
    {{0.004f, 0.024f, 0.052f, 0.0f},
     {0.012f, 0.300f, 0.580f, 0.0f},
     {0.900f, 0.088f, 0.014f, 0.0f},
     {0.030f, 0.140f, 0.840f, 0.0f},
     {0.780f, 0.220f, 0.085f, 0.045f}},
    // 5. Ember Hearth: deep mahogany wine + ember red + hearth amber + rose-copper + candle gold
    {{0.042f, 0.004f, 0.014f, 0.0f},
     {0.920f, 0.032f, 0.010f, 0.0f},
     {0.940f, 0.110f, 0.004f, 0.0f},
     {0.760f, 0.052f, 0.120f, 0.0f},
     {0.880f, 0.185f, 0.028f, 0.040f}},
    // 6. Ultraviolet Rose: obsidian plum + royal violet + electric rose-coral + magenta + pearl
    {{0.028f, 0.004f, 0.048f, 0.0f},
     {0.380f, 0.020f, 0.900f, 0.0f},
     {0.900f, 0.048f, 0.240f, 0.0f},
     {0.780f, 0.030f, 0.580f, 0.0f},
     {0.840f, 0.180f, 0.130f, 0.050f}},
    // 7. Bioluminescent: dark abyssal ocean + sunset coral + electric aqua + sea-violet + ice pearl
    {{0.004f, 0.016f, 0.058f, 0.0f},
     {0.840f, 0.082f, 0.018f, 0.0f},
     {0.008f, 0.300f, 0.560f, 0.0f},
     {0.420f, 0.025f, 0.780f, 0.0f},
     {0.140f, 0.310f, 0.440f, 0.060f}},
    // 8. Emerald Forest: deep pine + lush emerald + jade-teal + sunlit gold + warm ivory
    {{0.002f, 0.022f, 0.008f, 0.0f},
     {0.008f, 0.285f, 0.045f, 0.0f},
     {0.012f, 0.310f, 0.165f, 0.0f},
     {0.760f, 0.235f, 0.006f, 0.0f},
     {0.620f, 0.250f, 0.045f, 0.075f}},
    // 9. Deep Ocean: abyssal navy + marine sapphire + cerulean + electric aqua + seafoam ice
    {{0.002f, 0.012f, 0.055f, 0.0f},
     {0.006f, 0.045f, 0.920f, 0.0f},
     {0.006f, 0.195f, 0.880f, 0.0f},
     {0.008f, 0.340f, 0.560f, 0.0f},
     {0.140f, 0.320f, 0.420f, 0.065f}},
    // 10. Golden Hour: warm umber + molten copper + honey gold + amber cream + warm incandescent
    {{0.028f, 0.008f, 0.001f, 0.004f},
     {0.920f, 0.085f, 0.003f, 0.0f},
     {0.940f, 0.215f, 0.003f, 0.0f},
     {0.880f, 0.270f, 0.020f, 0.045f},
     {0.680f, 0.240f, 0.040f, 0.140f}},
    // 11. Arctic Glacier: midnight ice + glacier blue + frost cyan + mint ice + snow crystal
    {{0.004f, 0.016f, 0.045f, 0.004f},
     {0.025f, 0.145f, 0.840f, 0.0f},
     {0.040f, 0.295f, 0.680f, 0.020f},
     {0.180f, 0.315f, 0.460f, 0.080f},
     {0.420f, 0.340f, 0.440f, 0.180f}},
    // 12. Citrus Lime: jungle shadow + electric emerald-lime + mint-cyan + tangerine + sunlit gold
    {{0.004f, 0.022f, 0.010f, 0.0f},
     {0.180f, 0.335f, 0.008f, 0.0f},
     {0.010f, 0.330f, 0.240f, 0.0f},
     {0.940f, 0.145f, 0.004f, 0.0f},
     {0.900f, 0.275f, 0.015f, 0.045f}},
    // 13. Desert Canyon: dark sienna + burnt terracotta + warm ochre + oasis turquoise + sandstone
    {{0.026f, 0.007f, 0.004f, 0.0f},
     {0.920f, 0.055f, 0.006f, 0.0f},
     {0.920f, 0.185f, 0.008f, 0.0f},
     {0.010f, 0.295f, 0.380f, 0.0f},
     {0.820f, 0.250f, 0.065f, 0.070f}},
    // 14. Warm Candlelight: dark cocoa + hearth amber + soft honey + tungsten + pure warm white
    {{0.024f, 0.006f, 0.001f, 0.004f},
     {0.880f, 0.088f, 0.002f, 0.010f},
     {0.820f, 0.175f, 0.006f, 0.055f},
     {0.580f, 0.190f, 0.025f, 0.160f},
     {0.420f, 0.180f, 0.040f, 0.280f}},
    // 15. Crimson Gold: deep burgundy + bold ruby red + scarlet orange + liquid gold + champagne
    {{0.036f, 0.002f, 0.002f, 0.0f},
     {0.960f, 0.014f, 0.004f, 0.0f},
     {0.960f, 0.082f, 0.004f, 0.0f},
     {0.920f, 0.225f, 0.006f, 0.0f},
     {0.880f, 0.265f, 0.055f, 0.085f}},
};

// Full 12-band stained-glass prism colors (used when palette == Prism Sunset)
static const Rgbw kPrism12[kBands] = {
    {0.92f, 0.025f, 0.030f, 0.000f},  // 0: deep ruby sub
    {0.96f, 0.068f, 0.006f, 0.000f},  // 1: molten ember kick
    {0.95f, 0.125f, 0.004f, 0.000f},  // 2: warm sunset amber
    {0.95f, 0.145f, 0.025f, 0.000f},  // 3: sunset coral
    {0.92f, 0.070f, 0.110f, 0.000f},  // 4: warm rose
    {0.86f, 0.032f, 0.280f, 0.000f},  // 5: electric rose-magenta
    {0.64f, 0.024f, 0.560f, 0.000f},  // 6: royal orchid
    {0.32f, 0.022f, 0.820f, 0.000f},  // 7: deep violet
    {0.10f, 0.048f, 0.920f, 0.000f},  // 8: cobalt indigo
    {0.02f, 0.145f, 0.860f, 0.000f},  // 9: luminous sapphire
    {0.01f, 0.290f, 0.620f, 0.000f},  // 10: electric teal
    {0.08f, 0.340f, 0.560f, 0.050f},  // 11: ice aqua pearl
};

struct Ripple {
  float x, y, vx, vy;
  float age, life;
  float r0, speed, width, amp, ringMix;
  uint8_t colorRole;  // 0=c1, 1=c2, 2=c3, 3=pearl
  bool alive;
};

// Shared motion clock integrated once by the sender (orion-hub or LVR1 mic fallback)
// and transmitted in every OM2 packet so all 4 controllers stay 100% phase-locked.
struct MotionClock {
  double tFlow;
  double tMood;
  float orbitPos;
  float orbitVel;
  float targetDir;
  float dirTimer;
  float visBass;
  float visMid;

  void init() {
    tFlow = 0.0;
    tMood = 0.0;
    orbitPos = 0.0f;
    orbitVel = 0.05f;
    targetDir = 1.0f;
    dirTimer = 0.0f;
    visBass = 0.0f;
    visMid = 0.0f;
  }

  void step(float dt, bool playing, const uint8_t bands[kBands]) {
    const float b0 = bands[0] * (1.0f / 255.0f);
    const float b1 = bands[1] * (1.0f / 255.0f);
    const float b2 = bands[2] * (1.0f / 255.0f);
    const float rawBass = playing ? (0.45f * (0.4f * b0 + 0.4f * b1 + 0.2f * b2) + 0.55f * fmaxf(b0, fmaxf(b1, b2))) : 0.0f;
    const float m4 = bands[4] * (1.0f / 255.0f), m5 = bands[5] * (1.0f / 255.0f);
    const float m6 = bands[6] * (1.0f / 255.0f), m7 = bands[7] * (1.0f / 255.0f);
    const float rawMid = playing ? (0.45f * (0.2f * m4 + 0.3f * m5 + 0.3f * m6 + 0.2f * m7) + 0.55f * fmaxf(fmaxf(m4, m5), fmaxf(m6, m7))) : 0.0f;

    visBass += (rawBass - visBass) * (1.0f - expf(-dt / (rawBass > visBass ? 0.025f : 0.16f)));
    visMid += (rawMid - visMid) * (1.0f - expf(-dt / (rawMid > visMid ? 0.045f : 0.21f)));

    tFlow = fmod(tFlow + dt * (0.14 + (playing ? (0.45 * visBass + 0.28 * visMid) : 0.12)), 256.0);
    tMood = fmod(tMood + dt * (1.0 / 75.0), (double)kNumPalettes);

    dirTimer += dt;
    if (dirTimer >= 16.0f) {
      dirTimer = 0.0f;
      targetDir = -targetDir;
    }
    const float baseOrbit = playing ? (0.045f + 0.14f * visBass + 0.06f * visMid) : 0.038f;
    orbitVel += (targetDir * baseOrbit - orbitVel) * (1.0f - expf(-dt / 0.65f));
    orbitPos += orbitVel * dt;
    orbitPos -= floorf(orbitPos);
  }

  void pack(Packet& pkt) const {
    pkt.orbitPosQ = (uint16_t)(clamp01(orbitPos) * 65535.0f + 0.5f);
    float v = orbitVel * 10000.0f;
    if (v > 32000.0f) v = 32000.0f;
    if (v < -32000.0f) v = -32000.0f;
    pkt.orbitVelQ = (int16_t)(v >= 0.0f ? (v + 0.5f) : (v - 0.5f));
    const double fWrap = fmod(tFlow < 0.0 ? tFlow + 256.0 : tFlow, 256.0);
    pkt.flowQ = (uint16_t)((fWrap / 256.0) * 65535.0 + 0.5);
    const double mWrap = fmod(tMood < 0.0 ? tMood + kNumPalettes : tMood, (double)kNumPalettes);
    pkt.moodQ = (uint16_t)((mWrap / (double)kNumPalettes) * 65535.0 + 0.5);
  }
};

struct MicAnalyzer {
  // Maps AudioReactive's 16 raw bands into our 12 perceptual bands + 3 onset triggers
  // when orion-hub is quiet (TV / Bluetooth / AirPlay fallback on LVR1).
  float peak[kBands];
  float floor[kBands];
  float prev[kBands];
  float fluxAvg[3];
  uint32_t lastFireMs[3];
  uint16_t seq;
  bool primed;
  MotionClock clock;

  void init() {
    for (int i = 0; i < kBands; i++) {
      peak[i] = 0.45f;
      floor[i] = 0.04f;
      prev[i] = 0.0f;
    }
    fluxAvg[0] = fluxAvg[1] = fluxAvg[2] = 0.06f;
    lastFireMs[0] = lastFireMs[1] = lastFireMs[2] = 0;
    seq = 0;
    primed = false;
    clock.init();
  }

  Packet step(const float raw16[16], float volume, uint32_t nowMs, float dt) {
    if (!primed) {
      init();
      primed = true;
    }
    Packet pkt = {};
    pkt.magic[0] = 'O';
    pkt.magic[1] = 'M';
    pkt.magic[2] = 2;
    pkt.seq = ++seq;
    pkt.seed = (uint16_t)(seq * 2654435761u >> 16);

    const bool playing = volume > 2.5f;
    pkt.flags = playing ? 1 : 0;
    if (!playing) {
      clock.step(dt, false, pkt.bands);
      clock.pack(pkt);
      return pkt;
    }

    // Fold 16 AR GEQ channels onto 12 log-spaced perceptual bands with gentle high-end tilt.
    static const uint8_t mapA[kBands] = {0, 1, 2, 3, 4, 6, 8, 10, 12, 13, 14, 15};
    static const uint8_t mapB[kBands] = {0, 1, 2, 3, 5, 7, 9, 11, 12, 13, 14, 15};
    static const float tilt[kBands] = {1.0f, 1.05f, 1.15f, 1.25f, 1.4f, 1.6f, 1.85f, 2.1f, 2.4f, 2.8f, 3.2f, 3.6f};

    const float aUp = 1.0f - expf(-dt / 0.35f);
    const float aDn = 1.0f - expf(-dt / 3.8f);
    const float aFlDn = 1.0f - expf(-dt / 0.50f);
    const float aFlUp = 1.0f - expf(-dt / 2.6f);

    float flux[3] = {0, 0, 0};
    for (int k = 0; k < kBands; k++) {
      const float r = 0.5f * (raw16[mapA[k]] + raw16[mapB[k]]);
      const float val = logf(1.0f + r * tilt[k] * 0.08f);
      const float df = val > prev[k] ? (val - prev[k]) : 0.0f;
      prev[k] = val;
      if (k <= 2) flux[0] += df * 0.333f;
      else if (k <= 7) flux[1] += df * 0.20f;
      else flux[2] += df * 0.25f;

      peak[k] += (val - peak[k]) * (val > peak[k] ? aUp : aDn);
      floor[k] += (val - floor[k]) * (val < floor[k] ? aFlDn : aFlUp);
      const float span = fmaxf(peak[k] - floor[k], 0.24f);
      const float n = clamp01((val - floor[k]) / span) * clamp01(val / 0.12f);
      const float shaped = n * sqrtf(n);
      pkt.bands[k] = (uint8_t)(clamp01(shaped) * 255.0f + 0.5f);
    }

    const float aF = 1.0f - expf(-dt / 1.4f);
    static const uint32_t kCool[3] = {280, 260, 220};
    static const float kMult[3] = {1.65f, 1.55f, 1.65f};
    for (int v = 0; v < 3; v++) {
      fluxAvg[v] += (flux[v] - fluxAvg[v]) * aF;
      const float thr = fmaxf(0.05f, fluxAvg[v] * kMult[v]);
      if (flux[v] > thr && (uint32_t)(nowMs - lastFireMs[v]) >= kCool[v]) {
        const float s = clamp01((flux[v] - thr) / fmaxf(thr * 1.4f, 0.06f) + 0.42f);
        pkt.onsets[v] = (uint8_t)(s * 255.0f + 0.5f);
        lastFireMs[v] = nowMs;
      }
    }
    clock.step(dt, true, pkt.bands);
    clock.pack(pkt);
    return pkt;
  }
};

struct State {
  float targetBands[kBands];
  float visBands[kBands];
  float visBass, visMid, visAir;
  bool playing;
  bool fromHub;
  uint8_t audioMode;    // 0 = Auto (hub + mic fallback), 1 = Digital only (no mic), 2 = Force mic
  uint32_t lastPktMs;
  uint32_t lastHubMs;
  uint16_t lastSeq;
  bool hasPkt;

  // Shared animation state (updated once per strip.now frame across segments)
  uint32_t frameNow;
  bool frameInit;
  double tSway;
  double tFlow;
  double tMood;
  float orbitPos;
  float orbitVel;
  float targetDir;
  float dirTimer;
  float nextIdleDrop;
  uint32_t idleSeed;
  Ripple ripples[kMaxRipples];

  void init() {
    memset(this, 0, sizeof(*this));
    orbitVel = 0.05f;
    targetDir = 1.0f;
    idleSeed = 0x13579BDFu;
  }

  static float hash01(uint32_t s, uint32_t salt) {
    uint32_t h = (s * 0x9E3779B1u) ^ (salt * 0x85EBCA77u);
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    return (float)(h & 0xFFFFu) * (1.0f / 65536.0f);
  }

  void spawnRipple(int voice, float strength, uint32_t seed) {
    int slot = -1;
    for (int i = 0; i < kMaxRipples; i++) {
      if (!ripples[i].alive) { slot = i; break; }
    }
    if (slot < 0) return;
    Ripple& r = ripples[slot];
    r.alive = true;
    r.age = 0.0f;
    const float u1 = hash01(seed, voice * 17 + 1);
    const float u2 = hash01(seed, voice * 17 + 2);
    const float u3 = hash01(seed, voice * 17 + 3);
    const float u4 = hash01(seed, voice * 17 + 4);
    const float u5 = hash01(seed, voice * 17 + 5);
    if (voice == 0) {
      // Bass / kick: wide warm swell near front of living room / TV
      r.x = -3.4f + u1 * 2.6f;
      r.y = -1.3f + u2 * 2.8f;
      r.vx = 0.15f + u3 * 0.30f;
      r.vy = -0.20f + u4 * 0.40f;
      r.life = 1.65f;
      r.r0 = 0.35f;
      r.speed = 2.15f;
      r.width = 0.72f;
      r.amp = 0.60f + 0.40f * strength;
      r.ringMix = 0.65f;
      r.colorRole = (u5 < 0.55f) ? 0 : 2;
    } else if (voice == 1) {
      // Vocal / melody: luminous bloom across ceiling
      r.x = -2.2f + u1 * 5.0f;
      r.y = -2.2f + u2 * 4.4f;
      r.vx = -0.25f + u3 * 0.50f;
      r.vy = -0.25f + u4 * 0.50f;
      r.life = 1.45f;
      r.r0 = 0.28f;
      r.speed = 1.65f;
      r.width = 0.62f;
      r.amp = 0.55f + 0.45f * strength;
      r.ringMix = 0.55f;
      r.colorRole = (u5 < 0.65f) ? 1 : 2;
    } else {
      // Hi-hat / snare sparkle: soft luminous droplet
      r.x = -1.8f + u1 * 5.0f;
      r.y = -2.3f + u2 * 4.6f;
      r.vx = -0.18f + u3 * 0.36f;
      r.vy = -0.18f + u4 * 0.36f;
      r.life = 0.95f;
      r.r0 = 0.22f;
      r.speed = 1.40f;
      r.width = 0.50f;
      r.amp = 0.42f + 0.38f * strength;
      r.ringMix = 0.45f;
      r.colorRole = 3;
    }
  }

  bool hubActive(uint32_t nowMs) {
    if (fromHub && (int32_t)(nowMs - lastHubMs) >= 1000) fromHub = false;
    return fromHub;
  }

  void setAudioMode(uint8_t mode) {
    if (audioMode == mode) return;
    audioMode = mode;
    if (mode == 1 && !fromHub) playing = false;
    if (mode == 2 && fromHub) {
      fromHub = false;
      playing = false;
    }
  }

  void accept(const Packet& pkt, uint32_t nowMs) {
    const bool isHub = (pkt.flags & 2) != 0;
    if (audioMode == 1 && !isHub) return;  // Digital only: ignore mic packets
    if (audioMode == 2 && isHub) return;   // Force mic: ignore hub packets
    if (isHub) {
      fromHub = true;
      lastHubMs = nowMs;
    } else if (audioMode == 0 && hubActive(nowMs)) {
      return;  // hub takes priority while active in Auto mode
    }
    const bool dup = hasPkt && pkt.seq == lastSeq;
    lastSeq = pkt.seq;
    hasPkt = true;
    lastPktMs = nowMs;
    playing = (pkt.flags & 1) != 0;
    for (int k = 0; k < kBands; k++) targetBands[k] = pkt.bands[k] * (1.0f / 255.0f);
    // Lock shared room motion clocks directly to sender so all 4 controllers move as one sculpture.
    orbitPos = (float)pkt.orbitPosQ * (1.0f / 65535.0f);
    orbitVel = (float)pkt.orbitVelQ * 0.0001f;
    tFlow = (double)pkt.flowQ * (256.0 / 65535.0);
    tMood = (double)pkt.moodQ * ((double)kNumPalettes / 65535.0);
    if (!dup && playing) {
      for (int v = 0; v < 3; v++) {
        if (pkt.onsets[v] > 0) spawnRipple(v, pkt.onsets[v] * (1.0f / 255.0f), pkt.seed);
      }
    }
  }

  void stepFrame(uint32_t nowMs, float speedSlider, float intensitySlider) {
    if (!frameInit) {
      frameNow = nowMs;
      frameInit = true;
      return;
    }
    int32_t dtMs = (int32_t)(nowMs - frameNow);
    if (dtMs <= 0) return;
    if (dtMs > 120) dtMs = 120;
    frameNow = nowMs;
    const float dt = (float)dtMs * 0.001f;

    // Expire stale packets after 700 ms (signed diff avoids underflow if accept ran later).
    if (hasPkt && (int32_t)(nowMs - lastPktMs) > 700) playing = false;
    hubActive(nowMs);

    const float aUp = 1.0f - expf(-dt / 0.020f);
    const float aDn = 1.0f - expf(-dt / 0.150f);
    for (int k = 0; k < kBands; k++) {
      const float tgt = playing ? targetBands[k] : 0.0f;
      visBands[k] += (tgt - visBands[k]) * (tgt > visBands[k] ? aUp : aDn);
    }

    // Blend sub-band average with peak band so localized kicks, vocals, and hi-hats punch cleanly.
    const float avgBass = 0.40f * visBands[0] + 0.40f * visBands[1] + 0.20f * visBands[2];
    const float maxBass = fmaxf(visBands[0], fmaxf(visBands[1], visBands[2]));
    const float rawBass = 0.45f * avgBass + 0.55f * maxBass;

    const float avgMid = 0.20f * visBands[4] + 0.30f * visBands[5] + 0.30f * visBands[6] + 0.20f * visBands[7];
    const float maxMid = fmaxf(fmaxf(visBands[4], visBands[5]), fmaxf(visBands[6], visBands[7]));
    const float rawMid = 0.45f * avgMid + 0.55f * maxMid;

    const float avgAir = 0.30f * visBands[9] + 0.40f * visBands[10] + 0.30f * visBands[11];
    const float maxAir = fmaxf(visBands[9], fmaxf(visBands[10], visBands[11]));
    const float rawAir = 0.45f * avgAir + 0.55f * maxAir;

    visBass += (rawBass - visBass) * (1.0f - expf(-dt / (rawBass > visBass ? 0.022f : 0.155f)));
    visMid += (rawMid - visMid) * (1.0f - expf(-dt / (rawMid > visMid ? 0.040f : 0.20f)));
    visAir += (rawAir - visAir) * (1.0f - expf(-dt / (rawAir > visAir ? 0.028f : 0.15f)));

    const float spd = 0.35f + 1.30f * speedSlider;
    const float react = 0.35f + 0.65f * intensitySlider;

    tSway += dt * spd;
    // Only integrate local clocks when no synced packets are arriving (idle / offline drift).
    const bool synced = hasPkt && (int32_t)(nowMs - lastPktMs) <= 250;
    if (!synced) {
      tFlow = fmod(tFlow + dt * spd * (0.14 + (playing ? (0.45 * visBass + 0.28 * visMid) * react : 0.12)), 256.0);
      tMood = fmod(tMood + dt * (1.0 / 75.0), (double)kNumPalettes);
      dirTimer += dt;
      if (dirTimer >= 16.0f) {
        dirTimer = 0.0f;
        targetDir = -targetDir;
      }
      const float baseOrbit = (playing ? (0.045f + (0.14f * visBass + 0.06f * visMid) * react) : 0.038f) * spd;
      orbitVel += (targetDir * baseOrbit - orbitVel) * (1.0f - expf(-dt / 0.65f));
      orbitPos += orbitVel * dt;
      orbitPos -= floorf(orbitPos);
    }

    // Ambient raindrop when paused
    if (!playing) {
      nextIdleDrop -= dt;
      if (nextIdleDrop <= 0.0f) {
        nextIdleDrop = 2.2f;
        idleSeed = idleSeed * 1664525u + 1013904223u;
        spawnRipple(1, 0.45f, idleSeed);
      }
    }

    // Advance active ripples
    for (int i = 0; i < kMaxRipples; i++) {
      Ripple& r = ripples[i];
      if (!r.alive) continue;
      r.age += dt;
      if (r.age >= r.life) {
        r.alive = false;
        continue;
      }
      r.x += r.vx * dt;
      r.y += r.vy * dt;
    }
  }
};

// Build active palette from slider c2 (0=Auto, 1..7=Curated presets, 255=Custom 3 segment colors)
inline Palette resolvePalette(uint8_t palSlider, double tMood, Rgbw custom0, Rgbw custom1, Rgbw custom2) {
  if (palSlider == 255) {
    // Derive coherent dark background & warm pearl from the user's 3 custom colors
    Palette p;
    p.bg = custom0 * 0.08f;
    p.c1 = custom0;
    p.c2 = custom1;
    p.c3 = custom2;
    p.pearl = {
        clamp01(0.45f * custom2.r + 0.40f),
        clamp01(0.45f * custom2.g + 0.14f),
        clamp01(0.45f * custom2.b + 0.10f),
        0.045f,
    };
    return p;
  }
  if (palSlider >= 1 && palSlider <= kNumPalettes) return kPalettes[palSlider - 1];
  // Auto: smoothly crossfade across all curated palettes (~75 s each)
  const float tc = (float)fmod(tMood, (double)kNumPalettes);
  const int i0 = ((int)tc) % kNumPalettes;
  const int i1 = (i0 + 1) % kNumPalettes;
  const float f = smoothstep(0.75f, 1.0f, tc - floorf(tc));
  const Palette& a = kPalettes[i0];
  const Palette& b = kPalettes[i1];
  return {mix(a.bg, b.bg, f), mix(a.c1, b.c1, f), mix(a.c2, b.c2, f), mix(a.c3, b.c3, f), mix(a.pearl, b.pearl, f)};
}

// Compute 12-stop prism spectrum for any palette (uses exact kPrism12 for Prism Sunset).
inline void buildPrism12(uint8_t palSlider, const Palette& pal, Rgbw out[kBands]) {
  if (palSlider == 1) {
    for (int k = 0; k < kBands; k++) out[k] = kPrism12[k];
    return;
  }
  for (int k = 0; k < kBands; k++) {
    const float u = (float)k * (1.0f / 11.0f);
    if (u < 0.35f) out[k] = mix(pal.c1, pal.c2, u * (1.0f / 0.35f));
    else if (u < 0.72f) out[k] = mix(pal.c2, pal.c3, (u - 0.35f) * (1.0f / 0.37f));
    else out[k] = mix(pal.c3, pal.pearl, (u - 0.72f) * (1.0f / 0.28f));
  }
}

}  // namespace orion_music
