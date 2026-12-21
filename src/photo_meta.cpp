#include "photo_meta.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "color_profile.h"
#include "platform_win.h"
#include "raw_decode.h"
#include "stb_image.h"
#include "version.h"

namespace {

const size_t kMaxTagBytes = 8 << 10;  // one EXIF value; larger ones are maker data
const size_t kMaxText = 4 << 10;      // one title, caption, name
const size_t kMaxKeywords = 200;
const size_t kMaxXmpBytes = 2 << 20;
const size_t kMaxProfile = 4 << 20;
const size_t kMaxExifOut = 60000;  // a JPEG segment holds 65533 bytes

std::mutex g_mu;
MetaOptions g_opt;

// ---------------------------------------------------------------- text
bool validUtf8(const std::string& s) {
  return s.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0) > 0;
}

// Printable UTF-8, trimmed. Text that is not UTF-8 is taken as the PC's own code page.
std::string cleanText(std::string s, size_t cap = kMaxText) {
  s = s.substr(0, s.find('\0'));
  if (s.size() > cap) {
    s.resize(cap);
    while (!s.empty() && ((uint8_t)s.back() & 0xC0) == 0x80) s.pop_back();  // not in the middle of a character
    if (!s.empty() && (uint8_t)s.back() >= 0xC0) s.pop_back();
  }
  if (!validUtf8(s)) {
    int n = MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(std::max(0, n), L'\0');
    if (n > 0) MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), &w[0], n);
    s = wideToUtf8(w);
  }
  std::string o;
  for (char c : s) {
    if (c == '\r' || (uint8_t)c == 0x7F) continue;
    if ((uint8_t)c < 0x20 && c != '\n') c = ' ';
    o += c;
  }
  size_t a = o.find_first_not_of(" \n"), b = o.find_last_not_of(" \n");
  return a == std::string::npos ? std::string() : o.substr(a, b - a + 1);
}

void setIfEmpty(std::string& dst, const std::string& v) {
  if (dst.empty()) dst = cleanText(v);
}

void addKeyword(PhotoMeta& m, const std::string& raw) {
  std::string k = cleanText(raw, 256);
  if (k.empty() || m.keywords.size() >= kMaxKeywords) return;
  if (std::find(m.keywords.begin(), m.keywords.end(), k) == m.keywords.end()) m.keywords.push_back(k);
}

// ---------------------------------------------------------------- TIFF structure (EXIF)
size_t typeSize(unsigned t) {
  static const uint8_t k[13] = {0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4, 8};
  return t < 13 ? k[t] : 0;
}

struct Tiff {
  const uint8_t* d;
  size_t n;
  bool le;
  bool has(size_t o, size_t len) const { return o <= n && len <= n - o; }
  uint32_t r16(size_t o) const {
    if (!has(o, 2)) return 0;
    return le ? d[o] | (d[o + 1] << 8) : (d[o] << 8) | d[o + 1];
  }
  uint32_t r32(size_t o) const { return le ? r16(o) | (r16(o + 2) << 16) : (r16(o) << 16) | r16(o + 2); }
};

struct Entry {
  unsigned id, type;
  uint32_t count;
  size_t off, bytes;  // where the value is
};

// Calls fn for every entry whose value lies inside the data.
template <class Fn>
void eachEntry(const Tiff& t, size_t ifd, Fn fn) {
  if (ifd < 8 || !t.has(ifd, 2)) return;
  unsigned count = std::min(t.r16(ifd), 512u);
  for (unsigned i = 0; i < count; i++) {
    size_t e = ifd + 2 + i * 12;
    if (!t.has(e, 12)) return;
    Entry x{t.r16(e), t.r16(e + 2), t.r32(e + 4), 0, 0};
    size_t unit = typeSize(x.type);
    if (!unit || x.count == 0 || x.count > t.n / unit) continue;
    x.bytes = unit * x.count;
    x.off = x.bytes <= 4 ? e + 8 : t.r32(e + 8);
    if (t.has(x.off, x.bytes)) fn(x);
  }
}

MetaTag takeTag(const Tiff& t, const Entry& e) {
  MetaTag g;
  g.id = (uint16_t)e.id;
  g.type = (uint16_t)e.type;
  g.count = e.count;
  g.v.assign(t.d + e.off, t.d + e.off + e.bytes);
  size_t unit = typeSize(e.type) / (e.type == 5 || e.type == 10 ? 2 : 1);
  if (!t.le && unit > 1)
    for (size_t i = 0; i + unit <= g.v.size(); i += unit) std::reverse(g.v.begin() + i, g.v.begin() + i + unit);
  return g;
}

std::string tagText(const MetaTag& g) {
  if (g.id >= 0x9C9B && g.id <= 0x9C9F) {  // Windows' own fields: UTF-16
    std::wstring w;
    for (size_t i = 0; i + 1 < g.v.size(); i += 2) w += (wchar_t)(g.v[i] | (g.v[i + 1] << 8));
    return wideToUtf8(w.substr(0, w.find(L'\0')));
  }
  return std::string(g.v.begin(), g.v.end());
}

const MetaTag* findTag(const std::vector<MetaTag>& v, unsigned id) {
  for (const MetaTag& t : v)
    if (t.id == id) return &t;
  return nullptr;
}

