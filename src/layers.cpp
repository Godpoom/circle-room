#include "layers.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "ai/wic_decode.h"
#include "gl_loader.h"
#include "image_io.h"
#include "platform_win.h"
#include "layer_content.h"
#include "raw_decode.h"
#include "renderer.h"

void (*g_layerWake)() = nullptr;

static void wake() {
  if (g_layerWake) g_layerWake();
}

static float srgbToLinear(uint8_t v) {
  float c = v / 255.f;
  return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

bool loadLayerPixels(const std::string& path, int maxDim, std::vector<uint8_t>& rgb, int& w, int& h, std::string& err) {
  ImageData d;
  if (!loadImage(path, maxDim, d, err)) return false;
  std::vector<uint8_t> px;
  if (d.is16) {  // linear 16-bit -> sRGB bytes
    // Built once, thread-safely (several layer workers and the AI jobs call this at the same time).
    static const std::array<uint8_t, 4096> lut = [] {
      std::array<uint8_t, 4096> t{};
      for (int i = 0; i < 4096; i++) {
        double l = (i + 0.5) / 4096.0;
        t[i] = (uint8_t)std::lround((l <= 0.0031308 ? l * 12.92 : 1.055 * std::pow(l, 1 / 2.4) - 0.055) * 255.0);
      }
      return t;
    }();
    px.resize(d.px16.size());
    for (size_t i = 0; i < px.size(); i++) px[i] = lut[d.px16[i] >> 4];
  } else {
    px.swap(d.px8);
  }
  int W = d.w, H = d.h, o = d.orientation;
  d.release();
  w = o >= 5 ? H : W;
  h = o >= 5 ? W : H;
  if (o <= 1) {
    rgb.swap(px);
    return true;
  }
  rgb.resize((size_t)w * h * 3);
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      int sx = x, sy = y;
      switch (o) {
        case 2: sx = W - 1 - x; break;
        case 3: sx = W - 1 - x; sy = H - 1 - y; break;
        case 4: sy = H - 1 - y; break;
        case 5: sx = y; sy = x; break;
        case 6: sx = y; sy = H - 1 - x; break;
        case 7: sx = W - 1 - y; sy = H - 1 - x; break;
        case 8: sx = W - 1 - y; sy = x; break;
      }
      std::memcpy(&rgb[((size_t)y * w + x) * 3], &px[((size_t)sy * W + sx) * 3], 3);
    }
  return true;
}

static void makeThumb(const std::vector<uint8_t>& rgb, int w, int h, int maxDim, std::vector<uint8_t>& out, int& tw,
                      int& th) {
  float k = std::min(1.f, (float)maxDim / std::max(w, h));
  tw = std::max(1, (int)(w * k));
  th = std::max(1, (int)(h * k));
  out.assign((size_t)tw * th * 3, 0);
  for (int y = 0; y < th; y++) {
    int y0 = y * h / th, y1 = std::max(y0 + 1, (y + 1) * h / th);
    for (int x = 0; x < tw; x++) {
      int x0 = x * w / tw, x1 = std::max(x0 + 1, (x + 1) * w / tw);
      unsigned s[3] = {}, n = 0;
      for (int yy = y0; yy < y1; yy += std::max(1, (y1 - y0) / 4))
        for (int xx = x0; xx < x1; xx += std::max(1, (x1 - x0) / 4), n++)
          for (int c = 0; c < 3; c++) s[c] += rgb[((size_t)yy * w + xx) * 3 + c];
      for (int c = 0; c < 3; c++) out[((size_t)y * tw + x) * 3 + c] = (uint8_t)(s[c] / std::max(1u, n));
    }
  }
}

