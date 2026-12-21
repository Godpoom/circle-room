// Non-destructive edit settings. Plain-old-data (all 4-byte fields) so it can be
// copied and compared with memcmp; history keeps snapshots of this struct only.
#pragma once
#include <string>
#include <vector>

constexpr int kMaxCurvePts = 16;
constexpr int kHslBands = 8;

struct CurvePt { float x, y; };
struct Curve { int n; CurvePt p[kMaxCurvePts]; };
struct GradeWheel { float hue, sat, lum; };  // hue 0..360, sat 0..100, lum -100..100

constexpr int kMaxLayers = 4;
// Local adjustment restricted to an AI-detected region (ai::Region); values -100..100, exposure in EV.
struct LocalLayer {
  int enabled, region, invert;
  float feather;  // 0..100
  float exposure, contrast, highlights, shadows, temp, tint, saturation, clarity;
};

// Another photo composited on top of this one (index 0 = bottom). Placed in EXIF-oriented
// coordinates of the base photo, so crop / rotate / straighten keep it where it was put.
constexpr int kMaxImgLayers = 16;
constexpr int kMaxLayerId = 1 << 24;
constexpr int kMaxLayerStrokes = 2000;  // eraser / restore strokes per photo layer
constexpr int kMaxHeals = 100;          // magic-eraser strokes per photo
constexpr int kMaxRegionId = 64;        // above any ai::Region
constexpr unsigned long long kMaxSidecarBytes = 32ull << 20;
constexpr int kLayerPathMax = 520;  // UTF-8 bytes
// What a layer is: another photo, text, or a vector drawing (SVG). Text and drawings keep
// their content in a small immutable file named by its hash (see layer_content.h), so undo
// can go back to any earlier version by its path.
enum { LAYER_PHOTO, LAYER_TEXT, LAYER_VECTOR, LAYER_AI, LAYER_KIND_COUNT };  // LAYER_AI: RGBA PNG made by image AI
enum { BLEND_NORMAL, BLEND_MULTIPLY, BLEND_SCREEN, BLEND_OVERLAY, BLEND_SOFTLIGHT, BLEND_DARKEN, BLEND_LIGHTEN, BLEND_COUNT };
struct ImageLayer {
  int enabled, id, hidden;
  int kind;         // LAYER_PHOTO / LAYER_TEXT / LAYER_VECTOR
  float cx, cy;     // centre, 0..1 of the base photo
  float scale;      // layer width as a share of the base width
  float rotate;     // degrees, clockwise
  int flipH, blend;
  float opacity;    // 0..100
  int keep;         // AI cut-out: bitmask of ai::Region to keep (0 = whole photo)
  float feather;    // cut-out edge softness 0..100
  int strokes;      // eraser / restore strokes in use (the list lives in LayerStore)
  float exposure, temp, saturation;  // EV, -100..100, -100..100: match the layer to the scene
  char path[kLayerPathMax];
};

enum { GRADE_SHADOWS, GRADE_MIDTONES, GRADE_HIGHLIGHTS, GRADE_GLOBAL, GRADE_COUNT };
enum { CURVE_MASTER, CURVE_R, CURVE_G, CURVE_B, CURVE_COUNT };

struct EditParams {
  // Basic (sliders -100..100 unless noted)
  float temp, tint;
  float exposure;  // EV -5..5
  float contrast, highlights, shadows, whites, blacks;
  float texture, clarity, dehaze;
  float vibrance, saturation;
  // Tone curve (perceptual 0..1)
  Curve curve[CURVE_COUNT];
  // Color mixer
  float hslHue[kHslBands], hslSat[kHslBands], hslLum[kHslBands];
  // Color grading
  GradeWheel grade[GRADE_COUNT];
  float gradeBlending, gradeBalance;  // 0..100, -100..100
  // Detail
  float sharpAmount, sharpRadius, sharpMasking;  // 0..150, 0.5..3, 0..100
  float nrLum, nrColor;                          // 0..100
  // Effects
  float vigAmount, vigMidpoint, vigFeather, vigRoundness;
  float grainAmount, grainSize, grainRoughness;
  // Geometry
  int rotate90, flipH, flipV;
  float cropX, cropY, cropW, cropH;  // normalized in the (rotated) frame
  float straighten;                  // degrees -45..45
  // AI local adjustments (image specific: kept like geometry when presets/styles apply)
  LocalLayer layers[kMaxLayers];
  float recover;  // AI highlight recovery 0..100 (image specific)
  ImageLayer img[kMaxImgLayers];  // photo, text and vector layers, bottom first (image specific)
  int heals;                       // magic-eraser patches in use (strokes live in HealStore)

  EditParams();
};

bool sameParams(const EditParams& a, const EditParams& b);
bool sameCurves(const EditParams& a, const EditParams& b);
bool isDefault(const EditParams& p);
void copyGeometry(EditParams& dst, const EditParams& src);
void resetGeometry(EditParams& p);
void copyLayers(EditParams& dst, const EditParams& src);
bool anyLayer(const EditParams& p);
// Copy / paste of settings between photos, in the groups the tool pages use. Photo layers, magic
// eraser and highlight rebuild belong to one photo and are never pasted.
enum : unsigned { COPY_LIGHT = 1, COPY_COLOR = 2, COPY_DETAIL = 4, COPY_EFFECTS = 8, COPY_LOCAL = 16, COPY_CROP = 32,
                  COPY_DEFAULT = COPY_LIGHT | COPY_COLOR | COPY_DETAIL | COPY_EFFECTS, COPY_ALL = 63 };
void copySettings(EditParams& dst, const EditParams& src, unsigned groups);
bool anyImageLayer(const EditParams& p);  // enabled and not hidden
bool sameImageLayers(const EditParams& a, const EditParams& b);
// Forces every value finite and into a usable range (applied to everything read from disk).
void sanitizeParams(EditParams& p);

// Sidecar next to each photo ("photo.jpg.pedit"). Files from older builds (".lre") are still
// read, and replaced by the new name on the next save.
constexpr const char* kSidecarExt = ".pedit";
constexpr const char* kLegacySidecarExt = ".lre";
constexpr const char* kLookExt = ".plook";        // saved looks (user presets)
constexpr const char* kLegacyLookExt = ".lrp";
std::string sidecarPath(const std::string& photo);
bool readSidecar(const std::string& photo, std::string& text);
bool writeSidecar(const std::string& photo, const std::string& text);  // empty text removes it; false = not saved
// The brush-stroke / magic-eraser lines of a sidecar. serializeParams writes only values, so
// whoever rewrites a sidecar without the editor's stores must put these back.
std::string sidecarStrokeLines(const std::string& sidecar);

std::string serializeParams(const EditParams& p, bool includeGeometry);
// Applies only the keys present in text on top of p.
void deserializeParams(const std::string& text, EditParams& p, bool includeGeometry);

struct Preset {
  std::string nameEn, nameTh;
  std::string data;
  bool builtin = true;
};
std::vector<Preset> builtinPresets();
// Resets all tone/colour settings, then applies the preset; geometry is kept.
void applyPreset(const Preset& pr, EditParams& p);