void addTag(std::vector<MetaTag>& v, MetaTag&& t) {
  if (v.size() < 256 && !findTag(v, t.id)) v.push_back(std::move(t));
}

void parseXmp(const std::string& x, PhotoMeta& m);
void parseIptc(const uint8_t* d, size_t n, PhotoMeta& m);
void parseJpeg(const uint8_t* d, size_t n, PhotoMeta& m, int depth);

void readExifIfd(const Tiff& t, size_t off, PhotoMeta& m) {
  size_t interop = 0;
  eachEntry(t, off, [&](const Entry& e) {
    switch (e.id) {
      case 0xA005: interop = t.r32(e.off); return;  // only its AdobeRGB mark matters here
      case 0x927C:  // maker note: its offsets would point nowhere in the new file
      case 0xA001: case 0xA002: case 0xA003:  // colour space and size: written for the new file
      case 0x9102: case 0xA302: case 0xA40B: case 0xA500: case 0xEA1C: case 0xEA1D:  // the old pixels, padding
        return;
    }
    if (e.bytes <= kMaxTagBytes) addTag(m.exif, takeTag(t, e));
  });
  if (interop)
    eachEntry(t, interop, [&](const Entry& e) {
      if (e.id == 1 && e.bytes >= 3 && std::memcmp(t.d + e.off, "R03", 3) == 0) m.adobeRgb = true;
    });
}

void readGpsIfd(const Tiff& t, size_t off, PhotoMeta& m) {
  eachEntry(t, off, [&](const Entry& e) {
    if (e.bytes <= 1024) addTag(m.gps, takeTag(t, e));
  });
}

enum TiffPart { PART_MAIN, PART_EXIF, PART_GPS };  // CR3 keeps each part in a TIFF of its own

void parseTiff(const uint8_t* d, size_t n, PhotoMeta& m, TiffPart part, int depth) {
  if (n < 8 || !((d[0] == 'I' && d[1] == 'I') || (d[0] == 'M' && d[1] == 'M'))) return;
  Tiff t{d, n, d[0] == 'I'};
  unsigned magic = t.r16(2);  // TIFF, Olympus RAW (twice), Panasonic RAW, JPEG XR
  if (magic != 42 && magic != 0x4F52 && magic != 0x5352 && magic != 0x55 && magic != 0x01BC) return;
  size_t ifd = t.r32(4);
  if (part == PART_EXIF) return readExifIfd(t, ifd, m);
  if (part == PART_GPS) return readGpsIfd(t, ifd, m);
  size_t exif = 0, gps = 0, preview = 0, previewLen = 0;
  eachEntry(t, ifd, [&](const Entry& e) {
    switch (e.id) {
      case 0x8769: exif = t.r32(e.off); return;
      case 0x8825: gps = t.r32(e.off); return;
      case 0x0112: {
        unsigned o = e.type == 3 ? t.r16(e.off) : 0;
        if (o >= 1 && o <= 8) m.orientation = (int)o;
        return;
      }
      case 0x02BC:
        if (e.bytes <= kMaxXmpBytes) parseXmp(std::string((const char*)d + e.off, e.bytes), m);
        return;
      case 0x83BB: parseIptc(d + e.off, e.bytes, m); return;
      case 0x002E:  // Panasonic: the full EXIF is inside the embedded JPEG
        if (magic == 0x55) preview = e.off, previewLen = e.bytes;
        return;
      case 0x010E: case 0x010F: case 0x0110: case 0x0132: case 0x013B: case 0x4746: case 0x4749: case 0x8298:
      case 0x9C9B: case 0x9C9C: case 0x9C9D: case 0x9C9E: case 0x9C9F:
        if (e.bytes <= kMaxTagBytes) addTag(m.ifd0, takeTag(t, e));
        return;
    }
  });
  if (exif) readExifIfd(t, exif, m);
  if (gps) readGpsIfd(t, gps, m);
  if (previewLen && depth < 2) parseJpeg(d + preview, previewLen, m, depth + 1);
}

// ---------------------------------------------------------------- IPTC
void parseIptc(const uint8_t* d, size_t n, PhotoMeta& m) {
  size_t i = 0;
  while (i + 5 <= n && d[i] == 0x1C) {
    unsigned rec = d[i + 1], ds = d[i + 2];
    size_t len = ((size_t)d[i + 3] << 8) | d[i + 4];
    if (len > 0x7FFF || len > n - i - 5) return;
    if (rec == 2 && len > 0) {
      std::string v((const char*)d + i + 5, std::min(len, kMaxText * 2));
      switch (ds) {
        case 5: setIfEmpty(m.title, v); break;
        case 25: addKeyword(m, v); break;
        case 80: setIfEmpty(m.artist, v); break;
        case 90: setIfEmpty(m.city, v); break;
        case 95: setIfEmpty(m.state, v); break;
        case 101: setIfEmpty(m.country, v); break;
        case 110: setIfEmpty(m.credit, v); break;
        case 116: setIfEmpty(m.copyright, v); break;
        case 120: setIfEmpty(m.caption, v); break;
      }
    }
    i += 5 + len;
  }
}

size_t beSize(const uint8_t* p) { return ((size_t)p[0] << 24) | ((size_t)p[1] << 16) | ((size_t)p[2] << 8) | p[3]; }