bool layerPathAllowed(const std::string& path, std::string& why) {
  why = "only local image files can be layers";
  if (path.size() < 4 || path.size() >= (size_t)kLayerPathMax || path.find('\0') != std::string::npos) return false;
  char d = path[0];
  bool drive = ((d >= 'A' && d <= 'Z') || (d >= 'a' && d <= 'z')) && path[1] == ':' && (path[2] == '\\' || path[2] == '/');
  if (!drive || path.find(':', 2) != std::string::npos) return false;  // also rules out \\?\, \\.\ and file:stream
  size_t dot = path.find_last_of('.');
  std::string ext = dot == std::string::npos ? "" : path.substr(dot + 1);
  for (char& c : ext) c = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
  static const char* kExt[] = {"jpg", "jpeg", "jpe", "png", "bmp", "tif", "tiff", "tga", "psd", "webp", "heic", "heif", "avif", "jxr"};
  bool known = false;
  for (const char* e : kExt) known |= ext == e;
  known |= isRawFile(path);  // camera RAW photos can be layers too
  known |= isTextContent(path) || isVectorContent(path);  // text and drawing layers
  if (!known) {
    why = "not an image file";
    return false;
  }
  if (reservedFileName(fileName(path)) || networkOrDevicePath(path)) return false;
  unsigned long long size = 0;
  long long mtime = 0;
  if (isDirectory(path) || !fileInfo(path, size, mtime)) {
    why = "file not found";
    return false;
  }
  return true;
}

bool cleanStroke(std::vector<float>& pts, float radius, float lo, float hi, float maxRadius, size_t maxPts) {
  if (!std::isfinite(radius) || radius <= 0.f || radius > maxRadius) return false;
  std::vector<float> out;
  out.reserve(std::min(pts.size(), maxPts * 2));
  for (size_t i = 0; i + 1 < pts.size() && out.size() < maxPts * 2; i += 2) {
    if (!std::isfinite(pts[i]) || !std::isfinite(pts[i + 1])) continue;
    out.push_back(std::clamp(pts[i], lo, hi));
    out.push_back(std::clamp(pts[i + 1], lo, hi));
  }
  pts.swap(out);
  return !pts.empty();
}

double strokeCost(const std::vector<float>& pts, float radius, float stepFrac) {
  double step = std::max((double)radius * stepFrac, 1.0 / 2048), area = std::min(3.14159 * radius * radius, 9.0);
  double dabs = 1;
  for (size_t i = 2; i + 1 < pts.size(); i += 2)
    dabs += std::hypot(pts[i] - pts[i - 2], pts[i + 1] - pts[i - 1]) / step + 1;
  return dabs * area;
}

LayerAsset* LayerStore::asset(int id) {
  auto it = assets_.find(id);
  return it == assets_.end() ? nullptr : it->second.get();
}

void LayerStore::retire(std::unique_ptr<LayerAsset>& a) {
  if (!a) return;
  if (a->thumbTex) glDeleteTextures(1, &a->thumbTex);
  a->thumbTex = 0;
  if (a->th.joinable() && !a->finished) retired_.push_back(std::move(a));
  a.reset();  // finished or never started: joins at once
}

void LayerStore::reap() {
  retired_.erase(std::remove_if(retired_.begin(), retired_.end(), [](const std::unique_ptr<LayerAsset>& a) { return a->finished.load(); }),
                 retired_.end());
}

void LayerStore::clear(Renderer& R) {
  for (auto& kv : assets_) retire(kv.second);
  assets_.clear();
  strokes_.clear();
  gen_.clear();
  R.dropAllLayers();
}

void LayerStore::shutdown(Renderer& R) {
  clear(R);
  retired_.clear();  // joins
}

int LayerStore::nextId(const EditParams& p) const {
  int id = 0;
  for (const ImageLayer& l : p.img) id = std::max(id, l.id);
  for (const auto& kv : assets_) id = std::max(id, kv.first);
  for (const auto& kv : strokes_) id = std::max(id, kv.first);
  return id + 1;
}

bool LayerStore::busy(const EditParams& p) {
  for (const ImageLayer& l : p.img) {
    if (!l.enabled) continue;
    LayerAsset* a = asset(l.id);
    if (!a || (a->stage != 4 && a->stage != -1)) return true;
  }
  return false;
}

