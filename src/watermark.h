// A watermark on exported pictures: a line of text or a logo, in one place or repeated across the
// photo. One setting for the whole app; only files the user exports get it, never the photo itself.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

enum { WM_TEXT, WM_LOGO, WM_KIND_COUNT };
constexpr int kWmTiled = 9;  // positions 0..8 are a 3 x 3 grid read left to right, top to bottom

struct WatermarkOptions {
  bool on = false;
  int kind = WM_TEXT;
  std::string text, font = "Sarabun";
  uint32_t color = 0xFFFFFFFF;  // 0xRRGGBBAA; the alpha byte is not used (see opacity)
  bool outline = true;          // thin contrasting edge, so the text reads on any background
  std::string logo;             // PNG (with transparency), SVG, JPEG...
  int pos = 8;
  float size = 22.f;     // width of the mark, % of the photo's long edge
  float opacity = 70.f;  // %
  float margin = 2.f;    // distance from the edges, % of the long edge
};
WatermarkOptions watermarkOptions();  // thread safe
void setWatermarkOptions(const WatermarkOptions& o);

// Draws the mark on an RGB picture. False (picture unchanged) when it cannot be made: a missing
// logo or no text must stop an export instead of sending out a picture without its mark.
bool applyWatermark(uint8_t* rgb, int w, int h, const WatermarkOptions& o, std::string& err);
// The same with the app's setting; true and unchanged when the watermark is off.
bool applyWatermark(std::vector<uint8_t>& rgb, int w, int h, std::string& err);

// settings.ini lines ("wmText=..."). setWatermarkSetting is false for keys that are not its own.
std::string watermarkSettings();
bool setWatermarkSetting(const std::string& key, const std::string& value, WatermarkOptions& o);