// Photoshop's resource list; the IPTC record is number 0x0404.
void parsePhotoshop(const uint8_t* d, size_t n, PhotoMeta& m) {
  size_t i = 0;
  while (i + 12 <= n && std::memcmp(d + i, "8BIM", 4) == 0) {
    unsigned id = (d[i + 4] << 8) | d[i + 5];
    size_t name = (size_t)d[i + 6] + 1;
    name += name & 1;
    size_t p = i + 6 + name;
    if (p + 4 > n) return;
    size_t len = beSize(d + p);
    p += 4;
    if (len > n - p) return;
    if (id == 0x0404) return parseIptc(d + p, len, m);
    i = p + len + (len & 1);
  }
}

// ---------------------------------------------------------------- XMP
// Only a few well-known fields are looked up by name, so no XML parser is exposed to the file.
std::string unescapeXml(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); i++) {
    size_t e = s[i] == '&' ? s.find(';', i) : std::string::npos;
    if (e == std::string::npos || e - i > 10) {
      o += s[i];
      continue;
    }
    std::string n = s.substr(i + 1, e - i - 1);
    if (n == "amp") o += '&';
    else if (n == "lt") o += '<';
    else if (n == "gt") o += '>';
    else if (n == "quot") o += '"';
    else if (n == "apos") o += '\'';
    else if (n.size() > 1 && n[0] == '#') {
      bool hex = n[1] == 'x' || n[1] == 'X';
      unsigned long c = std::strtoul(n.c_str() + (hex ? 2 : 1), nullptr, hex ? 16 : 10);
      if (c >= 0x20 && c < 0xD800) o += wideToUtf8(std::wstring(1, (wchar_t)c));
    }
    i = e;
  }
  return o;
}

// The items of <name> ... <rdf:li>text</rdf:li> ... </name>.
std::vector<std::string> xmpItems(const std::string& x, const std::string& name) {
  std::vector<std::string> out;
  size_t a = x.find("<" + name);
  if (a == std::string::npos) return out;
  size_t end = x.find("</" + name + ">", a);
  if (end == std::string::npos) return out;
  while (out.size() < kMaxKeywords) {
    a = x.find("<rdf:li", a);
    if (a == std::string::npos || a > end) break;
    size_t s = x.find('>', a);
    if (s == std::string::npos || s > end) break;
    a = s + 1;
    if (x[s - 1] == '/') continue;  // <rdf:li/>
    size_t e = x.find('<', a);
    if (e == std::string::npos || e > end) break;
    out.push_back(unescapeXml(x.substr(a, std::min(e - a, kMaxText * 2))));
    a = e;
  }
  return out;
}

// name="value" or <name>value</name>.
std::string xmpValue(const std::string& x, const std::string& name) {
  size_t a = x.find(name + "=");
  if (a != std::string::npos && a + name.size() + 1 < x.size()) {
    char q = x[a + name.size() + 1];
    size_t s = a + name.size() + 2, e = x.find(q, s);
    if ((q == '"' || q == '\'') && e != std::string::npos) return unescapeXml(x.substr(s, std::min(e - s, kMaxText * 2)));
  }
  a = x.find("<" + name + ">");
  if (a == std::string::npos) return "";
  a += name.size() + 2;
  size_t e = x.find('<', a);
  return e == std::string::npos ? "" : unescapeXml(x.substr(a, std::min(e - a, kMaxText * 2)));
}

void parseXmp(const std::string& x, PhotoMeta& m) {
  if (x.empty() || x.size() > kMaxXmpBytes) return;
  auto first = [&](const char* name, std::string& dst) {
    std::vector<std::string> v = xmpItems(x, name);
    if (!v.empty()) setIfEmpty(dst, v[0]);
  };
  first("dc:title", m.title);
  first("dc:description", m.caption);
  first("dc:creator", m.artist);
  first("dc:rights", m.copyright);
  for (const std::string& k : xmpItems(x, "dc:subject")) addKeyword(m, k);
  setIfEmpty(m.credit, xmpValue(x, "photoshop:Credit"));
  setIfEmpty(m.city, xmpValue(x, "photoshop:City"));
  setIfEmpty(m.state, xmpValue(x, "photoshop:State"));
  setIfEmpty(m.country, xmpValue(x, "photoshop:Country"));
  int r = std::atoi(xmpValue(x, "xmp:Rating").c_str());
  if (!m.rating && r >= 1 && r <= 5) m.rating = r;
}

// ---------------------------------------------------------------- containers
void parseExifBlock(const uint8_t* d, size_t n, PhotoMeta& m, int depth) {
  if (n > 6 && std::memcmp(d, "Exif\0", 5) == 0) d += 6, n -= 6;
  parseTiff(d, n, m, PART_MAIN, depth);
}

// Calls fn(marker, data, length) for each segment before the picture data.
template <class Fn>
void eachSegment(const uint8_t* d, size_t n, Fn fn) {
  if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) return;
  size_t i = 2;
  while (i + 4 <= n && d[i] == 0xFF) {
    uint8_t mk = d[i + 1];
    if (mk == 0xFF) {  // fill byte
      i++;
      continue;
    }
    if (mk == 0xD9 || mk == 0xDA) return;
    size_t len = ((size_t)d[i + 2] << 8) | d[i + 3];
    if (len < 2 || len > n - i - 2) return;
    fn(mk, d + i + 4, len - 2);
    i += 2 + len;
  }
}