// One soft round dab: erase pulls alpha down to 1 - f, restore pushes it up to f.
static void dab(std::vector<float>& a, int W, int H, float cx, float cy, float r, float hard, bool erase) {
  int x0 = std::max(0, (int)(cx - r)), x1 = std::min(W - 1, (int)(cx + r) + 1);
  int y0 = std::max(0, (int)(cy - r)), y1 = std::min(H - 1, (int)(cy + r) + 1);
  float inner = std::clamp(hard, 0.f, 0.98f);
  for (int y = y0; y <= y1; y++)
    for (int x = x0; x <= x1; x++) {
      float dx = x + 0.5f - cx, dy = y + 0.5f - cy, d = std::sqrt(dx * dx + dy * dy) / r;
      if (d >= 1.f) continue;
      float t = d <= inner ? 1.f : (1.f - d) / (1.f - inner);
      float f = t * t * (3 - 2 * t);
      float& v = a[(size_t)y * W + x];
      v = erase ? std::min(v, 1.f - f) : std::max(v, f);
    }
}

// Dabs for points [from, n) of the stroke (each new point continues the line from the previous).
static void applyStroke(std::vector<float>& a, int W, int H, const Stroke& s, size_t from) {
  size_t n = s.pts.size() / 2;
  float r = std::max(0.75f, s.radius * W), step = std::max(0.75f, r * 0.25f);
  for (size_t k = from; k < n; k++) {
    float x = s.pts[k * 2] * W, y = s.pts[k * 2 + 1] * H;
    if (k == 0) {
      dab(a, W, H, x, y, r, s.hard, s.erase != 0);
      continue;
    }
    float px = s.pts[k * 2 - 2] * W, py = s.pts[k * 2 - 1] * H;
    float len = std::sqrt((x - px) * (x - px) + (y - py) * (y - py));
    int steps = std::max(1, (int)std::ceil(len / step));
    for (int i = 1; i <= steps; i++) {
      float t = (float)i / steps;
      dab(a, W, H, px + (x - px) * t, py + (y - py) * t, r, s.hard, s.erase != 0);
    }
  }
}

