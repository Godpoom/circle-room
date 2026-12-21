// Colour profiles of the photos people open. The editor works with sRGB primaries, so a photo
// in another space (AdobeRGB from a camera, Display P3 from a phone, ProPhoto TIFF) is converted
// once while loading; without that its colours look dull or wrong.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

struct ColorFix {
  bool active = false;         // false: already sRGB (or no usable profile), nothing to do
  std::vector<float> curve[3];  // device value -> linear light, 4096 steps
  float m[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // linear device RGB -> linear sRGB

  void apply8(std::vector<uint8_t>& rgb) const;     // sRGB-encoded RGB in place
  void apply16(std::vector<uint16_t>& rgb) const;   // encoded 16-bit in, linear 16-bit sRGB out
};

// Matrix/curve RGB profiles, which is what cameras, phones and editors write. Anything else
// (CMYK, grey, table-only or damaged profiles) gives an inactive fix.
ColorFix colorFixFromIcc(const uint8_t* icc, size_t n);
ColorFix colorFixAdobeRgb();  // cameras mark AdobeRGB JPEGs in the EXIF, without a profile

// The sRGB profile written into exported files, made once.
const std::vector<uint8_t>& srgbProfile();