// Each with its closing 0, which is part of the marker.
const char kXmpHead[] = "http://ns.adobe.com/xap/1.0/";
const char kPsHead[] = "Photoshop 3.0";
const char kIccHead[] = "ICC_PROFILE";

void parseJpeg(const uint8_t* d, size_t n, PhotoMeta& m, int depth) {
  std::string xmp;
  const uint8_t* ps = nullptr;
  size_t psLen = 0;
  bool exif = false;
  eachSegment(d, n, [&](uint8_t mk, const uint8_t* p, size_t len) {
    if (mk == 0xE1 && !exif && len > 6 && std::memcmp(p, "Exif\0", 5) == 0) {
      exif = true;
      parseExifBlock(p, len, m, depth);
    } else if (mk == 0xE1 && xmp.empty() && len > sizeof(kXmpHead) && std::memcmp(p, kXmpHead, sizeof(kXmpHead)) == 0) {
      xmp.assign((const char*)p + sizeof(kXmpHead), len - sizeof(kXmpHead));
    } else if (mk == 0xED && !ps && len > sizeof(kPsHead) && std::memcmp(p, kPsHead, sizeof(kPsHead)) == 0) {
      ps = p + sizeof(kPsHead);
      psLen = len - sizeof(kPsHead);
    }
  });
  parseXmp(xmp, m);  // newer programs keep this one up to date: it wins over IPTC
  if (ps) parsePhotoshop(ps, psLen, m);
}

template <class Fn>
void eachPngChunk(const uint8_t* d, size_t n, Fn fn) {
  size_t i = 8;
  while (i + 12 <= n) {
    size_t len = beSize(d + i);
    if (len > n - i - 12) return;
    fn((const char*)d + i + 4, d + i + 8, len);
    i += 12 + len;
  }
}

template <class Fn>
void eachRiffChunk(const uint8_t* d, size_t n, Fn fn) {
  size_t i = 12;
  while (i + 8 <= n) {
    size_t len = d[i + 4] | (d[i + 5] << 8) | (d[i + 6] << 16) | ((size_t)d[i + 7] << 24);
    if (len > n - i - 8) return;
    fn((const char*)d + i, d + i + 8, len);
    i += 8 + len + (len & 1);
  }
}

bool isPng(const uint8_t* d, size_t n) { return n > 20 && std::memcmp(d, "\x89PNG\r\n\x1a\n", 8) == 0; }
bool isWebp(const uint8_t* d, size_t n) { return n > 20 && std::memcmp(d, "RIFF", 4) == 0 && std::memcmp(d + 8, "WEBP", 4) == 0; }
bool isBoxed(const uint8_t* d, size_t n) { return n > 20 && std::memcmp(d + 4, "ftyp", 4) == 0; }

// Canon CR3: moov > uuid (Canon) > CMT1 (main), CMT2 (EXIF), CMT4 (GPS).
void parseCr3(const uint8_t* d, size_t n, PhotoMeta& m, int depth, int& budget) {
  static const uint8_t kCanon[16] = {0x85, 0xC0, 0xB6, 0x87, 0x82, 0x0F, 0x11, 0xE0,
                                     0x81, 0x11, 0xF4, 0xCE, 0x46, 0x2B, 0x6A, 0x48};
  size_t i = 0;
  while (i + 8 <= n && --budget > 0) {
    uint64_t len = beSize(d + i);
    size_t head = 8;
    if (len == 1 && i + 16 <= n) {
      len = ((uint64_t)beSize(d + i + 8) << 32) | beSize(d + i + 12);
      head = 16;
    } else if (len == 0) {
      len = n - i;
    }
    if (len < head || len > n - i) return;
    const char* type = (const char*)d + i + 4;
    const uint8_t* p = d + i + head;
    size_t pn = (size_t)len - head;
    auto is = [&](const char* name) { return std::memcmp(type, name, 4) == 0; };
    if (is("CMT1")) parseTiff(p, pn, m, PART_MAIN, 0);
    else if (is("CMT2")) parseTiff(p, pn, m, PART_EXIF, 0);
    else if (is("CMT4")) parseTiff(p, pn, m, PART_GPS, 0);
    else if (depth < 3 && is("moov")) parseCr3(p, pn, m, depth + 1, budget);
    else if (depth < 3 && is("uuid") && pn > 16 && std::memcmp(p, kCanon, 16) == 0) parseCr3(p + 16, pn - 16, m, depth + 1, budget);
    i += (size_t)len;
  }
}

// HEIC/AVIF: the EXIF item starts with its own marker, wherever the file puts it.
void parseHeif(const uint8_t* d, size_t n, PhotoMeta& m) {
  static const uint8_t kI[10] = {'E', 'x', 'i', 'f', 0, 0, 'I', 'I', 42, 0};
  static const uint8_t kM[10] = {'E', 'x', 'i', 'f', 0, 0, 'M', 'M', 0, 42};
  const uint8_t *end = d + n, *a = std::search(d, end, kI, kI + 10);
  if (a == end) a = std::search(d, end, kM, kM + 10);
  if (a != end) parseExifBlock(a, (size_t)(end - a), m, 0);
  static const char kX0[] = "<x:xmpmeta", kX1[] = "</x:xmpmeta>";
  const uint8_t* x = std::search(d, end, kX0, kX0 + sizeof(kX0) - 1);
  const uint8_t* e = std::search(x, end, kX1, kX1 + sizeof(kX1) - 1);
  if (e != end && (size_t)(e - x) <= kMaxXmpBytes) parseXmp(std::string((const char*)x, (size_t)(e - x)), m);
  m.orientation = 1;  // the format rotates the picture itself; this value is only a note
}