bool LayerStore::sync(const EditParams& p, Renderer& R, bool wait) {
  bool changed = false;
  reap();
  for (const ImageLayer& l : p.img) {
    if (!l.enabled || !l.path[0]) continue;
    auto& slot = assets_[l.id];
    if (slot && (slot->path != l.path || slot->kind != l.kind)) {  // e.g. each key typed in a text layer
      R.dropLayer(l.id);
      retire(slot);
      changed = true;
    }
    if (!slot) {
      slot.reset(new LayerAsset());
      LayerAsset* A = slot.get();
      A->id = l.id;
      A->path = l.path;
      A->kind = l.kind;
      if (!layerPathAllowed(A->path, A->err)) {
        A->stage = -1;
        continue;
      }
      A->stage = 1;
      int maxDim = std::min(4096, R.maxTextureSize());
      A->th = std::thread([A, maxDim]() {
        struct Done {  // set on every way out, so a retired asset can be joined without waiting
          LayerAsset* a;
          ~Done() { a->finished = true; }
        } done{A};
        try {
          if (A->kind != LAYER_PHOTO) {  // text or a drawing: render it, no AI cut-out
            std::string data;
            bool ok = A->kind == LAYER_AI || readLayerContent(A->path, data, A->err);
            if (A->kind == LAYER_AI) {  // image AI result: colour + its own alpha
              std::vector<uint8_t> rgba;
              ok = loadRgbaFile(A->path, rgba, A->w, A->h) && A->w > 0 && A->h > 0 && A->w <= maxDim && A->h <= maxDim;
              if (ok) {
                size_t n = (size_t)A->w * A->h;
                A->rgb.resize(n * 3);
                A->genAlpha.resize(n);
                for (size_t i = 0; i < n; i++) {
                  std::memcpy(&A->rgb[i * 3], &rgba[i * 4], 3);
                  A->genAlpha[i] = rgba[i * 4 + 3];
                }
              } else {
                A->err = "cannot read the AI image";
              }
            } else if (ok && A->kind == LAYER_TEXT) {
              TextSpec t;
              ok = parseText(data, t);
              if (ok) ok = renderText(t, A->rgb, A->genAlpha, A->w, A->h, A->err);
              else A->err = "not a text layer file";
            } else if (ok) {
              ok = renderSvg(data, std::min(maxDim, 2048), A->rgb, A->genAlpha, A->w, A->h, A->err);
            }
            if (!ok) {
              A->stage = -1;
              wake();
              return;
            }
            {  // the thumbnail shows the ink on the panel colour, not the colour under transparent pixels
              std::vector<uint8_t> over(A->rgb.size());
              for (size_t i = 0; i < A->genAlpha.size(); i++)
                for (int c = 0; c < 3; c++)
                  over[i * 3 + c] = (uint8_t)((A->rgb[i * 3 + c] * A->genAlpha[i] + 40 * (255 - A->genAlpha[i])) / 255);
              makeThumb(over, A->w, A->h, 160, A->thumb, A->tw, A->th2);
            }
            A->segOk = false;
            A->stage = 4;
            wake();
            return;
          }
          if (!loadLayerPixels(A->path, maxDim, A->rgb, A->w, A->h, A->err)) {
            A->stage = -1;
            wake();
            return;
          }
          makeThumb(A->rgb, A->w, A->h, 160, A->thumb, A->tw, A->th2);
          A->stage = 2;
          wake();
          std::string e2;
          A->segOk = ai::segmentFile(A->path, A->seg, A->guide, A->gw, A->gh, e2);
        } catch (const std::exception&) {  // out of memory: the layer fails, the app keeps running
          A->segOk = false;
          if (A->stage < 2) {
            A->stage = -1;
            wake();
            return;
          }
        }
        A->stage = 4;
        wake();
      });
    }
    LayerAsset* A = slot.get();
    if (wait && A->th.joinable()) A->th.join();
    int st = A->stage;
    if (st >= 2 && !A->uploaded) {
      R.setLayerImage(A->id, A->rgb.data(), A->w, A->h);
      std::vector<uint8_t>().swap(A->rgb);
      std::vector<uint8_t> rgba((size_t)A->tw * A->th2 * 4, 255);
      for (size_t i = 0; i < (size_t)A->tw * A->th2; i++) std::memcpy(&rgba[i * 4], &A->thumb[i * 3], 3);
      glGenTextures(1, &A->thumbTex);
      glBindTexture(GL_TEXTURE_2D, A->thumbTex);
      glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, A->tw, A->th2, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      A->uploaded = true;
      changed = true;
    }
    if (st == 4 && A->th.joinable()) A->th.join();
    if (!A->uploaded) continue;

    // ---- mask: AI cut-out, then the brush strokes in order
    std::vector<Stroke>& S = strokes_[l.id];
    int n = std::min(l.strokes, (int)S.size());
    bool generated = !A->genAlpha.empty();
    if (!l.keep && n == 0 && !generated) {
      if (A->maskOn) {
        R.setLayerMask(A->id, nullptr, 0, 0);
        A->maskOn = false;
        changed = true;
      }
      continue;
    }
    bool segReady = st == 4 && A->segOk;
    int keep = segReady ? l.keep : 0;
    int mw = segReady ? A->gw : 0, mh = segReady ? A->gh : 0;
    if (generated) {  // text / drawing: the mask is its own alpha, at full resolution
      mw = A->w;
      mh = A->h;
    } else if (!segReady) {
      float k = std::min(1.f, 1536.f / std::max(A->w, A->h));
      mw = std::max(1, (int)(A->w * k));
      mh = std::max(1, (int)(A->h * k));
    }
    bool rebuild = keep != A->builtKeep || l.feather != A->builtFeather || mw != A->mw || mh != A->mh;
    if (rebuild) {
      if (generated) {
        A->base.resize(A->genAlpha.size());
        for (size_t i = 0; i < A->base.size(); i++) A->base[i] = A->genAlpha[i] / 255.f;
      } else if (keep) {
        ai::buildKeepMask(A->seg, keep, l.feather, A->guide, mw, mh, A->base);
      } else {
        A->base.assign((size_t)mw * mh, 1.f);
      }
      A->mw = mw;
      A->mh = mh;
      A->builtKeep = keep;
      A->builtFeather = l.feather;
    }
    int gen = gen_[l.id];
    bool any = rebuild;
    if (rebuild || n < A->doneStrokes || gen != A->builtGen ||
        (n == A->doneStrokes && n > 0 && S[n - 1].pts.size() / 2 < A->donePts)) {
      A->alpha = A->base;
      A->doneStrokes = 0;
      A->donePts = 0;
      A->builtGen = gen;
      any = true;
    }
    for (int k = std::max(0, A->doneStrokes - 1); k < n; k++) {
      size_t from = k == A->doneStrokes - 1 ? A->donePts : 0;
      if (from < S[k].pts.size() / 2) {
        applyStroke(A->alpha, mw, mh, S[k], from);
        any = true;
      }
    }
    A->doneStrokes = n;
    A->donePts = n > 0 ? S[n - 1].pts.size() / 2 : 0;
    if (any || !A->maskOn) {
      std::vector<uint8_t> a8(A->alpha.size());
      for (size_t i = 0; i < a8.size(); i++) a8[i] = (uint8_t)std::lround(std::clamp(A->alpha[i], 0.f, 1.f) * 255.f);
      R.setLayerMask(A->id, a8.data(), mw, mh);
      A->maskOn = true;
      changed = true;
    }
  }
  return changed;
}

