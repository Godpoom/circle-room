#include "color_profile.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>

namespace {

const int kSteps = 4096;

// Linear sRGB from the profile connection space (XYZ, D50), Bradford adapted.
const double kFromXyz[9] = {3.1338561, -1.6168667, -0.4906146, -0.9787684, 1.9161415,
                            0.0334540, 0.0719453,  -0.2289914, 1.4052427};

uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
uint32_t be16(const uint8_t* p) { return ((uint32_t)p[0] << 8) | p[1]; }
double s15f16(const uint8_t* p) { return (int32_t)be32(p) / 65536.0; }

double srgbEncode(double l) { return l <= 0.0031308 ? l * 12.92 : 1.055 * std::pow(l, 1 / 2.4) - 0.055; }

// 16-bit linear -> sRGB byte.
const std::vector<uint8_t>& encodeTable() {
  static const std::vector<uint8_t> t = [] {
    std::vector<uint8_t> v(65536);
    for (int i = 0; i < 65536; i++) v[i] = (uint8_t)std::lround(srgbEncode(i / 65535.0) * 255.0);
    return v;
  }();
  return t;
}

bool readCurve(const uint8_t* d, size_t n, std::vector<float>& out) {
  if (n < 12) return false;
  out.resize(kSteps);
  if (std::memcmp(d, "curv", 4) == 0) {
    uint32_t count = be32(d + 8);
    if (count > 65536 || n < 12 + (size_t)count * 2) return false;
    for (int i = 0; i < kSteps; i++) {
      double x = i / (double)(kSteps - 1);
      if (count == 0) out[i] = (float)x;
      else if (count == 1) out[i] = (float)std::pow(x, be16(d + 12) / 256.0);
      else {
        double pos = x * (count - 1);
        uint32_t k = std::min((uint32_t)pos, count - 2);
        double a = be16(d + 12 + k * 2), b = be16(d + 14 + k * 2);
        out[i] = (float)((a + (b - a) * (pos - k)) / 65535.0);
      }
    }
  } else if (std::memcmp(d, "para", 4) == 0) {
    static const int kCount[5] = {1, 3, 4, 5, 7};
    uint32_t type = be16(d + 8);
    if (type > 4 || n < 12 + (size_t)kCount[type] * 4) return false;
    double p[7] = {};
    for (int i = 0; i < kCount[type]; i++) p[i] = s15f16(d + 12 + i * 4);
    double g = p[0], a = p[1], b = p[2], c = p[3], dd = p[4], e = p[5], f = p[6];
    if (type == 0) a = 1, b = 0;
    if (type != 0 && a == 0) return false;
    for (int i = 0; i < kSteps; i++) {
      double x = i / (double)(kSteps - 1), y = 0;
      auto power = [&](double v) { return v > 0 ? std::pow(v, g) : 0.0; };
      switch (type) {
        case 0: y = power(x); break;
        case 1: y = x >= -b / a ? power(a * x + b) : 0; break;
        case 2: y = x >= -b / a ? power(a * x + b) + c : c; break;
        case 3: y = x >= dd ? power(a * x + b) : c * x; break;
        default: y = x >= dd ? power(a * x + b) + e : c * x + f; break;
      }
      out[i] = (float)y;
    }
  } else {
    return false;
  }
  for (float& v : out) v = std::isfinite(v) ? std::clamp(v, 0.f, 1.f) : 0.f;
  return true;
}

void setMatrix(ColorFix& f, const double toXyz[9]) {
  for (int r = 0; r < 3; r++)
    for (int c = 0; c < 3; c++) {
      double v = 0;
      for (int k = 0; k < 3; k++) v += kFromXyz[r * 3 + k] * toXyz[k * 3 + c];
      f.m[r * 3 + c] = (float)v;
    }
}

template <class Fn>
void inParallel(size_t pixels, Fn fn) {
  size_t n = pixels > (1u << 20) ? std::clamp<size_t>(std::thread::hardware_concurrency() / 2, 1, 6) : 1;
  std::vector<std::thread> th;
  size_t done = 0;
  try {
    for (size_t i = 0; i + 1 < n; i++) {
      size_t a = pixels * i / n, b = pixels * (i + 1) / n;
      th.emplace_back(fn, a, b);
      done = b;
    }
  } catch (const std::exception&) {  // no more threads: this one does the rest
  }
  fn(done, pixels);
  for (std::thread& t : th) t.join();
}

float sample(const std::vector<float>& c, float x) {  // x: 0..1
  float pos = x * (kSteps - 1);
  int j = std::min((int)pos, kSteps - 2);
  return c[j] + (c[j + 1] - c[j]) * (pos - j);
}

// True when the fix moves some colour by more than a rounding step.
bool changesColour(const ColorFix& f) {
  std::vector<uint8_t> px;
  const uint8_t lv[6] = {0, 40, 96, 150, 205, 255};
  for (uint8_t r : lv)
    for (uint8_t g : lv)
      for (uint8_t b : lv) px.insert(px.end(), {r, g, b});
  std::vector<uint8_t> before = px;
  f.apply8(px);
  for (size_t i = 0; i < px.size(); i++)
    if (std::abs((int)px[i] - (int)before[i]) > 2) return true;
  return false;
}

}  // namespace

