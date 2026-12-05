// orion-hub: clean 60 Hz digital audio analyzer for Orion Music (fx 171).
//
// Reads stereo PCM directly from Squeezelite's visualiser shared memory (~170 ms before the
// soundbar plays it), computes 12 log-spaced pink-compensated FFT bands (35 Hz..10.5 kHz) plus
// 3 positive spectral-flux onset detectors, applies true zero-phase Gaussian lookahead centered
// on the heard audio timeline, and unicasts 24-byte OM1 packets to the living-room controllers.
//
// When Squeezelite is idle, no packets are sent and WLED-LVR1 automatically falls back to its
// microphone so TV, Bluetooth, and AirPlay continue driving the same four effects seamlessly.
//
//   orion-hub --targets IP,IP,... [--delay-ms 170] [--shm /squeezelite-...]
#include <arpa/inet.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <complex>
#include <deque>
#include <string>
#include <vector>

#include "../core/wire.h"
#include "../music.h"

namespace {

constexpr int kVisBuf = 16384;
struct VisShm {
  pthread_rwlock_t rwlock;
  uint32_t buf_size;
  uint32_t buf_index;
  bool running;
  uint32_t rate;
  time_t updated;
  int16_t buffer[kVisBuf];
};

double nowSec() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

constexpr int kFftN = 1024;
constexpr int kHop = 256;
constexpr int kBands = orion_music::kBands;

constexpr float kBandEdges[kBands][2] = {
    {35, 68},     {68, 115},    {115, 185},   {185, 295},
    {295, 470},   {470, 740},   {740, 1180},  {1180, 1880},
    {1880, 3000}, {3000, 4800}, {4800, 7200}, {7200, 10500},
};

constexpr float kSigmas[kBands] = {
    0.038f, 0.036f, 0.042f, 0.050f, 0.058f, 0.062f,
    0.060f, 0.052f, 0.046f, 0.042f, 0.038f, 0.040f,
};

struct HopFrame {
  double ts;
  float bands[kBands];
  float flux[3];
};

void fft1024(std::complex<double>* a) {
  for (int i = 1, j = 0; i < kFftN; i++) {
    int bit = kFftN >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) std::swap(a[i], a[j]);
  }
  for (int len = 2; len <= kFftN; len <<= 1) {
    const std::complex<double> w = std::polar(1.0, -2.0 * M_PI / len);
    for (int i = 0; i < kFftN; i += len) {
      std::complex<double> wn = 1.0;
      for (int j = 0; j < len / 2; j++) {
        const std::complex<double> u = a[i + j];
        const std::complex<double> v = a[i + j + len / 2] * wn;
        a[i + j] = u + v;
        a[i + j + len / 2] = u - v;
        wn *= w;
      }
    }
  }
}

