#include "watermark.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <mutex>

#include "image_io.h"
#include "layer_content.h"
#include "platform_win.h"

namespace {

std::mutex g_mu;  // the setting and the last mark made
WatermarkOptions g_opt;

struct Mark {
  int w = 0, h = 0;
  std::vector<uint8_t> rgb, alpha;
};
std::shared_ptr<const Mark> g_mark;
std::string g_markKey;

float inRange(float v, float lo, float hi, float def) { return std::isfinite(v) ? std::clamp(v, lo, hi) : def; }

void sanitize(WatermarkOptions& o) {
  if (o.kind < 0 || o.kind >= WM_KIND_COUNT) o.kind = WM_TEXT;
  if (o.pos < 0 || o.pos > kWmTiled) o.pos = 8;
  o.size = inRange(o.size, 3.f, 100.f, 22.f);
  o.opacity = inRange(o.opacity, 1.f, 100.f, 70.f);
  o.margin = inRange(o.margin, 0.f, 20.f, 2.f);
  utf8Cut(o.text, 250);
  utf8Cut(o.font, 120);
}

bool loadLogo(const std::string& path, Mark& m, std::string& err) {
  std::string ext = path.size() > 4 ? path.substr(path.size() - 4) : std::string();
  for (char& c : ext) c = (char)tolower((unsigned char)c);
  if (ext == ".svg") {
    unsigned long long size = 0;
    long long mtime = 0;
    std::string svg;
    if (!fileInfo(path, size, mtime) || size > (4u << 20) || !readTextFile(path, svg)) return false;
    return renderSvg(svg, 2048, m.rgb, m.alpha, m.w, m.h, err);
  }
  std::vector<uint8_t> rgba;
  if (loadRgbaFile(path, rgba, m.w, m.h)) {
    size_t n = (size_t)m.w * m.h;
    m.rgb.resize(n * 3);
    m.alpha.resize(n);
    for (size_t i = 0; i < n; i++) {
      for (int c = 0; c < 3; c++) m.rgb[i * 3 + c] = rgba[i * 4 + c];
      m.alpha[i] = rgba[i * 4 + 3];
    }
    return true;
  }
  ImageData img;  // WebP, TIFF...: no transparency
  if (!loadImage(path, 4096, img, err) || img.px8.empty()) return false;
  m.w = img.w;
  m.h = img.h;
  m.rgb = std::move(img.px8);
  m.alpha.assign((size_t)m.w * m.h, 255);
  return true;
}

// The mark at its own size. A batch asks for the same one hundreds of times, so the last is kept.
std::shared_ptr<const Mark> makeMark(const WatermarkOptions& o, std::string& err) {
  std::string key;
  if (o.kind == WM_TEXT) {
    if (o.text.find_first_not_of(" \t") == std::string::npos) {
      err = "watermark: no text";
      return nullptr;
    }
    key = "t" + colorHex(o.color) + (o.outline ? "1" : "0") + o.font + "\n" + o.text;
  } else {
    unsigned long long size = 0;
    long long mtime = 0;
    if (o.logo.empty() || !fileInfo(o.logo, size, mtime)) {
      err = "watermark: logo file not found";
      return nullptr;
    }
    key = "l" + std::to_string(size) + "_" + std::to_string(mtime) + o.logo;
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_mark && g_markKey == key) return g_mark;
  }
  auto m = std::make_shared<Mark>();
  bool ok;
  if (o.kind == WM_TEXT) {
    TextSpec t;
    t.text = o.text;
    t.font = o.font;
    t.color = o.color | 0xFF;
    t.bold = 1;
    if (o.outline) {
      t.outline = 3.f;
      float lum = 0.3f * (o.color >> 24) + 0.59f * (o.color >> 16 & 0xFF) + 0.11f * (o.color >> 8 & 0xFF);
      t.outlineColor = lum > 110.f ? 0x000000FF : 0xFFFFFFFF;
    }
    ok = renderText(t, m->rgb, m->alpha, m->w, m->h, err);
  } else {
    ok = loadLogo(o.logo, *m, err);
  }
  if (!ok || m->w <= 0 || m->h <= 0) {
    err = "watermark: " + (err.empty() ? std::string("cannot read the logo") : err);
    return nullptr;
  }
  std::lock_guard<std::mutex> lk(g_mu);
  g_mark = m;
  g_markKey = key;
  return m;
}

