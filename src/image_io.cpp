#include "image_io.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <new>

#include "ai/wic_decode.h"
#include "color_profile.h"
#include "photo_meta.h"
#include "platform_win.h"
#include "raw_decode.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_PNM
#define STBI_NO_GIF  // CVE-2026-5185 / CVE-2026-5186: unfixed memory bugs in stb's GIF reader
#define STBI_MAX_DIMENSIONS (1 << 17)  // 131072 px per side; stb also rejects w*h*bpp beyond 2 GB
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

// Set once before main(): exports and thumbnails are written from several threads.
[[maybe_unused]] static const int g_pngLevel = (stbi_write_png_compression_level = 6);

// Photos larger than this are refused before any pixel buffer is allocated (a small file can
// claim a huge size; 500 MP is far beyond any camera, panoramas included).
static const uint64_t kMaxPixels = 500ull * 1000 * 1000;
static const uint64_t kMaxSmallPixels = 64ull * 1024 * 1024;  // thumbnails and AI caches

// File size fits stb's int length, and the header's dimensions are sane and within maxPixels.
static bool checkImage(const unsigned char* d, size_t n, uint64_t maxPixels, std::string& err) {
  if (n == 0 || n > (size_t)INT_MAX) {
    err = "file too large";
    return false;
  }
  int w = 0, h = 0, c = 0;
  if (!stbi_info_from_memory(d, (int)n, &w, &h, &c)) return true;  // let the decoder report the format error
  if (w <= 0 || h <= 0 || (uint64_t)w * (uint64_t)h > maxPixels) {
    err = "image dimensions out of range";
    return false;
  }
  // No real photo packs this many pixels into a byte: refuse before asking for gigabytes.
  uint64_t px = (uint64_t)w * (uint64_t)h;
  if (px > (16u << 20) && px / n > 20000) {
    err = "image data incomplete";
    return false;
  }
  return true;
}

// stb_image_write counts in int: the filtered PNG data and JPEG's 16-bit size fields must fit.
static bool writableSize(int w, int h, int comp, bool png) {
  if (w <= 0 || h <= 0) return false;
  if (!png) return w <= 65535 && h <= 65535;
  return ((uint64_t)w * comp + 1) * (uint64_t)h <= (uint64_t)INT_MAX;
}

template <class T>
static void halve(std::vector<T>& px, int& w, int& h) {
  int nw = std::max(1, w / 2), nh = std::max(1, h / 2);  // a 1-px-wide strip stays 1 px wide
  std::vector<T> out((size_t)nw * nh * 3);
  for (int y = 0; y < nh; y++)
    for (int x = 0; x < nw; x++)
      for (int c = 0; c < 3; c++) {
        int x0 = std::min(2 * x, w - 1), x1 = std::min(2 * x + 1, w - 1);
        int y0 = std::min(2 * y, h - 1), y1 = std::min(2 * y + 1, h - 1);
        auto at = [&](int xx, int yy) { return (unsigned)px[((size_t)yy * w + xx) * 3 + c]; };
        out[((size_t)y * nw + x) * 3 + c] = (T)((at(x0, y0) + at(x1, y0) + at(x0, y1) + at(x1, y1) + 2) / 4);
      }
  px.swap(out);
  w = nw;
  h = nh;
}

// Linear 16-bit sRGB, on the CPU so GPU mipmaps are filtered in linear light.
static void linearize16(std::vector<uint16_t>& px, const ColorFix& fix) {
  if (fix.active) return fix.apply16(px);
  std::vector<uint16_t> lut(65536);
  for (int i = 0; i < 65536; i++) {
    double c = i / 65535.0;
    double l = c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
    lut[i] = (uint16_t)std::lround(l * 65535.0);
  }
  for (uint16_t& v : px) v = lut[v];
}