std::vector<sockaddr_in> parseTargets(const char* list) {
  std::vector<sockaddr_in> out;
  std::string s = list;
  size_t at = 0;
  while (at <= s.size()) {
    const size_t comma = s.find(',', at);
    const std::string ip = s.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(orion::kPort);
    if (inet_pton(AF_INET, ip.c_str(), &a.sin_addr) == 1) out.push_back(a);
    if (comma == std::string::npos) break;
    at = comma + 1;
  }
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  const char* targets = nullptr;
  const char* shmPath = "/squeezelite-bc:24:11:a8:9c:62";
  double delayMs = 165.0;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string k = argv[i];
    if (k == "--targets") targets = argv[i + 1];
    else if (k == "--delay-ms") delayMs = atof(argv[i + 1]);
    else if (k == "--shm") shmPath = argv[i + 1];
  }
  if (!targets) {
    fprintf(stderr, "usage: orion-hub --targets IP,IP [--delay-ms MS] [--shm PATH]\n");
    return 2;
  }
  const std::vector<sockaddr_in> to = parseTargets(targets);
  const int sock = socket(AF_INET, SOCK_DGRAM, 0);

  VisShm* vis = nullptr;
  while (!vis) {
    const int fd = shm_open(shmPath, O_RDWR, 0);
    if (fd >= 0) {
      void* p = mmap(nullptr, sizeof(VisShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (p != MAP_FAILED) vis = (VisShm*)p;
      close(fd);
    }
    if (!vis) {
      fprintf(stderr, "waiting for %s (squeezelite -v)\n", shmPath);
      sleep(5);
    }
  }

  double hann[kFftN];
  for (int i = 0; i < kFftN; i++) hann[i] = 0.5 - 0.5 * cos(2.0 * M_PI * i / (kFftN - 1));

  int binRange[kBands][2] = {};
  float pinkGain[kBands] = {};
  double cachedRate = 0.0;
  auto rebuildBins = [&](double monoRate) {
    cachedRate = monoRate;
    for (int k = 0; k < kBands; k++) {
      int b0 = std::max(1, (int)floor(kBandEdges[k][0] * kFftN / monoRate));
      int b1 = std::min(kFftN / 2 - 1, (int)ceil(kBandEdges[k][1] * kFftN / monoRate));
      if (b1 < b0) b1 = b0;
      binRange[k][0] = b0;
      binRange[k][1] = b1;
      const double fc = sqrt((double)kBandEdges[k][0] * (double)kBandEdges[k][1]);
      pinkGain[k] = (float)pow(fc / 90.0, 0.58);
    }
  };
  rebuildBins(22050.0);

  std::vector<float> pcm;
  pcm.reserve(8192);
  std::deque<HopFrame> ring;
  float prevLog[kFftN / 2] = {};
  bool hasPrevLog = false;

  float peak[kBands], floorv[kBands];
  for (int k = 0; k < kBands; k++) peak[k] = 0.35f, floorv[k] = 0.04f;
  float fluxAvg[3] = {0.08f, 0.08f, 0.06f};
  double lastFire[3] = {0, 0, 0};

  uint32_t idx = vis->buf_index;
  int16_t chunk[kVisBuf];
  double lastData = -10.0, lastTick = nowSec(), lastReport = lastTick;
  uint16_t seq = 0;
  uint32_t sent = 0, failed = 0, ticks = 0;
  const double delaySec = delayMs * 0.001;
  orion_music::MotionClock motionClock;
  motionClock.init();

  while (true) {
    usleep(16000);  // ~62 Hz tick
    const double now = nowSec();
    const float dt = (float)std::min(0.05, std::max(0.001, now - lastTick));
    lastTick = now;

    int n = 0;
    double rate = 44100.0;
    if (pthread_rwlock_rdlock(&vis->rwlock) == 0) {
      const uint32_t end = vis->buf_index;
      rate = vis->rate ? (double)vis->rate : 44100.0;
      if (vis->running && end != idx) {
        for (uint32_t i = idx; i != end; i = (i + 1) % kVisBuf) chunk[n++] = vis->buffer[i];
        idx = end;
      }
      pthread_rwlock_unlock(&vis->rwlock);
    }

    if (n >= 4) {
      lastData = now;
      const double monoRate = rate * 0.5;
      if (fabs(monoRate - cachedRate) > 1.0) {
        rebuildBins(monoRate);
        hasPrevLog = false;
      }
      const int m = n / 4;  // 2 stereo frames -> 1 averaged mono sample
      for (int i = 0; i < m; i++) {
        const float s = (chunk[4 * i] + chunk[4 * i + 1] + chunk[4 * i + 2] + chunk[4 * i + 3]) * (0.25f / 32768.0f);
        pcm.push_back(s);
      }
      const int nHops = (int)pcm.size() >= kFftN ? ((int)pcm.size() - kFftN) / kHop + 1 : 0;
      for (int h = 0; h < nHops; h++) {
        double mean = 0.0;
        const int off = h * kHop;
        for (int i = 0; i < kFftN; i++) mean += pcm[off + i];
        mean /= kFftN;
        std::complex<double> a[kFftN];
        for (int i = 0; i < kFftN; i++) a[i] = (pcm[off + i] - mean) * hann[i];
        fft1024(a);

        float spec[kFftN / 2];
        float posDiff[kFftN / 2];
        for (int b = 1; b < kFftN / 2; b++) {
          spec[b] = (float)(std::abs(a[b]) / (kFftN * 0.25));
          const float ls = log1pf(spec[b] * 32.0f);
          posDiff[b] = hasPrevLog && ls > prevLog[b] ? (ls - prevLog[b]) : 0.0f;
          prevLog[b] = ls;
        }
        hasPrevLog = true;

        HopFrame hf = {};
        const double hopDt = (nHops - 1 - h) * (kHop / monoRate) + (kFftN * 0.5 / monoRate);
        hf.ts = now - hopDt;
        for (int k = 0; k < kBands; k++) {
          double sum2 = 0.0;
          const int b0 = binRange[k][0], b1 = binRange[k][1];
          for (int b = b0; b <= b1; b++) sum2 += (double)spec[b] * (double)spec[b];
          const float rms = (float)sqrt(sum2 / (b1 - b0 + 1));
          hf.bands[k] = log1pf(rms * pinkGain[k] * 22.0f);
        }
        // 3-voice spectral flux: bass (bands 0..2), vocal/mid (bands 4..7), air/spark (bands 9..11)
        const int vBins[3][2] = {
            {binRange[0][0], binRange[2][1]},
            {binRange[4][0], binRange[7][1]},
            {binRange[9][0], binRange[11][1]},
        };
        const float vGain[3] = {1.0f, 2.3f, 4.8f};
        for (int v = 0; v < 3; v++) {
          float s = 0.0f;
          for (int b = vBins[v][0]; b <= vBins[v][1]; b++) s += posDiff[b];
          hf.flux[v] = (s / std::max(1, vBins[v][1] - vBins[v][0] + 1)) * vGain[v];
        }
        ring.push_back(hf);
        while (ring.size() > 140) ring.pop_front();
      }
      if (nHops > 0) pcm.erase(pcm.begin(), pcm.begin() + nHops * kHop);
      if (pcm.size() > 4096) pcm.erase(pcm.begin(), pcm.end() - kFftN);
    }

    const bool playing = (now - lastData) < 0.55;
    if (playing && ring.size() >= 4) {
      // Zero-phase Gaussian lookahead centered at exact heard audio timestamp
      const double target = now - delaySec;
      const double onsetTarget = now - std::max(0.0, delaySec - 0.025);
      float raw[kBands] = {};
      float wSum[kBands] = {};
      float flux[3] = {};
      float fwSum = 0.0f;

      for (const HopFrame& hf : ring) {
        const float d = (float)(hf.ts - target);
        if (fabsf(d) <= 0.20f) {
          for (int k = 0; k < kBands; k++) {
            const float x = d / kSigmas[k];
            const float w = expf(-0.5f * x * x);
            raw[k] += w * hf.bands[k];
            wSum[k] += w;
          }
        }
        const float df = (float)(hf.ts - onsetTarget);
        if (fabsf(df) <= 0.07f) {
          const float wf = expf(-0.5f * (df / 0.022f) * (df / 0.022f));
          flux[0] += wf * hf.flux[0];
          flux[1] += wf * hf.flux[1];
          flux[2] += wf * hf.flux[2];
          fwSum += wf;
        }
      }

      orion_music::Packet pkt = {};
      pkt.magic[0] = 'O';
      pkt.magic[1] = 'M';
      pkt.magic[2] = 2;
      pkt.flags = 3;  // playing + fromHub
      pkt.seq = ++seq;
      pkt.seed = (uint16_t)((uint32_t)seq * 2654435761u >> 16);

      const float aUp = 1.0f - expf(-dt / 0.35f);
      const float aDn = 1.0f - expf(-dt / 3.80f);
      const float aFlDn = 1.0f - expf(-dt / 0.50f);
      const float aFlUp = 1.0f - expf(-dt / 2.80f);

      for (int k = 0; k < kBands; k++) {
        const float r = wSum[k] > 1e-6f ? raw[k] / wSum[k] : 0.0f;
        peak[k] += (r - peak[k]) * (r > peak[k] ? aUp : aDn);
        floorv[k] += (r - floorv[k]) * (r < floorv[k] ? aFlDn : aFlUp);
        const float span = fmaxf(peak[k] - floorv[k], 0.22f);
        const float nrm = orion_music::clamp01((r - floorv[k]) / span) * orion_music::clamp01(r / 0.10f);
        const float shaped = powf(nrm, 1.65f);
        pkt.bands[k] = (uint8_t)(orion_music::clamp01(shaped) * 255.0f + 0.5f);
      }

      if (fwSum > 1e-6f) {
        const float aF = 1.0f - expf(-dt / 1.40f);
        const double cool[3] = {0.28, 0.26, 0.22};
        const float mult[3] = {1.65f, 1.55f, 1.65f};
        const float minF[3] = {0.045f, 0.055f, 0.045f};
        for (int v = 0; v < 3; v++) {
          const float fv = flux[v] / fwSum;
          fluxAvg[v] += (fv - fluxAvg[v]) * aF;
          const float thr = fmaxf(minF[v], fluxAvg[v] * mult[v]);
          if (fv > thr && (now - lastFire[v]) >= cool[v]) {
            const float str = orion_music::clamp01((fv - thr) / fmaxf(thr * 1.4f, 0.06f) + 0.38f);
            pkt.onsets[v] = (uint8_t)(str * 255.0f + 0.5f);
            lastFire[v] = now;
          }
        }
      }

      motionClock.step(dt, true, pkt.bands);
      motionClock.pack(pkt);

      for (const sockaddr_in& a : to) {
        if (sendto(sock, &pkt, sizeof(pkt), 0, (const sockaddr*)&a, sizeof(a)) == (ssize_t)sizeof(pkt)) sent++;
        else failed++;
      }
      ticks++;
    }

    if (now - lastReport >= 10.0) {
      printf("ticks %u sent %u failed %u playing %d rate %.0f\n", ticks, sent, failed, playing ? 1 : 0, rate);
      fflush(stdout);
      ticks = sent = failed = 0;
      lastReport = now;
    }
  }
}