// ---------------------------------------------------------------- writing
void put16(std::vector<uint8_t>& b, unsigned v) {
  b.push_back((uint8_t)v);
  b.push_back((uint8_t)(v >> 8));
}
void put32(std::vector<uint8_t>& b, uint32_t v) {
  put16(b, v & 0xFFFF);
  put16(b, v >> 16);
}
void putBe16(std::vector<uint8_t>& b, unsigned v) {
  b.push_back((uint8_t)(v >> 8));
  b.push_back((uint8_t)v);
}
void putBe32(std::vector<uint8_t>& b, uint32_t v) {
  putBe16(b, v >> 16);
  putBe16(b, v & 0xFFFF);
}
void putStr(std::vector<uint8_t>& b, const std::string& s) { b.insert(b.end(), s.begin(), s.end()); }

MetaTag textTag(unsigned id, const std::string& s) {
  MetaTag t;
  t.id = (uint16_t)id;
  t.type = 2;
  t.v.assign(s.begin(), s.end());
  t.v.push_back(0);
  t.count = (uint32_t)t.v.size();
  return t;
}
MetaTag numTag(unsigned id, unsigned type, uint32_t v) {  // type 3 (short) or 4 (long)
  MetaTag t;
  t.id = (uint16_t)id;
  t.type = (uint16_t)type;
  t.count = 1;
  if (type == 3) put16(t.v, v);
  else put32(t.v, v);
  return t;
}
MetaTag ratioTag(unsigned id, uint32_t num, uint32_t den) {
  MetaTag t;
  t.id = (uint16_t)id;
  t.type = 5;
  t.count = 1;
  put32(t.v, num);
  put32(t.v, std::max(1u, den));
  return t;
}
void setTag(std::vector<MetaTag>& v, MetaTag&& t) {
  v.erase(std::remove_if(v.begin(), v.end(), [&](const MetaTag& x) { return x.id == t.id; }), v.end());
  v.push_back(std::move(t));
}

size_t ifdBytes(const std::vector<MetaTag>& v) {
  size_t n = 2 + v.size() * 12 + 4;
  for (const MetaTag& t : v) n += t.v.size() > 4 ? t.v.size() + (t.v.size() & 1) : 0;
  return n;
}

void writeIfd(std::vector<uint8_t>& b, std::vector<MetaTag> v) {
  std::sort(v.begin(), v.end(), [](const MetaTag& a, const MetaTag& c) { return a.id < c.id; });
  size_t data = b.size() + 2 + v.size() * 12 + 4;
  std::vector<uint8_t> tail;
  put16(b, (unsigned)v.size());
  for (const MetaTag& t : v) {
    put16(b, t.id);
    put16(b, t.type);
    put32(b, t.count);
    if (t.v.size() <= 4) {
      for (size_t i = 0; i < 4; i++) b.push_back(i < t.v.size() ? t.v[i] : 0);
    } else {
      put32(b, (uint32_t)(data + tail.size()));
      tail.insert(tail.end(), t.v.begin(), t.v.end());
      if (tail.size() & 1) tail.push_back(0);
    }
  }
  put32(b, 0);
  b.insert(b.end(), tail.begin(), tail.end());
}

std::string artistFor(const PhotoMeta& m, const MetaOptions& o) {
  std::string own = cleanText(o.artist);
  return own.empty() ? m.artist : own;
}
std::string copyrightFor(const PhotoMeta& m, const MetaOptions& o) {
  std::string own = cleanText(o.copyright);
  return own.empty() ? m.copyright : own;
}

std::string timeText(const std::tm& t) {
  char buf[32];
  return std::strftime(buf, sizeof(buf), "%Y:%m:%d %H:%M:%S", &t) ? buf : "";
}