// Colour (times alpha) + alpha, 0..1 floats.
struct Scaled {
  int w = 0, h = 0;
  std::vector<float> px;
};

void scaleMark(const Mark& m, int w, int h, Scaled& out) {
  out.w = w;
  out.h = h;
  out.px.assign((size_t)w * h * 4, 0.f);
  const double sx = (double)m.w / w, sy = (double)m.h / h;
  auto add = [&](float* d, int x, int y, float k) {
    size_t i = (size_t)std::clamp(y, 0, m.h - 1) * m.w + std::clamp(x, 0, m.w - 1);
    float a = m.alpha[i] / 255.f * k;
    for (int c = 0; c < 3; c++) d[c] += m.rgb[i * 3 + c] / 255.f * a;
    d[3] += a;
  };
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      float* d = &out.px[((size_t)y * w + x) * 4];
      if (sx > 1. || sy > 1.) {  // smaller: average of the pixels it covers, edges by their share
        double x0 = x * sx, x1 = x0 + sx, y0 = y * sy, y1 = y0 + sy;
        double area = sx * sy;
        for (int yy = (int)y0; yy < y1 && yy < m.h; yy++) {
          double ky = std::min(y1, yy + 1.) - std::max(y0, (double)yy);
          for (int xx = (int)x0; xx < x1 && xx < m.w; xx++) {
            double kx = std::min(x1, xx + 1.) - std::max(x0, (double)xx);
            if (kx > 0 && ky > 0) add(d, xx, yy, (float)(kx * ky / area));
          }
        }
      } else {
        float fx = (float)((x + 0.5) * sx - 0.5), fy = (float)((y + 0.5) * sy - 0.5);
        int ix = (int)std::floor(fx), iy = (int)std::floor(fy);
        float tx = fx - ix, ty = fy - iy;
        add(d, ix, iy, (1 - tx) * (1 - ty));
        add(d, ix + 1, iy, tx * (1 - ty));
        add(d, ix, iy + 1, (1 - tx) * ty);
        add(d, ix + 1, iy + 1, tx * ty);
      }
    }
}

inline void blend(uint8_t* p, const float* m, float op) {
  float a = m[3] * op;
  if (a <= 0.f) return;
  for (int c = 0; c < 3; c++) p[c] = (uint8_t)std::clamp(p[c] * (1.f - a) + m[c] * op * 255.f + 0.5f, 0.f, 255.f);
}

}  // namespace

WatermarkOptions watermarkOptions() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_opt;
}

void setWatermarkOptions(const WatermarkOptions& o) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_opt = o;
  sanitize(g_opt);
}

