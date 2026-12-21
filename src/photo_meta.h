// The information a photo carries besides its pixels: camera, lens, exposure, date, place,
// copyright, keywords (EXIF, XMP and IPTC). Read from the original when a photo is exported and
// written into the new file, which would otherwise lose it.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// What an export keeps. Place is left out unless asked for: a GPS position can be someone's home.
enum MetaKeep { META_NO_PLACE = 0, META_ALL = 1, META_CREDIT_ONLY = 2, META_KEEP_COUNT = 3 };

struct MetaOptions {
  int keep = META_NO_PLACE;
  std::string artist, copyright;  // empty: what the photo already says
};
// One setting for every export (editor, AI Cull, batch, agents). Safe from any thread.
void setMetaOptions(const MetaOptions& o);
MetaOptions metaOptions();

struct MetaTag {
  uint16_t id = 0, type = 0;
  uint32_t count = 0;
  std::vector<uint8_t> v;  // little-endian values
};

struct PhotoMeta {
  std::vector<MetaTag> ifd0, exif, gps;
  int orientation = 1;
  bool adobeRgb = false;  // the camera's "AdobeRGB" mark (DCF option file)
  std::string title, caption, artist, copyright, credit, city, state, country;
  std::vector<std::string> keywords;
  int rating = 0;
};

// Every parser takes untrusted bytes: damaged or hostile data gives fewer fields, never an error.
void parsePhotoMeta(const uint8_t* d, size_t n, PhotoMeta& m);
bool readPhotoMeta(const std::string& path, PhotoMeta& m);  // camera RAW included

// The colour profile inside a JPEG, PNG, WebP or TIFF; empty when there is none.
std::vector<uint8_t> embeddedProfile(const uint8_t* d, size_t n);

// Ready-to-insert blocks for the encoder: JPEG segments (after the JFIF header) or PNG chunks
// (after IHDR), the sRGB profile included. w, h: the exported size.
std::vector<uint8_t> jpegMetaSegments(const PhotoMeta& m, const MetaOptions& o, int w, int h);
std::vector<uint8_t> pngMetaChunks(const PhotoMeta& m, const MetaOptions& o, int w, int h);