// The EXIF block (a small TIFF); empty when there is nothing to say.
std::vector<uint8_t> buildExif(const PhotoMeta& m, const MetaOptions& o, int w, int h) {
  std::string artist = artistFor(m, o), copyright = copyrightFor(m, o);
  std::vector<MetaTag> main, exif, gps;
  if (o.keep != META_CREDIT_ONLY) {
    main = m.ifd0;
    exif = m.exif;
    if (o.keep == META_ALL) gps = m.gps;
    main.erase(std::remove_if(main.begin(), main.end(),
                              [&](const MetaTag& t) {
                                return t.id == 0x013B || t.id == 0x8298 || (t.id == 0x9C9D && artist != m.artist);
                              }),
               main.end());
    setTag(main, numTag(0x0112, 3, 1));  // the pixels are already upright
    setTag(main, textTag(0x0131, "Circle Room " CR_VERSION_STR));
    std::time_t now = std::time(nullptr);
    std::tm lt{};
    // "Changed" is now, unless that field holds the only date the photo has.
    if ((findTag(exif, 0x9003) || !findTag(main, 0x0132)) && localtime_s(&lt, &now) == 0) setTag(main, textTag(0x0132, timeText(lt)));
    if (!findTag(exif, 0x9000)) {
      MetaTag v;
      v.id = 0x9000;  // EXIF version
      v.type = 7;
      v.count = 4;
      v.v = {'0', '2', '3', '2'};
      exif.push_back(v);
    }
    setTag(exif, numTag(0xA001, 3, 1));  // sRGB
    setTag(exif, numTag(0xA002, 4, (uint32_t)w));
    setTag(exif, numTag(0xA003, 4, (uint32_t)h));
  }
  if (!artist.empty()) setTag(main, textTag(0x013B, artist));
  if (!copyright.empty()) setTag(main, textTag(0x8298, copyright));
  if (main.empty()) return {};
  // Too big for one segment: the largest values go first (comments, never the short facts).
  while (ifdBytes(main) + ifdBytes(exif) + ifdBytes(gps) + 64 > kMaxExifOut) {
    std::vector<MetaTag>* from = nullptr;
    size_t at = 0, big = 0;
    for (std::vector<MetaTag>* v : {&main, &exif, &gps})
      for (size_t i = 0; i < v->size(); i++)
        if ((*v)[i].v.size() > big) {
          big = (*v)[i].v.size();
          at = i;
          from = v;
        }
    if (!from) break;
    from->erase(from->begin() + (std::ptrdiff_t)at);
  }
  if (!exif.empty()) setTag(main, numTag(0x8769, 4, 0));
  if (!gps.empty()) setTag(main, numTag(0x8825, 4, 0));
  size_t atExif = 8 + ifdBytes(main), atGps = atExif + (exif.empty() ? 0 : ifdBytes(exif));
  if (!exif.empty()) setTag(main, numTag(0x8769, 4, (uint32_t)atExif));
  if (!gps.empty()) setTag(main, numTag(0x8825, 4, (uint32_t)atGps));
  std::vector<uint8_t> b = {'I', 'I', 42, 0, 8, 0, 0, 0};
  writeIfd(b, main);
  if (!exif.empty()) writeIfd(b, exif);
  if (!gps.empty()) writeIfd(b, gps);
  return b;
}

std::string xmlText(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else o += c;
  }
  return o;
}

// The text fields an export keeps, after the options.
PhotoMeta keptText(const PhotoMeta& m, const MetaOptions& o) {
  PhotoMeta k;
  k.artist = artistFor(m, o);
  k.copyright = copyrightFor(m, o);
  if (o.keep == META_CREDIT_ONLY) return k;
  k.title = m.title;
  k.caption = m.caption;
  k.credit = m.credit;
  k.keywords = m.keywords;
  k.rating = m.rating;
  if (o.keep == META_ALL) {
    k.city = m.city;
    k.state = m.state;
    k.country = m.country;
  }
  return k;
}

std::string buildXmp(const PhotoMeta& k) {
  std::string body;
  auto wrap = [](const std::string& name, const std::string& v) { return "<" + name + ">" + v + "</" + name + ">"; };
  auto alt = [&](const char* name, const std::string& v) {
    if (!v.empty()) body += wrap(name, "<rdf:Alt><rdf:li xml:lang=\"x-default\">" + xmlText(v) + "</rdf:li></rdf:Alt>");
  };
  auto plain = [&](const char* name, const std::string& v) {
    if (!v.empty()) body += wrap(name, xmlText(v));
  };
  alt("dc:title", k.title);
  alt("dc:description", k.caption);
  alt("dc:rights", k.copyright);
  if (!k.artist.empty()) body += wrap("dc:creator", "<rdf:Seq>" + wrap("rdf:li", xmlText(k.artist)) + "</rdf:Seq>");
  if (!k.copyright.empty()) body += wrap("xmpRights:Marked", "True");
  if (!k.keywords.empty()) {
    std::string li;
    for (const std::string& s : k.keywords)
      if (body.size() + li.size() < 40000) li += wrap("rdf:li", xmlText(s));
    body += wrap("dc:subject", "<rdf:Bag>" + li + "</rdf:Bag>");
  }
  if (k.rating) plain("xmp:Rating", std::to_string(k.rating));
  plain("photoshop:Credit", k.credit);
  plain("photoshop:City", k.city);
  plain("photoshop:State", k.state);
  plain("photoshop:Country", k.country);
  if (body.empty()) return "";
  return "<?xpacket begin=\"\xEF\xBB\xBF\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?><x:xmpmeta xmlns:x=\"adobe:ns:meta/\">"
         "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\"><rdf:Description rdf:about=\"\" "
         "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\" "
         "xmlns:xmpRights=\"http://ns.adobe.com/xap/1.0/rights/\" xmlns:photoshop=\"http://ns.adobe.com/photoshop/1.0/\">" +
         body + "</rdf:Description></rdf:RDF></x:xmpmeta><?xpacket end=\"w\"?>";
}

std::vector<uint8_t> buildIptc(const PhotoMeta& k) {
  std::vector<uint8_t> b = {0x1C, 1, 90, 0, 3, 0x1B, '%', 'G', 0x1C, 2, 0, 0, 2, 0, 4};  // UTF-8, record version 4
  const size_t head = b.size();
  auto put = [&](int ds, const std::string& v) {
    if (v.empty() || b.size() + v.size() > 50000) return;
    b.insert(b.end(), {0x1C, 2, (uint8_t)ds});
    putBe16(b, (unsigned)v.size());
    putStr(b, v);
  };
  put(5, k.title);
  for (const std::string& s : k.keywords) put(25, s);
  put(80, k.artist);
  put(90, k.city);
  put(95, k.state);
  put(101, k.country);
  put(110, k.credit);
  put(116, k.copyright);
  put(120, k.caption);
  if (b.size() == head) b.clear();
  return b;
}