void ColorFix::apply8(std::vector<uint8_t>& rgb) const {
  if (curve[0].empty()) return;
  float lut[3][256];
  for (int c = 0; c < 3; c++)
    for (int i = 0; i < 256; i++) lut[c][i] = sample(curve[c], i / 255.f) * 65535.f;
  const std::vector<uint8_t>& enc = encodeTable();
  uint8_t* p = rgb.data();
  const float* k = m;
  inParallel(rgb.size() / 3, [&lut, &enc, p, k](size_t a, size_t b) {
    for (size_t i = a; i < b; i++) {
      uint8_t* q = p + i * 3;
      float r = lut[0][q[0]], g = lut[1][q[1]], u = lut[2][q[2]];
      for (int c = 0; c < 3; c++) {
        float v = k[c * 3] * r + k[c * 3 + 1] * g + k[c * 3 + 2] * u;
        q[c] = enc[(size_t)std::clamp(v + 0.5f, 0.f, 65535.f)];
      }
    }
  });
}

void ColorFix::apply16(std::vector<uint16_t>& rgb) const {
  if (curve[0].empty()) return;
  std::vector<float> lut[3];
  for (int c = 0; c < 3; c++) {
    lut[c].resize(65536);
    for (int i = 0; i < 65536; i++) lut[c][i] = sample(curve[c], i / 65535.f) * 65535.f;
  }
  uint16_t* p = rgb.data();
  const float* k = m;
  inParallel(rgb.size() / 3, [&lut, p, k](size_t a, size_t b) {
    for (size_t i = a; i < b; i++) {
      uint16_t* q = p + i * 3;
      float r = lut[0][q[0]], g = lut[1][q[1]], u = lut[2][q[2]];
      for (int c = 0; c < 3; c++) {
        float v = k[c * 3] * r + k[c * 3 + 1] * g + k[c * 3 + 2] * u;
        q[c] = (uint16_t)std::clamp(v + 0.5f, 0.f, 65535.f);
      }
    }
  });
}

ColorFix colorFixFromIcc(const uint8_t* d, size_t n) {
  ColorFix f;
  if (!d || n < 132 || n > (4u << 20)) return f;
  if (std::memcmp(d + 36, "acsp", 4) != 0 || std::memcmp(d + 16, "RGB ", 4) != 0 || std::memcmp(d + 20, "XYZ ", 4) != 0) return f;
  uint32_t count = be32(d + 128);
  if (count > 200 || n < 132 + (size_t)count * 12) return f;
  auto find = [&](const char* sig, size_t& size) -> const uint8_t* {
    for (uint32_t i = 0; i < count; i++) {
      const uint8_t* e = d + 132 + i * 12;
      if (std::memcmp(e, sig, 4) != 0) continue;
      size_t off = be32(e + 4), len = be32(e + 8);
      if (off > n || len > n - off) return nullptr;
      size = len;
      return d + off;
    }
    return nullptr;
  };
  static const char* const kXyz[3] = {"rXYZ", "gXYZ", "bXYZ"};
  static const char* const kTrc[3] = {"rTRC", "gTRC", "bTRC"};
  double xyz[9];
  ColorFix t;
  for (int c = 0; c < 3; c++) {
    size_t len = 0;
    const uint8_t* e = find(kXyz[c], len);
    if (!e || len < 20 || std::memcmp(e, "XYZ ", 4) != 0) return f;
    for (int r = 0; r < 3; r++) {
      double v = s15f16(e + 8 + r * 4);
      if (v < -1 || v > 3) return f;
      xyz[r * 3 + c] = v;
    }
    e = find(kTrc[c], len);
    if (!e || !readCurve(e, len, t.curve[c])) return f;
  }
  double white = xyz[3] + xyz[4] + xyz[5];  // the three primaries together are the white point, Y = 1
  if (white < 0.8 || white > 1.2) return f;
  setMatrix(t, xyz);
  t.active = changesColour(t);
  return t.active ? t : f;
}