static bool loadImageImpl(const std::string& path, int maxDim, ImageData& out, std::string& err) {
  if (isRawFile(path)) return loadRawImage(path, maxDim, out, err);  // camera RAW through LibRaw
  unsigned long long fsize = 0;
  long long mtime = 0;
  if (fileInfo(path, fsize, mtime) && fsize > (unsigned long long)INT_MAX) { err = "file too large"; return false; }
  std::vector<unsigned char> file;
  if (!readFileBytes(path, file)) { err = "cannot read file"; return false; }
  if (!checkImage(file.data(), file.size(), kMaxPixels, err)) return false;
  maxDim = std::max(1, maxDim);
  out = ImageData();
  PhotoMeta meta;
  parsePhotoMeta(file.data(), file.size(), meta);
  out.orientation = meta.orientation;
  std::vector<uint8_t> icc = embeddedProfile(file.data(), file.size());
  ColorFix fix = !icc.empty() ? colorFixFromIcc(icc.data(), icc.size()) : meta.adobeRgb ? colorFixAdobeRgb() : ColorFix();
  int w = 0, h = 0, n = 0;
  if (isWicImage(file.data(), file.size())) {  // TIFF, WebP, HEIC, AVIF, JPEG XR: Windows decodes them
    std::vector<uint8_t> wicIcc;
    if (!loadWicImage(file, kMaxPixels, out, wicIcc, err)) return false;
    std::vector<unsigned char>().swap(file);
    if (icc.empty() && !wicIcc.empty()) fix = colorFixFromIcc(wicIcc.data(), wicIcc.size());
    w = out.w;
    h = out.h;
    if (out.is16) {
      linearize16(out.px16, fix);
      while (w > maxDim || h > maxDim) halve(out.px16, w, h);
    } else {
      if (fix.active) fix.apply8(out.px8);
      while (w > maxDim || h > maxDim) halve(out.px8, w, h);
    }
    out.recoloured = fix.active;
    out.w = w;
    out.h = h;
    return true;
  }
  if (stbi_is_16_bit_from_memory(file.data(), (int)file.size())) {
    stbi_us* p = stbi_load_16_from_memory(file.data(), (int)file.size(), &w, &h, &n, 3);
    if (!p) { err = stbi_failure_reason(); return false; }
    std::vector<unsigned char>().swap(file);
    out.px16.assign(p, p + (size_t)w * h * 3);
    stbi_image_free(p);
    linearize16(out.px16, fix);
    out.is16 = true;
    while (w > maxDim || h > maxDim) halve(out.px16, w, h);
  } else {
    stbi_uc* p = stbi_load_from_memory(file.data(), (int)file.size(), &w, &h, &n, 3);
    if (!p) { err = stbi_failure_reason(); return false; }
    std::vector<unsigned char>().swap(file);
    out.px8.assign(p, p + (size_t)w * h * 3);
    stbi_image_free(p);
    if (fix.active) fix.apply8(out.px8);
    while (w > maxDim || h > maxDim) halve(out.px8, w, h);
  }
  out.recoloured = fix.active;
  out.w = w;
  out.h = h;
  return true;
}

bool loadImage(const std::string& path, int maxDim, ImageData& out, std::string& err) {
  try {
    return loadImageImpl(path, maxDim, out, err);
  } catch (const std::bad_alloc&) {  // runs on worker threads: an exception there would end the app
    out = ImageData();
    err = "not enough memory for this image";
    return false;
  }
}

static void writeToFile(void* ctx, void* data, int size) { fwrite(data, 1, (size_t)size, (FILE*)ctx); }

// Puts extra bytes (the photo's information) at a fixed place in the encoder's output.
struct InsertingFile {
  FILE* f;
  size_t at;  // offset in the encoded file
  std::vector<uint8_t> extra;
  size_t pos = 0;
};
static void writeInserting(void* ctx, void* data, int size) {
  auto* s = (InsertingFile*)ctx;
  size_t n = (size_t)size, before = s->pos <= s->at && s->pos + n > s->at ? s->at - s->pos : n;
  fwrite(data, 1, before, s->f);
  if (before < n) {
    fwrite(s->extra.data(), 1, s->extra.size(), s->f);
    fwrite((const char*)data + before, 1, n - before, s->f);
  }
  s->pos += n;
}

// Images are encoded into "<name>.part" and renamed when complete, so a failed export never
// leaves a broken file behind or destroys the one it was replacing.
static bool finishPart(const std::string& part, const std::string& path, bool ok, std::string& err) {
  if (ok && replaceFileU(part, path)) return true;
  deleteFileU(part);
  if (err.empty()) err = "write failed";
  return false;
}