void LayerStore::beginStroke(ImageLayer& l, int erase, float radius, float hard, float x, float y) {
  std::vector<Stroke>& S = strokes_[l.id];
  if (l.strokes >= kMaxLayerStrokes || !std::isfinite(radius) || !std::isfinite(x) || !std::isfinite(y)) return;
  if ((int)S.size() > l.strokes) {
    S.resize(std::max(0, l.strokes));
    gen_[l.id]++;
  }
  Stroke s;
  s.erase = erase;
  s.radius = radius;
  s.hard = hard;
  s.pts = {x, y};
  S.push_back(std::move(s));
  l.strokes = (int)S.size();
}

void LayerStore::extendStroke(const ImageLayer& l, float x, float y) {
  std::vector<Stroke>& S = strokes_[l.id];
  if (S.empty() || (int)S.size() != l.strokes) return;
  std::vector<float>& pts = S.back().pts;
  if (pts.size() >= kMaxStrokePoints * 2 || !std::isfinite(x) || !std::isfinite(y)) return;
  float dx = x - pts[pts.size() - 2], dy = y - pts[pts.size() - 1];
  if (dx * dx + dy * dy < 1e-8f) return;
  pts.push_back(x);
  pts.push_back(y);
}

std::string LayerStore::serializeStrokes(const EditParams& p) const {
  std::string out;
  char buf[64];
  for (const ImageLayer& l : p.img) {
    if (!l.enabled || l.strokes <= 0) continue;
    auto it = strokes_.find(l.id);
    if (it == strokes_.end()) continue;
    int n = std::min(l.strokes, (int)it->second.size());
    for (int k = 0; k < n; k++) {
      const Stroke& s = it->second[k];
      snprintf(buf, sizeof(buf), "stroke%d=%d,%.5g,%.3g", l.id, s.erase, s.radius, s.hard);
      out += buf;
      for (size_t i = 0; i + 1 < s.pts.size(); i += 2) {
        snprintf(buf, sizeof(buf), ";%.4f,%.4f", s.pts[i], s.pts[i + 1]);
        out += buf;
      }
      out += "\n";
    }
  }
  return out;
}