bool applyWatermark(uint8_t* rgb, int w, int h, const WatermarkOptions& opt, std::string& err) {
  if (w <= 0 || h <= 0) return true;
  WatermarkOptions o = opt;
  sanitize(o);
  std::shared_ptr<const Mark> m = makeMark(o, err);
  if (!m) return false;
  const float L = (float)std::max(w, h), op = o.opacity / 100.f, edge = o.margin / 100.f * L;
  // As wide as asked for, but always inside the picture with its margins.
  float mw = o.size / 100.f * L;
  if (o.pos != kWmTiled) mw = std::min(mw, std::max(1.f, w - 2 * edge));
  float mh = mw * m->h / m->w, maxH = std::max(1.f, h - 2 * edge);
  if (mh > maxH) {
    mw *= maxH / mh;
    mh = maxH;
  }
  Scaled s;
  scaleMark(*m, std::max(1, (int)std::lround(mw)), std::max(1, (int)std::lround(mh)), s);
  if (o.pos != kWmTiled) {
    int col = o.pos % 3, row = o.pos / 3, e = (int)std::lround(edge);
    int x0 = col == 0 ? e : col == 1 ? (w - s.w) / 2 : w - s.w - e;
    int y0 = row == 0 ? e : row == 1 ? (h - s.h) / 2 : h - s.h - e;
    for (int y = std::max(0, -y0); y < s.h && y0 + y < h; y++)
      for (int x = std::max(0, -x0); x < s.w && x0 + x < w; x++)
        blend(rgb + ((size_t)(y0 + y) * w + x0 + x) * 3, &s.px[((size_t)y * s.w + x) * 4], op);
    return true;
  }
  // Repeated: rows tilted up to the right, every other row shifted by half a step.
  const float ca = std::cos(0.45f), sa = std::sin(0.45f);
  const float stepX = s.w * 1.35f + 0.02f * L, stepY = s.h + std::max(s.h * 1.2f, 0.07f * L);
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      float dx = x - w * 0.5f, dy = y - h * 0.5f;
      float u = dx * ca - dy * sa, v = dx * sa + dy * ca + s.h * 0.5f;
      int row = (int)std::floor(v / stepY);
      v -= row * stepY;
      if (v >= s.h) continue;
      u += s.w * 0.5f + (row & 1 ? stepX * 0.5f : 0.f);
      u -= std::floor(u / stepX) * stepX;
      if (u >= s.w) continue;
      int ix = (int)u, iy = (int)v;
      float tx = u - ix, ty = v - iy, px[4];
      const float* a = &s.px[((size_t)iy * s.w + ix) * 4];
      const float* b = ix + 1 < s.w ? a + 4 : a;
      const float* c = iy + 1 < s.h ? a + (size_t)s.w * 4 : a;
      const float* d = c + (b - a);
      for (int k = 0; k < 4; k++) px[k] = (a[k] * (1 - tx) + b[k] * tx) * (1 - ty) + (c[k] * (1 - tx) + d[k] * tx) * ty;
      blend(rgb + ((size_t)y * w + x) * 3, px, op);
    }
  return true;
}

bool applyWatermark(std::vector<uint8_t>& rgb, int w, int h, std::string& err) {
  WatermarkOptions o = watermarkOptions();
  if (!o.on) return true;
  return applyWatermark(rgb.data(), w, h, o, err);
}

std::string watermarkSettings() {
  WatermarkOptions o = watermarkOptions();
  auto line = [](const std::string& v) { return v.substr(0, v.find_first_of("\r\n")) + "\n"; };
  char num[120];
  snprintf(num, sizeof(num), "wmOn=%d\nwmKind=%d\nwmPos=%d\nwmOutline=%d\nwmSize=%.1f\nwmOpacity=%.0f\nwmMargin=%.1f\n", o.on ? 1 : 0,
           o.kind, o.pos, o.outline ? 1 : 0, o.size, o.opacity, o.margin);
  return std::string(num) + "wmColor=" + colorHex(o.color) + "\nwmText=" + line(o.text) + "wmFont=" + line(o.font) + "wmLogo=" + line(o.logo);
}

bool setWatermarkSetting(const std::string& k, const std::string& v, WatermarkOptions& o) {
  if (k.compare(0, 2, "wm") != 0) return false;
  int iv = atoi(v.c_str());
  if (k == "wmOn") o.on = iv != 0;
  else if (k == "wmKind") o.kind = iv;
  else if (k == "wmPos") o.pos = iv;
  else if (k == "wmOutline") o.outline = iv != 0;
  else if (k == "wmSize") o.size = strtof(v.c_str(), nullptr);
  else if (k == "wmOpacity") o.opacity = strtof(v.c_str(), nullptr);
  else if (k == "wmMargin") o.margin = strtof(v.c_str(), nullptr);
  else if (k == "wmColor") parseColorHex(v, o.color);
  else if (k == "wmText") o.text = v;
  else if (k == "wmFont") o.font = v;
  else if (k == "wmLogo") o.logo = v;
  else return false;
  return true;
}