void segment(std::vector<uint8_t>& out, uint8_t marker, const void* head, size_t headLen, const uint8_t* d, size_t n) {
  if (headLen + n + 2 > 65535) return;
  out.push_back(0xFF);
  out.push_back(marker);
  putBe16(out, (unsigned)(headLen + n + 2));
  out.insert(out.end(), (const uint8_t*)head, (const uint8_t*)head + headLen);
  out.insert(out.end(), d, d + n);
}

void pngChunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data) {
  putBe32(out, (uint32_t)data.size());
  size_t from = out.size();
  putStr(out, type);
  out.insert(out.end(), data.begin(), data.end());
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = from; i < out.size(); i++) {
    c ^= out[i];
    for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0xEDB88320u : c >> 1;
  }
  putBe32(out, ~c);
}

// A RAW file's facts from LibRaw, for what its EXIF does not say (the lens, often).
void addRawFacts(const RawFacts& f, PhotoMeta& m) {
  auto text = [](std::vector<MetaTag>& v, unsigned id, const std::string& s) {
    std::string c = cleanText(s, 256);
    if (!c.empty()) addTag(v, textTag(id, c));
  };
  auto ratio = [&](unsigned id, double x) {
    if (x > 0 && x < 100000) addTag(m.exif, ratioTag(id, (uint32_t)(x * 1000 + 0.5), 1000));
  };
  text(m.ifd0, 0x010F, f.make);
  text(m.ifd0, 0x0110, f.model);
  text(m.exif, 0xA434, f.lens);
  setIfEmpty(m.artist, f.artist);
  if (f.shutter > 0.00001 && f.shutter < 0.5) addTag(m.exif, ratioTag(0x829A, 1, (uint32_t)(1 / f.shutter + 0.5)));  // 1/250 s
  else ratio(0x829A, f.shutter);
  ratio(0x829D, f.aperture);
  ratio(0x920A, f.focal);
  if (f.iso >= 1 && f.iso < 65535) addTag(m.exif, numTag(0x8827, 3, (uint32_t)(f.iso + 0.5)));
  std::time_t shot = (std::time_t)f.shotTime;
  std::tm lt{};
  if (f.shotTime > 0 && localtime_s(&lt, &shot) == 0) addTag(m.exif, textTag(0x9003, timeText(lt)));
}

}  // namespace

void setMetaOptions(const MetaOptions& o) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_opt = o;
  if (g_opt.keep < 0 || g_opt.keep >= META_KEEP_COUNT) g_opt.keep = META_NO_PLACE;
}

MetaOptions metaOptions() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_opt;
}

void parsePhotoMeta(const uint8_t* d, size_t n, PhotoMeta& m) {
  if (!d || n < 16) return;
  if (d[0] == 0xFF && d[1] == 0xD8) {
    parseJpeg(d, n, m, 0);
  } else if (isPng(d, n)) {
    eachPngChunk(d, n, [&](const char* type, const uint8_t* p, size_t len) {
      static const char kKey[] = "XML:com.adobe.xmp";  // then: not compressed, 0, two empty language fields
      if (std::memcmp(type, "eXIf", 4) == 0) parseExifBlock(p, len, m, 0);
      else if (std::memcmp(type, "iTXt", 4) == 0 && len > sizeof(kKey) + 4 && len <= kMaxXmpBytes &&
               std::memcmp(p, kKey, sizeof(kKey)) == 0 && p[sizeof(kKey)] == 0)
        parseXmp(std::string((const char*)p + sizeof(kKey), len - sizeof(kKey)), m);
    });
  } else if (isWebp(d, n)) {
    eachRiffChunk(d, n, [&](const char* type, const uint8_t* p, size_t len) {
      if (std::memcmp(type, "EXIF", 4) == 0) parseExifBlock(p, len, m, 0);
      else if (std::memcmp(type, "XMP ", 4) == 0 && len <= kMaxXmpBytes) parseXmp(std::string((const char*)p, len), m);
    });
  } else if (isBoxed(d, n)) {
    int budget = 2000;
    if (std::memcmp(d + 8, "crx ", 4) == 0) parseCr3(d, n, m, 0, budget);
    else parseHeif(d, n, m);
  } else if (n > 100 && std::memcmp(d, "FUJIFILMCCD-RAW", 15) == 0) {
    size_t off = beSize(d + 84), len = beSize(d + 88);
    if (off <= n && len <= n - off) parseJpeg(d + off, len, m, 1);
  } else {
    parseTiff(d, n, m, PART_MAIN, 0);
  }
  // The plain EXIF fields fill what XMP and IPTC did not say.
  if (const MetaTag* t = findTag(m.ifd0, 0x9C9D)) setIfEmpty(m.artist, tagText(*t));
  if (const MetaTag* t = findTag(m.ifd0, 0x013B)) setIfEmpty(m.artist, tagText(*t));
  if (const MetaTag* t = findTag(m.ifd0, 0x8298)) setIfEmpty(m.copyright, tagText(*t));
}