void LayerStore::parseStrokes(const std::string& text) {
  std::stringstream ss(text);
  std::string line;
  std::map<int, double> cost;  // per layer id, against kMaxLayerCost
  while (std::getline(ss, line)) {
    if (line.compare(0, 6, "stroke") != 0) continue;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    int id = atoi(line.c_str() + 6);
    if (id <= 0 || id >= kMaxLayerId) continue;
    Stroke s;
    std::stringstream ps(line.substr(eq + 1));
    std::string part;
    bool head = true;
    while (std::getline(ps, part, ';')) {
      if (head) {
        if (sscanf(part.c_str(), "%d,%f,%f", &s.erase, &s.radius, &s.hard) != 3) break;
        head = false;
        continue;
      }
      float x, y;
      if (sscanf(part.c_str(), "%f,%f", &x, &y) == 2) {
        s.pts.push_back(x);
        s.pts.push_back(y);
      }
    }
    if (head || (strokes_.size() >= 64 && !strokes_.count(id))) continue;
    // Layer uv may run a little past the layer; the mask is up to 1536 px wide.
    if (!cleanStroke(s.pts, s.radius, -1.f, 2.f, 2.f, kMaxStrokePoints)) continue;
    s.erase = s.erase ? 1 : 0;
    s.hard = std::isfinite(s.hard) ? std::clamp(s.hard, 0.f, 1.f) : 0.5f;
    double c = strokeCost(s.pts, s.radius, 0.25f);
    std::vector<Stroke>& S = strokes_[id];
    if (c > kMaxStrokeCost || cost[id] + c > kMaxLayerCost || (int)S.size() >= kMaxLayerStrokes) continue;
    cost[id] += c;
    S.push_back(std::move(s));
  }
}

bool LayerStore::matchColours(const std::string& basePath, ImageLayer& l) {
  LayerAsset* A = asset(l.id);
  if (!A || A->thumb.empty()) return false;
  ai::SmallImage b;
  std::string err;
  if (!ai::decodeScaled(basePath, 256, b, nullptr, err)) return false;
  auto stats = [](const uint8_t* rgb, size_t n, const float* w, float out[4]) {
    double s[3] = {}, ws = 0, chroma = 0;
    for (size_t i = 0; i < n; i++) {
      float k = w ? w[i] : 1.f;
      if (k < 0.5f) continue;
      float c[3] = {srgbToLinear(rgb[i * 3]), srgbToLinear(rgb[i * 3 + 1]), srgbToLinear(rgb[i * 3 + 2])};
      float Y = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
      for (int j = 0; j < 3; j++) s[j] += c[j];
      chroma += std::max({c[0], c[1], c[2]}) - std::min({c[0], c[1], c[2]});
      (void)Y;
      ws += 1;
    }
    if (ws < 1) return false;
    for (int j = 0; j < 3; j++) out[j] = (float)(s[j] / ws);
    out[3] = (float)(chroma / ws);
    return true;
  };
  float bs[4], ls[4];
  std::vector<float> w;
  if (A->maskOn && A->mw > 0) {  // only the visible part of the layer counts
    w.resize((size_t)A->tw * A->th2);
    for (int y = 0; y < A->th2; y++)
      for (int x = 0; x < A->tw; x++)
        w[(size_t)y * A->tw + x] = A->alpha[(size_t)(y * A->mh / A->th2) * A->mw + x * A->mw / A->tw];
  }
  if (!stats(b.rgb.data(), (size_t)b.w * b.h, nullptr, bs) ||
      !stats(A->thumb.data(), (size_t)A->tw * A->th2, w.empty() ? nullptr : w.data(), ls))
    return false;
  auto Y = [](const float* c) { return std::max(1e-4f, 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]); };
  l.exposure = std::clamp(0.6f * std::log2(Y(bs) / Y(ls)), -2.f, 2.f);
  float k = std::pow((bs[0] / std::max(1e-4f, bs[2])) / (ls[0] / std::max(1e-4f, ls[2])), 0.6f);
  l.temp = std::clamp(400.f * (k - 1.f) / (k + 1.f), -60.f, 60.f);
  float cs = (bs[3] / Y(bs)) / std::max(1e-4f, ls[3] / Y(ls));
  l.saturation = std::clamp(100.f * (std::sqrt(cs) - 1.f), -40.f, 40.f);
  return true;
}