ColorFix colorFixAdobeRgb() {
  static const double kXyz[9] = {0.6097559, 0.2052401, 0.1492240, 0.3111242, 0.6256560, 0.0632197, 0.0194811, 0.0608902, 0.7448387};
  ColorFix f;
  for (auto& c : f.curve) {
    c.resize(kSteps);
    for (int i = 0; i < kSteps; i++) c[i] = (float)std::pow(i / (double)(kSteps - 1), 563 / 256.0);
  }
  setMatrix(f, kXyz);
  f.active = true;
  return f;
}

const std::vector<uint8_t>& srgbProfile() {
  static const std::vector<uint8_t> profile = [] {
    std::vector<uint8_t> b(128, 0);
    auto p32 = [&](uint32_t v) {
      for (int i = 3; i >= 0; i--) b.push_back((uint8_t)(v >> (8 * i)));
    };
    auto text = [&](const char* s) {
      while (*s) b.push_back((uint8_t)*s++);
    };
    auto set32 = [&](size_t at, uint32_t v) {
      for (int i = 0; i < 4; i++) b[at + i] = (uint8_t)(v >> (8 * (3 - i)));
    };
    // Header: version 2.1, display profile, RGB to XYZ, D50.
    set32(8, 0x02100000);
    std::memcpy(&b[12], "mntrRGB XYZ ", 12);
    const uint8_t date[12] = {0x07, 0xEA, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0};
    std::memcpy(&b[24], date, 12);
    std::memcpy(&b[36], "acsp", 4);
    set32(68, 0xF6D6);
    set32(72, 0x10000);
    set32(76, 0xD32D);
    const int kTags = 9;
    p32(kTags);
    size_t table = b.size();
    b.resize(b.size() + kTags * 12);
    int at = 0;
    auto entry = [&](const char* sig, size_t off, size_t len) {
      std::memcpy(&b[table + at * 12], sig, 4);
      set32(table + at * 12 + 4, (uint32_t)off);
      set32(table + at * 12 + 8, (uint32_t)len);
      at++;
    };
    auto pad = [&] {
      while (b.size() % 4) b.push_back(0);
    };
    size_t o = b.size();
    const char* name = "sRGB";
    text("desc");
    p32(0);
    p32((uint32_t)std::strlen(name) + 1);
    text(name);
    b.insert(b.end(), 1 + 4 + 4 + 2 + 1 + 67, 0);
    entry("desc", o, b.size() - o);
    pad();
    o = b.size();
    text("text");
    p32(0);
    text("Public domain");
    b.push_back(0);
    entry("cprt", o, b.size() - o);
    pad();
    auto xyz = [&](const char* sig, double x, double y, double z) {
      size_t s = b.size();
      text("XYZ ");
      p32(0);
      for (double v : {x, y, z}) p32((uint32_t)(int32_t)std::lround(v * 65536));
      entry(sig, s, b.size() - s);
    };
    xyz("wtpt", 0.9642029, 1.0, 0.8249054);
    xyz("rXYZ", 0.4360747, 0.2225045, 0.0139322);
    xyz("gXYZ", 0.3850649, 0.7168786, 0.0971045);
    xyz("bXYZ", 0.1430804, 0.0606169, 0.7141733);
    o = b.size();
    text("curv");
    p32(0);
    p32(1024);
    for (int i = 0; i < 1024; i++) {
      double c = i / 1023.0, l = c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
      uint32_t v = (uint32_t)std::lround(l * 65535);
      b.push_back((uint8_t)(v >> 8));
      b.push_back((uint8_t)v);
    }
    size_t len = b.size() - o;
    entry("rTRC", o, len);
    entry("gTRC", o, len);
    entry("bTRC", o, len);
    set32(0, (uint32_t)b.size());
    return b;
  }();
  return profile;
}