bool writeImage(const std::string& path, const uint8_t* rgb, int w, int h, bool png, int quality, std::string& err,
                const std::string& photo) {
  if (!writableSize(w, h, 3, png)) { err = png ? "too large for PNG here; export smaller" : "JPEG allows up to 65535 px per side"; return false; }
  InsertingFile out{nullptr, png ? 33u : 20u, {}};  // after PNG's IHDR, after JPEG's JFIF header
  if (!photo.empty()) {
    PhotoMeta meta;
    readPhotoMeta(photo, meta);  // a missing original costs the information, not the export
    try {
      MetaOptions o = metaOptions();
      out.extra = png ? pngMetaChunks(meta, o, w, h) : jpegMetaSegments(meta, o, w, h);
    } catch (const std::bad_alloc&) {
      out.extra.clear();
    }
  }
  std::string part = path + ".part";
  FILE* f = ufopen(part, "wb");
  if (!f) { err = "cannot create file"; return false; }
  out.f = f;
  int ok = 0;
  try {
    ok = png ? stbi_write_png_to_func(writeInserting, &out, w, h, 3, rgb, w * 3)
             : stbi_write_jpg_to_func(writeInserting, &out, w, h, 3, rgb, quality);
  } catch (const std::bad_alloc&) {
    err = "not enough memory";
  }
  bool closed = !ferror(f);  // the write callback cannot report a full disk itself
  closed = (fclose(f) == 0) && closed;
  return finishPart(part, path, ok && closed, err);
}

static void appendToVector(void* ctx, void* data, int size) {
  auto* v = (std::vector<uint8_t>*)ctx;
  v->insert(v->end(), (uint8_t*)data, (uint8_t*)data + size);
}

bool encodeJpegMem(const uint8_t* rgb, int w, int h, int quality, std::vector<uint8_t>& out) {
  out.clear();
  if (!writableSize(w, h, 3, false)) return false;
  return stbi_write_jpg_to_func(appendToVector, &out, w, h, 3, rgb, quality) != 0;
}

bool decodeRgbMem(const uint8_t* data, size_t size, std::vector<uint8_t>& rgb, int& w, int& h) {
  std::string err;
  if (!checkImage(data, size, kMaxSmallPixels, err)) return false;
  int n = 0;
  stbi_uc* p = stbi_load_from_memory(data, (int)size, &w, &h, &n, 3);
  if (!p) return false;
  bool ok = true;
  try {
    rgb.assign(p, p + (size_t)w * h * 3);
  } catch (const std::bad_alloc&) {
    ok = false;
  }
  stbi_image_free(p);
  return ok;
}

bool writePngRgba(const std::string& path, const uint8_t* rgba, int w, int h, std::string& err) {
  if (!writableSize(w, h, 4, true)) { err = "image size out of range"; return false; }
  std::string part = path + ".part";
  FILE* f = ufopen(part, "wb");
  if (!f) { err = "cannot create file"; return false; }
  int ok = 0;
  try {
    ok = stbi_write_png_to_func(writeToFile, f, w, h, 4, rgba, w * 4);
  } catch (const std::bad_alloc&) {
    err = "not enough memory";
  }
  bool closed = !ferror(f);  // the write callback cannot report a full disk itself
  closed = (fclose(f) == 0) && closed;
  return finishPart(part, path, ok && closed, err);
}

bool loadRgbaFile(const std::string& path, std::vector<uint8_t>& rgba, int& w, int& h) {
  unsigned long long fsize = 0;
  long long mtime = 0;
  if (!fileInfo(path, fsize, mtime) || fsize > (256ull << 20)) return false;  // AI caches: a few MB
  std::vector<unsigned char> file;
  if (!readFileBytes(path, file)) return false;
  std::string err;
  if (!checkImage(file.data(), file.size(), 128ull << 20, err)) return false;  // magic-eraser patches can be large
  int n = 0;
  stbi_uc* p = stbi_load_from_memory(file.data(), (int)file.size(), &w, &h, &n, 4);
  if (!p) return false;
  bool ok = true;
  try {
    rgba.assign(p, p + (size_t)w * h * 4);
  } catch (const std::bad_alloc&) {
    ok = false;
  }
  stbi_image_free(p);
  return ok;
}