bool readPhotoMeta(const std::string& path, PhotoMeta& m) {
  m = PhotoMeta();
  try {
    unsigned long long size = 0;
    long long mtime = 0;
    std::vector<unsigned char> file;
    if (!fileInfo(path, size, mtime) || size == 0 || size > (1ull << 30) || !readFileBytes(path, file)) return false;
    parsePhotoMeta(file.data(), file.size(), m);
    RawFacts f;
    if (isRawFile(path) && rawFacts(file.data(), file.size(), f)) addRawFacts(f, m);
    return true;
  } catch (const std::exception&) {  // out of memory: the export goes on without the information
    return false;
  }
}

std::vector<uint8_t> embeddedProfile(const uint8_t* d, size_t n) {
  std::vector<uint8_t> out;
  if (!d || n < 16) return out;
  if (d[0] == 0xFF && d[1] == 0xD8) {
    std::vector<std::pair<const uint8_t*, size_t>> part(256);
    size_t total = 0;
    unsigned count = 0;
    eachSegment(d, n, [&](uint8_t mk, const uint8_t* p, size_t len) {
      const size_t head = sizeof(kIccHead) + 2;  // name, number of this piece, how many pieces
      if (mk != 0xE2 || len <= head || std::memcmp(p, kIccHead, sizeof(kIccHead)) != 0 || part[p[head - 2]].first) return;
      count = p[head - 1];
      part[p[head - 2]] = {p + head, len - head};
      total += len - head;
    });
    if (!count || total > kMaxProfile) return out;
    for (unsigned i = 1; i <= count; i++) {
      if (!part[i].first) return {};  // a piece is missing
      out.insert(out.end(), part[i].first, part[i].first + part[i].second);
    }
  } else if (isPng(d, n)) {
    eachPngChunk(d, n, [&](const char* type, const uint8_t* p, size_t len) {
      if (std::memcmp(type, "iCCP", 4) != 0 || !out.empty()) return;
      const uint8_t* z = (const uint8_t*)std::memchr(p, 0, std::min<size_t>(len, 80));
      if (!z || (size_t)(z - p) + 2 >= len || z[1] != 0) return;
      size_t zn = len - (size_t)(z - p) - 2;
      if (zn > kMaxProfile) return;
      std::vector<char> buf(kMaxProfile);  // fixed: a small chunk cannot unpack into gigabytes
      int got = stbi_zlib_decode_buffer(buf.data(), (int)buf.size(), (const char*)z + 2, (int)zn);
      if (got > 0) out.assign(buf.begin(), buf.begin() + got);
    });
  } else if (isWebp(d, n)) {
    eachRiffChunk(d, n, [&](const char* type, const uint8_t* p, size_t len) {
      if (std::memcmp(type, "ICCP", 4) == 0 && out.empty() && len <= kMaxProfile) out.assign(p, p + len);
    });
  } else if ((d[0] == 'I' && d[1] == 'I') || (d[0] == 'M' && d[1] == 'M')) {
    Tiff t{d, n, d[0] == 'I'};
    eachEntry(t, t.r32(4), [&](const Entry& e) {
      if (e.id == 0x8773 && out.empty() && e.bytes <= kMaxProfile) out.assign(d + e.off, d + e.off + e.bytes);
    });
  }
  return out;
}

std::vector<uint8_t> jpegMetaSegments(const PhotoMeta& m, const MetaOptions& o, int w, int h) {
  std::vector<uint8_t> out;
  PhotoMeta k = keptText(m, o);
  std::vector<uint8_t> exif = buildExif(m, o, w, h);
  if (!exif.empty()) segment(out, 0xE1, "Exif\0", 6, exif.data(), exif.size());
  std::string xmp = buildXmp(k);
  if (!xmp.empty()) segment(out, 0xE1, kXmpHead, sizeof(kXmpHead), (const uint8_t*)xmp.data(), xmp.size());
  std::vector<uint8_t> iptc = buildIptc(k);
  if (!iptc.empty()) {
    std::vector<uint8_t> ps = {'8', 'B', 'I', 'M', 0x04, 0x04, 0, 0};
    putBe32(ps, (uint32_t)iptc.size());
    ps.insert(ps.end(), iptc.begin(), iptc.end());
    if (iptc.size() & 1) ps.push_back(0);
    segment(out, 0xED, kPsHead, sizeof(kPsHead), ps.data(), ps.size());
  }
  const std::vector<uint8_t>& icc = srgbProfile();
  const uint8_t head[14] = {'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0, 1, 1};
  segment(out, 0xE2, head, sizeof(head), icc.data(), icc.size());
  return out;
}

std::vector<uint8_t> pngMetaChunks(const PhotoMeta& m, const MetaOptions& o, int w, int h) {
  std::vector<uint8_t> out;
  pngChunk(out, "sRGB", {0});
  std::vector<uint8_t> exif = buildExif(m, o, w, h);
  if (!exif.empty()) pngChunk(out, "eXIf", exif);
  std::string xmp = buildXmp(keptText(m, o));
  if (!xmp.empty()) {
    std::vector<uint8_t> t;
    putStr(t, "XML:com.adobe.xmp");
    t.insert(t.end(), 5, 0);
    putStr(t, xmp);
    pngChunk(out, "iTXt", t);
  }
  return out;
}
