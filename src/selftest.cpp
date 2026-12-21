// CircleRoom.exe --selftest [work_dir]: regression tests for damaged or crafted input files
// (analysis cache, thumbnails, images, .pedit sidecars, brush strokes, layer paths, writes).
// Every case must be rejected or repaired without a crash or a large allocation.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <process.h>
#include <thread>
#include <set>
#include <string>
#include <vector>

#include "agent_log.h"
#include "ai/style_match.h"
#include "ai/tokenizers.h"
#include "color_profile.h"
#include "curves.h"
#include "history.h"
#include "http_client.h"
#include "mcp_server.h"
#include "ai_gen.h"
#include "mcp_json.h"
#include "openrouter.h"
#include "ui_runner.h"
#include "font_maker.h"
#include "layer_content.h"
#include "raw_decode.h"
#include "updater.h"
#include "ai/cache.h"
#include "ai/cull.h"
#include "ai/wic_decode.h"
#include "image_io.h"
#include "layers.h"
#include "params.h"
#include "photo_meta.h"
#include "platform_win.h"
#include "selftest.h"
#include "watermark.h"

namespace {

int g_fail = 0, g_pass = 0;

void check(bool ok, const char* what) {
  printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
  (ok ? g_pass : g_fail)++;
}

void put32(std::vector<uint8_t>& b, uint32_t v) {
  for (int i = 0; i < 4; i++) b.push_back((uint8_t)(v >> (8 * i)));
}
void putBE32(std::vector<uint8_t>& b, uint32_t v) {
  for (int i = 3; i >= 0; i--) b.push_back((uint8_t)(v >> (8 * i)));
}

bool writeBytes(const std::string& path, const std::vector<uint8_t>& b) {
  deleteFileU(path);  // the cache files are hidden, and hidden files cannot be reopened for writing
  FILE* f = ufopen(path, "wb");
  if (!f) return false;
  bool ok = fwrite(b.data(), 1, b.size(), f) == b.size();
  return (fclose(f) == 0) && ok;
}

// PNG with only a signature and an IHDR claiming w x h (no image data).
std::vector<uint8_t> pngHeader(uint32_t w, uint32_t h) {
  std::vector<uint8_t> b = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  putBE32(b, 13);
  for (char c : std::string("IHDR")) b.push_back((uint8_t)c);
  putBE32(b, w);
  putBE32(b, h);
  b.insert(b.end(), {8, 2, 0, 0, 0});  // 8-bit RGB
  putBE32(b, 0);                       // CRC (not verified by the decoders' header readers)
  return b;
}

std::vector<uint8_t> cacheHeader(uint32_t n) {
  std::vector<uint8_t> b = {'P', 'E', 'A', 'I'};
  put32(b, 2);
  put32(b, (uint32_t)sizeof(ai::Features));
  put32(b, n);
  return b;
}

void testCache(const std::string& dir) {
  printf("analysis cache\n");
  std::string folder = dir + "\\cache";
  ensureDir(folder);
  std::vector<ai::PhotoInfo> out;
  // 1. claims 4 billion entries in a 16-byte file
  writeBytes(folder + "\\.photoeditor_ai", cacheHeader(0xFFFFFFFFu));
  check(!ai::loadCache(folder, out) && out.empty(), "huge entry count is rejected before reserving memory");
  // 2. a valid round trip still works, and a NaN entry is dropped, not loaded
  std::vector<ai::PhotoInfo> items(3);
  for (int i = 0; i < 3; i++) {
    items[i].path = folder + "\\p" + std::to_string(i) + ".jpg";
    items[i].w = 100;
    items[i].h = 80;
    items[i].hasAi = true;
    items[i].aesthetic = 5.f + i;
  }
  items[1].aesthetic = NAN;
  check(ai::saveCache(folder, items), "cache saves");
  bool loaded = ai::loadCache(folder, out);
  check(loaded && out.size() == 2 && out[0].aesthetic == 5.f && out[1].aesthetic == 7.f,
        "valid entries load, the NaN entry is skipped");
  // 3. truncated file
  std::vector<unsigned char> full;
  readFileBytes(folder + "\\.photoeditor_ai", full);
  full.resize(full.size() - 100);
  writeBytes(folder + "\\.photoeditor_ai", std::vector<uint8_t>(full.begin(), full.end()));
  ai::CacheState st;
  check(ai::loadCache(folder, out, &st) && out.size() == 1 && out[0].aesthetic == 5.f && !st.clean,
        "a cache cut short keeps the records before the cut");
  full[full.size() / 4] ^= 0x40;
  writeBytes(folder + "\\.photoeditor_ai", std::vector<uint8_t>(full.begin(), full.end()));
  check(ai::loadCache(folder, out, &st) && out.empty() && !st.clean, "a damaged record is noticed");
  // Adding to the file: newer records win, and nothing already written is written again.
  items[1].aesthetic = 6.f;
  items[2].persons = 2;
  items[2].people.resize(2);
  items[2].people[1].size = 0.25f;
  items[2].people[1].look[1][3] = 200;
  deleteFileU(folder + "\\.photoeditor_ai");
  bool added = ai::appendCache(folder, items, 0);
  unsigned long long one = 0, two = 0;
  long long when = 0;
  fileInfo(folder + "\\.photoeditor_ai", one, when);
  items[0].aesthetic = 9.f;
  added = ai::appendCache(folder, {items[0]}, 0) && added;
  fileInfo(folder + "\\.photoeditor_ai", two, when);
  check(added && ai::loadCache(folder, out, &st) && st.clean && st.records == 4 && out.size() == 3 && out[0].aesthetic == 9.f &&
            two - one < one / 2,
        "photos are added to the end of the cache and the newest record counts");
  check(out[2].persons == 2 && out[2].people.size() == 2 && out[2].people[1].size == 0.25f && out[2].people[1].look[1][3] == 200 &&
            out[0].persons == -1,
        "what people wear is kept");
  // 4. thumbnails: slices outside the file or absurdly large are refused
  std::vector<uint8_t> thumbs(1000, 7);
  writeBytes(folder + "\\.photoeditor_thumbs", thumbs);
  std::vector<uint8_t> t;
  check(ai::readThumb(folder, 100, 200, t) && t.size() == 200, "valid thumbnail slice reads");
  check(!ai::readThumb(folder, 900, 200, t) && t.empty(), "slice past the end is refused");
  check(!ai::readThumb(folder, 0, 0xFFFFFFF0u, t) && t.empty(), "4 GB length is refused without allocating");
  check(!ai::readThumb(folder, 0xFFFFFFFFFFFFull, 10, t), "offset far beyond the file is refused");
  // 5. clearing the cache removes only our files
  writeBytes(folder + "\\p0.jpg", thumbs);
  writeTextFile(folder + "\\p0.jpg.pedit", "exposure=1\n");
  ensureDir(folder + "\\.photoeditor_cache");
  writeBytes(folder + "\\.photoeditor_cache\\p0.jpg.heal-0123456789abcdef.png", thumbs);
  writeBytes(folder + "\\.photoeditor_cache\\keep.txt", thumbs);
  int n = ai::clearFolderCache(folder);
  check(n == 3 && fileExists(folder + "\\p0.jpg") && fileExists(folder + "\\p0.jpg.pedit") &&
            fileExists(folder + "\\.photoeditor_cache\\keep.txt") && !fileExists(folder + "\\.photoeditor_ai"),
        "cache clear removes only the app's cache files");
}

void testImages(const std::string& dir) {
  printf("images\n");
  std::string err;
  ImageData img;
  std::vector<uint8_t> bomb = pngHeader(100000, 100000);
  std::string p = dir + "\\bomb.png";
  writeBytes(p, bomb);
  check(!loadImage(p, 8192, img, err) && img.px8.empty(), ("10-gigapixel PNG header is refused: " + err).c_str());
  ai::SmallImage si;
  err.clear();
  check(!ai::decodeScaled(p, 512, si, nullptr, err), ("WIC refuses it too: " + err).c_str());
  writeBytes(p, pngHeader(1, 200000));
  check(!loadImage(p, 8192, img, err), "200000-px side is refused");
  std::vector<uint8_t> rgb;
  int w = 0, h = 0;
  check(!decodeRgbMem(bomb.data(), bomb.size(), rgb, w, h), "thumbnail decoder refuses it");
  std::vector<uint8_t> junk = {0xFF, 0xD8, 0xFF, 0xE1, 0x00, 0x10, 'E', 'x', 'i', 'f', 0, 0, 'I', 'I'};
  writeBytes(p, junk);
  check(!loadImage(p, 8192, img, err), "truncated JPEG with broken EXIF fails cleanly");
  // a valid tall, thin image still loads and is halved without going to 0 px wide
  std::vector<uint8_t> strip(1 * 9000 * 3, 128);
  std::string sp = dir + "\\strip.png";
  check(writeImage(sp, strip.data(), 1, 9000, true, 90, err), "1 x 9000 PNG writes");
  check(loadImage(sp, 2048, img, err) && img.w == 1 && img.h > 0 && img.h <= 2048, "1 x 9000 PNG loads and halves to 1 px wide");
  // a valid normal image is unaffected
  std::vector<uint8_t> px(640 * 480 * 3, 90);
  std::string np = dir + "\\normal.jpg";
  check(writeImage(np, px.data(), 640, 480, false, 90, err) && loadImage(np, 8192, img, err) && img.w == 640 && img.h == 480,
        "ordinary 640 x 480 JPEG round trip");
  check(ai::decodeScaled(np, 256, si, nullptr, err) && si.w == 256, "WIC scaled decode of a normal JPEG");
}

void testParams() {
  printf(".pedit values\n");
  EditParams p;
  deserializeParams("exposure=nan\ncontrast=inf\nsaturation=-1e30\ncropX=0.5\ncropW=1000\ncropY=-5\ncropH=nan\n"
                    "straighten=900\nsharpRadius=1e9\nlayer0Enabled=1\nlayer0Region=99999\nlayer1Enabled=1\n"
                    "layer1Region=1\nlayer1Feather=1e12\ngrade0Hue=-30\ncurve0=0,0;nan,0.5;1,1\nheals=999999\n"
                    "img0Enabled=1\nimg0Id=-4\nimg0Path=C:\\a.jpg\nimg0Scale=1e20\nimg0Strokes=99999999\n"
                    "img1Enabled=1\nimg1Id=1\nimg1Path=C:\\b.jpg\nimg2Enabled=1\nimg2Id=1\nimg2Path=C:\\c.jpg\n",
                    p, true);
  check(p.exposure == 0.f && p.contrast == 0.f && p.saturation == -200.f, "NaN / inf / huge tone values are fixed");
  check(p.cropW == 1.f && p.cropX == 0.f && p.cropY == 0.f && p.cropH == 1.f, "crop is forced inside the frame");
  check(p.straighten == 45.f && p.sharpRadius == 3.f, "straighten and sharpen radius are clamped");
  check(!p.layers[0].enabled && p.layers[1].enabled && p.layers[1].feather == 100.f, "bad region disabled, feather clamped");
  check(std::fabs(p.grade[0].hue - 330.f) < 1e-3f, "hue wraps into 0..360");
  check(p.curve[0].n == 2, "curve with a NaN point falls back to the identity curve");
  check(p.heals == kMaxHeals, "magic-eraser count is capped");
  bool idsOk = p.img[0].id > 0 && p.img[1].id > 0 && p.img[2].id > 0 && p.img[0].id != p.img[1].id &&
               p.img[1].id != p.img[2].id && p.img[0].id != p.img[2].id;
  check(idsOk, "photo-layer ids are positive and unique");
  check(p.img[0].scale == 50.f && p.img[0].strokes == 0, "layer scale clamped, strokes of a re-numbered layer dropped");
  std::string longPath(kLayerPathMax + 10, 'a');
  EditParams q;
  deserializeParams("img0Enabled=1\nimg0Id=1\nimg0Path=C:\\" + longPath + ".jpg\n", q, true);
  check(!q.img[0].enabled && q.img[0].path[0] == 0, "over-long layer path is dropped, not truncated");
  {  // 16 layers: two-digit keys ("img12...") and the layer kind survive a save / load
    EditParams w;
    for (int i = 0; i < kMaxImgLayers; i++) {
      ImageLayer& l = w.img[i];
      l.enabled = 1;
      l.id = 100 + i;
      l.kind = i % LAYER_KIND_COUNT;
      l.cx = 0.05f * i;
      l.scale = 0.1f + 0.01f * i;
      l.opacity = 100.f;
      snprintf(l.path, sizeof(l.path), "C:\\layers\\l%d.png", i);
    }
    EditParams r;
    deserializeParams(serializeParams(w, true), r, true);
    bool same = true;
    for (int i = 0; i < kMaxImgLayers; i++)
      same &= r.img[i].enabled && r.img[i].id == w.img[i].id && r.img[i].kind == w.img[i].kind &&
              std::fabs(r.img[i].cx - w.img[i].cx) < 1e-5f && std::fabs(r.img[i].scale - w.img[i].scale) < 1e-5f &&
              std::strcmp(r.img[i].path, w.img[i].path) == 0;
    check(same, "all 16 layers (two-digit keys) and their kinds round-trip");
    EditParams bad;
    deserializeParams("img16Enabled=1\nimg16Id=7\nimg16Path=C:\\x.jpg\nimg99Enabled=1\nimg3Kind=77\nimg3Enabled=1\nimg3Id=5\n"
                      "img3Path=C:\\y.jpg\n",
                      bad, true);
    bool none16 = true;
    for (int i = 0; i < kMaxImgLayers; i++) none16 &= !(bad.img[i].enabled && bad.img[i].id == 7);
    check(none16 && bad.img[3].kind == LAYER_PHOTO, "layer 16+ ignored, unknown layer kind falls back to photo");
  }
  // A valid file from an older version (and AI styles at 150%) loads unchanged.
  EditParams a;
  a.exposure = 1.25f;
  a.contrast = 140.f;  // AI style at 150% strength
  a.temp = -35.f;
  a.cropX = 0.1f;
  a.cropY = 0.2f;
  a.cropW = 0.5f;
  a.cropH = 0.6f;
  a.straighten = 3.5f;
  a.grade[2].hue = 40.f;
  a.grade[2].sat = 22.f;
  a.curve[0].n = 3;
  a.curve[0].p[1] = {0.5f, 0.6f};
  a.curve[0].p[2] = {1.f, 1.f};
  a.layers[0].enabled = 1;
  a.layers[0].region = 1;
  a.layers[0].feather = 10.f;
  a.layers[0].exposure = -0.5f;
  EditParams b;
  deserializeParams(serializeParams(a, true), b, true);
  check(serializeParams(a, true) == serializeParams(b, true), "valid sidecar (incl. 150% AI style) round-trips unchanged");
  EditParams legacy;
  deserializeParams("exposure=0.4\ncontrast=25\nlayer0Enabled=1\nlayer0Region=0\nlayer0Exposure=0.3\n", legacy, true);
  check(legacy.exposure == 0.4f && legacy.contrast == 25.f && legacy.layers[0].enabled, "older sidecar without new keys reads");
}

void testStrokes() {
  printf("brush strokes\n");
  std::vector<float> pts = {0.1f, 0.2f, NAN, 0.5f, 1e30f, -1e30f, 0.3f, 0.4f};
  check(cleanStroke(pts, 0.05f, -1.f, 2.f, 2.f, kMaxStrokePoints) && pts.size() == 6 && pts[2] == 2.f && pts[3] == -1.f,
        "non-finite points dropped, far points clamped");
  std::vector<float> one = {0.5f, 0.5f};
  check(!cleanStroke(one, 1e9f, 0.f, 1.f, 0.5f, kMaxStrokePoints), "absurd radius is refused");
  check(!cleanStroke(one, NAN, 0.f, 1.f, 0.5f, kMaxStrokePoints), "NaN radius is refused");
  std::vector<float> many(200000 * 2, 0.5f);
  check(cleanStroke(many, 0.01f, 0.f, 1.f, 0.5f, kMaxStrokePoints) && many.size() == kMaxStrokePoints * 2,
        "point count is capped");
  std::vector<float> normal = {0.1f, 0.1f, 0.3f, 0.2f, 0.6f, 0.4f};
  std::vector<float> zigzag;
  for (int i = 0; i < 5000; i++) zigzag.insert(zigzag.end(), {-1.f, -1.f, 2.f, 2.f});
  check(strokeCost(normal, 0.03f, 0.25f) < kMaxStrokeCost, "an ordinary stroke is within the work budget");
  check(strokeCost(zigzag, 0.5f, 0.25f) > kMaxStrokeCost, "a crafted zig-zag stroke exceeds it (and is skipped)");
}

void testPaths(const std::string& dir) {
  printf("layer paths\n");
  std::string why, img = dir + "\\normal.jpg";
  check(layerPathAllowed(img, why), "local image file is allowed");
  check(!layerPathAllowed("\\\\attacker\\share\\x.jpg", why), "UNC share is refused");
  check(!layerPathAllowed("//attacker/share/x.jpg", why), "forward-slash UNC is refused");
  check(!layerPathAllowed("\\\\?\\C:\\x.jpg", why), "\\\\?\\ device path is refused");
  check(!layerPathAllowed("\\\\.\\PhysicalDrive0", why), "\\\\.\\ device is refused");
  check(!layerPathAllowed("x.jpg", why), "relative path is refused");
  check(!layerPathAllowed(img + ":stream", why), "alternate data stream is refused");
  check(!layerPathAllowed(dir + "\\notes.txt", why), "non-image extension is refused");
  check(!layerPathAllowed(dir + "\\missing.jpg", why), "missing file is refused");
}

void testWrites(const std::string& dir) {
  printf("writes\n");
  std::string f = dir + "\\side.pedit";
  check(writeTextFile(f, "exposure=1\n") && !fileExists(f + ".tmp"), "text write leaves no temp file");
  std::string t;
  check(readTextFile(f, t) && t == "exposure=1\n", "text write content");
  std::string err;
  std::vector<uint8_t> px(16 * 16 * 3, 1);
  std::string bad = dir + "\\no_such_dir\\x.jpg";
  check(!writeImage(bad, px.data(), 16, 16, false, 90, err) && !fileExists(bad + ".part"), "failed export leaves nothing behind");
  std::string jp = dir + "\\out.jpg";
  check(writeImage(jp, px.data(), 16, 16, false, 90, err) && fileExists(jp) && !fileExists(jp + ".part"), "export completes");
  std::string big(kMaxSidecarBytes + 16, 'x');
  std::string photo = dir + "\\big.jpg";
  writeBytes(photo + ".pedit", std::vector<uint8_t>(big.begin(), big.end()));
  check(!readSidecar(photo, t), "oversized sidecar is ignored");
}

// PNG whose image data unpacks to far more than its header says: a run of stored deflate blocks.
std::vector<uint8_t> pngWith(uint32_t w, uint32_t h, size_t unpacked) {
  std::vector<uint8_t> z = {0x78, 0x01};
  for (size_t left = unpacked; left;) {
    uint32_t n = (uint32_t)std::min<size_t>(left, 65535);
    left -= n;
    for (uint8_t b : {(uint8_t)(left ? 0 : 1), (uint8_t)n, (uint8_t)(n >> 8), (uint8_t)~n, (uint8_t)(~n >> 8)}) z.push_back(b);
    z.insert(z.end(), n, 0);
  }
  putBE32(z, 0);  // Adler-32: the reader does not check it
  std::vector<uint8_t> b = pngHeader(w, h);
  putBE32(b, (uint32_t)z.size());
  for (char c : std::string("IDAT")) b.push_back((uint8_t)c);
  b.insert(b.end(), z.begin(), z.end());
  putBE32(b, 0);
  putBE32(b, 0);
  for (char c : std::string("IEND")) b.push_back((uint8_t)c);
  putBE32(b, 0);
  return b;
}

void testHostileImages(const std::string& dir) {
  printf("hostile images\n");
  std::vector<uint8_t> rgb;
  int w = 0, h = 0;
  auto decode = [&](const std::vector<uint8_t>& b) { return decodeRgbMem(b.data(), b.size(), rgb, w, h); };
  check(decode(pngWith(4, 4, 4 * 13)) && w == 4 && h == 4, "a hand-made 4 x 4 PNG opens");
  std::vector<uint8_t> bomb = pngWith(1, 1, 40 << 20);
  size_t before = processPrivateWorkingSet();
  decode(bomb);
  size_t after = processPrivateWorkingSet();
  check(after < before + (16u << 20), "a 1 x 1 PNG that unpacks to 40 MB does not use that memory");
  // BMP with 256 colours whose pixel data starts inside the header
  std::vector<uint8_t> bmp = {'B', 'M'};
  for (uint32_t v : {0u, 0u, 20u, 40u, 16u, 16u, 1u | 8u << 16, 0u, 0u, 0u, 0u, 0u, 0u}) put32(bmp, v);
  for (int i = 0; i < 256; i++) bmp.push_back((uint8_t)i);
  check(!decode(bmp), "BMP without a palette is refused");
  check(!decode({0xFF, 0xD8, 0xFF, 0xC0, 0, 11, 8, 0, 64, 0, 64, 1, 1, 0x11, 0, 0xFF, 0xD9}), "JPEG without image data is refused");
  std::vector<uint8_t> gif = {'G', 'I', 'F', '8', '9', 'a', 0x50, 0x57, 0x50, 0x57, 0, 0, 0, 0x2C};
  check(!decode(gif), "GIF is not opened");
  std::string err, p = dir + "\\x.png";
  std::vector<uint8_t> px(12, 1);
  check(!writeImage(p, px.data(), 0, 4, true, 90, err) && !writeImage(p, px.data(), 70000, 1, false, 90, err),
        "impossible export sizes are refused");
}

void testHostileSvg(const std::string& dir) {
  printf("hostile drawings\n");
  std::vector<uint8_t> rgb, al;
  int w = 0, h = 0;
  std::string err;
  auto draw = [&](const std::string& body) {
    err.clear();
    return renderSvg("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">" + body + "</svg>", 512, rgb, al, w, h, err);
  };
  check(draw("<rect width=\"50\" height=\"50\" fill=\"red\"/>") && w > 0 && rgb[0] > 200 && al[0] == 255, "an ordinary drawing renders");
  draw("<style>.a{class:a}</style><rect class=\"a\" width=\"50\" height=\"50\"/>");
  draw("<style>.a{style:class:a}</style><rect class=\"a\" style=\"style:style:fill:red\" width=\"50\" height=\"50\"/>");
  check(true, "a style that names itself does not recurse");
  auto t0 = std::chrono::steady_clock::now();
  draw("<path d=\"M0 0 L100 100\" stroke=\"red\" stroke-width=\"2\" stroke-dasharray=\"0.0000001 0.0000001\"/>");
  draw("<path d=\"M0 0 L1e30 1e30\" stroke=\"red\" stroke-width=\"1e30\" stroke-dasharray=\"1 1\"/>");
  std::string many;
  for (int i = 0; i < 20000; i++) many += "<circle cx=\"50\" cy=\"50\" r=\"49\" stroke=\"red\" stroke-dasharray=\"0.3\"/>";
  draw(many);
  double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  printf("  (hostile strokes handled in %.2f s)\n", s);
  check(s < 20.0, "tiny dashes, huge paths and 20,000 strokes end quickly");
  for (const char* b : {"<path d=\"M0e400 0 L nan inf\" fill=\"red\"/>", "<rect transform=\"matrix(0 0 0 0 0 0)\" width=\"9\" height=\"9\"/>",
                        "<rect fill=\"url(#g)\" width=\"9\" height=\"9\"/><linearGradient id=\"g\" xlink:href=\"\"/>",
                        "<rect style=\"fill\" width=\"9\" height=\"9\"/>", "<rect style=\"\" transform=\"rotate(\" width=\"9\" height=\"9\"/>"})
    draw(b);
  check(!renderSvg("<svg width=\"1e-30\" height=\"1e30\"><rect width=\"1\" height=\"1\"/></svg>", 512, rgb, al, w, h, err) || (w > 0 && h > 0),
        "broken numbers, transforms and styles are survived");
  // Layer files: only our own two kinds, whoever names the path
  std::string secret = dir + "\\secret.txt", data;
  writeTextFile(secret, "text=PRIVATE\n");
  check(!readLayerContent(secret, data, err) && data.empty(), "a layer cannot read a .txt file");
  check(!readLayerContent("\\\\192.0.2.1\\s\\a.svg", data, err), "a layer does not open a network share");
}

void testHostileText(const std::string& dir) {
  printf("hostile text and numbers\n");
  Json j;
  check(json::parse("{\"a\":\"x\\u0000y\\ud800z\"}", j) && j.get("a")->s.find('\0') == std::string::npos, "JSON strings never hold a NUL");
  check(!json::parse("{\"a\":1e999}", j) || (j.get("a") && std::isfinite(j.get("a")->n)), "JSON numbers are finite");
  check(!json::parse("{\"a\":01x}", j) && !json::parse(std::string(100000, '['), j), "broken and endlessly nested JSON is refused");

  Curve c = {};
  float lut[256];
  bool finite = true, flat;
  c.n = 3;
  c.p[0] = {0, 0}, c.p[1] = {0.5f, 1e-38f}, c.p[2] = {0.500002f, 1.f};
  buildCurveLUT(c, lut);
  for (float v : lut) finite &= std::isfinite(v) && v >= 0 && v <= 1;
  c.p[1] = c.p[2] = {0.5f, 0.5f};
  buildCurveLUT(c, lut);
  for (float v : lut) finite &= std::isfinite(v);
  c.n = 0;
  buildCurveLUT(c, lut);
  flat = lut[0] == 0.f && lut[255] == 1.f && evalCurve(c, 0.25f) == 0.25f;
  check(finite && flat, "tone curves with touching or missing points stay finite");

  History none;
  none.undo(), none.redo(), none.jump(3);
  check(none.index() == -1 && isDefault(none.current()), "undo before any photo is harmless");

  check(sidecarStrokeLines("exposure=1\nstroke1=a\nheal=b\nimg0Id=1\n") == "stroke1=a\nheal=b\n", "batch edits keep brush strokes and erasures");

  std::string th = "\xE0\xB8\x81\xE0\xB8\x82";
  utf8Cut(th, 4);
  check(th == "\xE0\xB8\x81", "Thai text is cut between letters");
  check(reservedFileName("NUL") && reservedFileName("con.txt") && reservedFileName("COM1") && !reservedFileName("console.txt") &&
            safeFileStem("a/b:c", "x") == "a_b_c" && safeFileStem("..", "x") == "x" && safeFileStem("nul", "x") == "_nul",
        "names typed by people become safe file names");

  // Style files are shared between people
  ai::StyleSet st;
  std::string sf = dir + "\\s.lrs";
  st.name = "look";
  st.refs.resize(2);
  std::memset((void*)&st.refs[0].tone, 0, sizeof(st.refs[0].tone));
  std::memset((void*)&st.refs[1].tone, 0, sizeof(st.refs[1].tone));
  std::memset(st.refs[0].emb, 0, sizeof(st.refs[0].emb));
  std::memset(st.refs[1].emb, 0, sizeof(st.refs[1].emb));
  ai::StyleSet back;
  check(st.save(sf) && back.load(sf) && back.refs.size() == 2 && !fileExists(sf + ".tmp"), "a style file round trips");
  st.refs[1].emb[3] = NAN;
  check(st.save(sf) && !back.load(sf), "a style file with invalid numbers is refused");
  std::vector<uint8_t> fake = {'P', 'E', 'U', 'V'};
  for (uint32_t v : {0xFFFFFFF0u, 1u, 0u, 2u, 0u}) put32(fake, v);
  ai::UnigramTokenizer ut;
  std::string vf = dir + "\\vocab.bin";
  writeBytes(vf, fake);
  check(!ut.load(vf), "a vocabulary claiming 4 billion words is refused");

  // A cache entry that points outside its folder
  std::string folder = dir + "\\cache2";
  ensureDir(folder);
  std::vector<ai::PhotoInfo> items(2), got;
  items[0].path = folder + "\\ok.jpg";
  items[1].path = folder + "\\ab.jpg";
  items[0].w = items[0].h = items[1].w = items[1].h = 10;
  ai::saveCache(folder, items);
  std::vector<unsigned char> raw;
  readFileBytes(folder + "\\.photoeditor_ai", raw);
  const std::string from = "ab.jpg", to = "..\\xjp";
  auto it = std::search(raw.begin(), raw.end(), from.begin(), from.end());
  bool found = it != raw.end();
  if (found) std::copy(to.begin(), to.end(), it);
  if (found) {  // a forger would fix the record's checksum too
    size_t body = (size_t)(it - raw.begin()) - 4;
    uint32_t len, sum = 2166136261u;
    std::memcpy(&len, &raw[body - 8], 4);
    for (size_t k = 0; k < len && body + k < raw.size(); k++) sum = (sum ^ raw[body + k]) * 16777619u;
    std::memcpy(&raw[body - 4], &sum, 4);
  }
  writeBytes(folder + "\\.photoeditor_ai", std::vector<uint8_t>(raw.begin(), raw.end()));
  check(found && ai::loadCache(folder, got) && got.size() == 1, "a cache entry pointing outside its folder is dropped");
}

void testPathRules(const std::string& dir) {
  printf("paths from AI agents\n");
  std::string why, in = dir + "\\rootA", other = dir + "\\rootAB";
  ensureDir(in);
  ensureDir(other);
  std::vector<std::string> none, roots = {in};
  check(mcpPathAllowed(dir + "\\a.jpg", none, why), "a local path is allowed");
  check(!mcpPathAllowed("\\\\192.0.2.1\\s\\a.jpg", none, why) && !mcpPathAllowed("//192.0.2.1/s/a.jpg", none, why) &&
            !mcpPathAllowed("\\\\?\\C:\\a.jpg", none, why) && !mcpPathAllowed("\\\\.\\PhysicalDrive0", none, why),
        "network shares and device paths are refused");
  check(!mcpPathAllowed(std::string("C:\\a.txt\0.png", 14), none, why) && !mcpPathAllowed(dir + "\\a.jpg:hidden", none, why),
        "hidden endings (NUL, file:stream) are refused");
  check(mcpPathAllowed(in + "\\new\\a.jpg", roots, why) && mcpPathAllowed(in, roots, why), "--root: inside the folder is allowed");
  check(!mcpPathAllowed(other + "\\a.jpg", roots, why) && !mcpPathAllowed(in + "\\..\\a.jpg", roots, why) &&
            !mcpPathAllowed("C:\\Windows\\win.ini", roots, why),
        "--root: everything else is refused");
}

// The MCP server's activity log, read back the way the app's AI card reads it.
void testAgentLog(const std::string& dir) {
  setAgentLogDir(dir + "\\agents");  // not the folder a running app is watching
  AgentWatch w;  // not started: poll() reads the folder directly
  std::vector<AgentEvent> fin;
  w.poll(0, fin);
  fin.clear();
  {
    AgentLog log;
    log.open("claude-code");
    log.call(1, "set_adjustments", "C:\\p\\a.jpg", "exposure=0.3");
    w.refresh();
    w.poll(1, fin);
    const AgentSession* s = nullptr;
    for (const AgentSession& x : w.sessions())
      if (x.alive && x.client == "Claude Code") s = &x;
    check(s && s->current() && s->current()->tool == "set_adjustments", "agent card sees the connected client and its running tool");
    log.done(1, "set_adjustments", true, "C:\\p\\a.jpg", {{"exposure", "0", "0.3"}}, "Applied.");
    w.refresh();
    w.poll(2, fin);
    check(fin.size() == 1 && fin[0].changes.size() == 1 && fin[0].changes[0].after == "0.3" && !fin[0].running,
          "finished step carries what changed");
  }  // destructor says bye
  w.refresh();
  w.poll(3, fin);
  bool gone = true;
  for (const AgentSession& x : w.sessions()) gone &= !x.alive;
  check(gone && !fileExists(agentLogDir() + "\\" + std::to_string(_getpid()) + ".log"),
        "disconnect is shown and the log file removed");
  w.poll(20, fin);
  check(w.sessions().empty(), "disconnected agent leaves the card after a few seconds");
  setAgentLogDir("");
  check(agentClientName("codex-mcp-client") == "Codex" && agentClientName("Visual Studio Code") == "VS Code",
        "MCP client names are shown by product name");
}

// A stored (uncompressed) zip, built by hand: enough to test the reader without a zip library.
std::vector<uint8_t> storedZip(const std::vector<std::pair<std::string, std::string>>& files) {
  std::vector<uint8_t> z, cd;
  auto p16 = [](std::vector<uint8_t>& v, uint32_t x) { v.push_back(x & 255); v.push_back(x >> 8 & 255); };
  auto p32 = [&](std::vector<uint8_t>& v, uint32_t x) { p16(v, x & 0xFFFF); p16(v, x >> 16); };
  for (const auto& f : files) {
    uint32_t off = (uint32_t)z.size(), crc = crc32Of(f.second.data(), f.second.size()), n = (uint32_t)f.second.size();
    p32(z, 0x04034b50); p16(z, 20); p16(z, 0); p16(z, 0); p32(z, 0); p32(z, crc); p32(z, n); p32(z, n);
    p16(z, (uint32_t)f.first.size()); p16(z, 0);
    z.insert(z.end(), f.first.begin(), f.first.end());
    z.insert(z.end(), f.second.begin(), f.second.end());
    p32(cd, 0x02014b50); p16(cd, 20); p16(cd, 20); p16(cd, 0); p16(cd, 0); p32(cd, 0); p32(cd, crc); p32(cd, n);
    p32(cd, n); p16(cd, (uint32_t)f.first.size()); p16(cd, 0); p16(cd, 0); p16(cd, 0); p16(cd, 0); p32(cd, 0); p32(cd, off);
    cd.insert(cd.end(), f.first.begin(), f.first.end());
  }
  uint32_t cdOff = (uint32_t)z.size();
  z.insert(z.end(), cd.begin(), cd.end());
  p32(z, 0x06054b50); p16(z, 0); p16(z, 0); p16(z, (uint32_t)files.size()); p16(z, (uint32_t)files.size());
  p32(z, (uint32_t)cd.size()); p32(z, cdOff); p16(z, 0);
  return z;
}

// AI generate: the OpenRouter pieces offline, and the whole edit pipeline with a stand-in model
// that paints the white area of the mask green.
static bool fakeModel(const orouter::Request& rq, orouter::Result& out, std::string& err) {
  if (rq.images.size() != 2 || rq.aspect.empty() || rq.prompt.find("bird") == std::string::npos) {
    err = "fake model: unexpected request";
    return false;
  }
  std::vector<uint8_t> img, mk;
  int w = 0, h = 0, mw = 0, mh = 0;
  if (!decodeRgbMem(rq.images[0].bytes.data(), rq.images[0].bytes.size(), img, w, h) ||
      !decodeRgbMem(rq.images[1].bytes.data(), rq.images[1].bytes.size(), mk, mw, mh) || mw != w || mh != h) {
    err = "fake model: bad input images";
    return false;
  }
  for (size_t i = 0; i < (size_t)w * h; i++)
    if (mk[i * 3] > 127) {
      img[i * 3] = 20;
      img[i * 3 + 1] = 200;
      img[i * 3 + 2] = 30;
    }
  out.mime = "image/jpeg";
  out.cost = 0.01;
  return encodeJpegMem(img.data(), w, h, 95, out.bytes);
}

void testAiGen(const std::string& dir) {
  // base64, request and answer
  std::vector<uint8_t> raw = {0, 1, 2, 250, 251, 252, 7}, back;
  check(orouter::unbase64(orouter::base64(raw.data(), raw.size()), back) && back == raw, "base64 round trip");
  orouter::Request rq;
  rq.model = "a/b";
  rq.prompt = "นก \"bird\"";
  rq.aspect = "4:3";
  rq.images.resize(1);
  rq.images[0].mime = "image/jpeg";
  rq.images[0].bytes = raw;
  Json j;
  bool okJ = json::parse(orouter::buildRequestJson(rq), j);
  const Json* refs = j.get("input_references");
  check(okJ && j.str("model") == "a/b" && j.str("prompt") == rq.prompt && j.str("aspect_ratio") == "4:3" && refs && refs->isArr() &&
            refs->a.size() == 1 && refs->a[0].get("image_url") &&
            refs->a[0].get("image_url")->str("url").rfind("data:image/jpeg;base64,", 0) == 0,
        "OpenRouter request JSON has model, prompt, aspect and the image as a data URL");
  orouter::Result res;
  std::string err;
  std::string ans = "{\"data\":[{\"b64_json\":\"" + orouter::base64(raw.data(), raw.size()) +
                    "\",\"media_type\":\"image/png\"}],\"usage\":{\"cost\":0.04}}";
  check(orouter::parseResult(ans, res, err) && res.bytes == raw && res.mime == "image/png" && std::fabs(res.cost - 0.04) < 1e-9,
        "OpenRouter answer: image bytes, type and cost");
  check(!orouter::parseResult("{\"data\":[]}", res, err), "an answer without an image is an error");

  // model lists: capabilities + prices + free variants
  std::string imgs =
      "{\"data\":[{\"id\":\"x/edit\",\"name\":\"Edit Model\",\"architecture\":{\"input_modalities\":[\"text\",\"image\"]},"
      "\"supported_parameters\":{\"aspect_ratio\":{\"type\":\"enum\",\"values\":[\"1:1\",\"16:9\"]},\"input_references\":{}}},"
      "{\"id\":\"y/text\",\"name\":\"Text Model\",\"architecture\":{\"input_modalities\":[\"text\"]},\"supported_parameters\":{}}]}";
  std::string prices =
      "{\"data\":[{\"id\":\"x/edit\",\"name\":\"Edit Model\",\"pricing\":{\"image\":\"0.003\",\"prompt\":\"0\"}},"
      "{\"id\":\"y/text:free\",\"name\":\"Text Model (free)\",\"pricing\":{\"prompt\":\"0\"}},"
      "{\"id\":\"openrouter/auto\",\"pricing\":{}}]}";
  std::vector<orouter::Model> ms;
  bool okM = orouter::parseModels(imgs, prices, ms);
  bool order = okM && ms.size() == 3 && ms[0].id == "y/text:free" && ms[0].free && !ms[0].edits;
  const orouter::Model* e = nullptr;
  for (const orouter::Model& m : ms)
    if (m.id == "x/edit") e = &m;
  check(order && e && e->edits && !e->free && e->outCost < 0 /* the "image" key is the input price: the real one comes from the endpoints */ && e->aspects.size() == 2,
        "model list: free first, edit support and per-image price read");
  float ex = 0;
  check(e && orouter::nearestAspect(*e, 1.7f, &ex) == "16:9" && std::fabs(ex - 16.f / 9.f) < 1e-4f, "nearest aspect ratio");
  {  // prices per picture from the endpoints answer
    orouter::Model pm;
    std::string perImg =
        "{\"endpoints\":[{\"pricing\":[{\"billable\":\"output_image\",\"unit\":\"image\",\"cost_usd\":0.02},"
        "{\"billable\":\"output_image\",\"unit\":\"image\",\"cost_usd\":0.035,\"variant\":\"high_resolution\"},"
        "{\"billable\":\"input_image\",\"unit\":\"image\",\"cost_usd\":0.008}]}]}";
    pm.id = "selftest/per-image";
    pm.resolutions = {"1K", "2K"};
    bool p1 = orouter::parseEndpointPrice(perImg, pm) && std::fabs(pm.outCost - 0.02) < 1e-9 && std::fabs(pm.inCost - 0.008) < 1e-9 &&
              !pm.approx && orouter::priceText(pm, false, false) == "$0.020" && orouter::priceText(pm, true, false) == "$0.036" &&
              orouter::priceText(pm, false, true) == "$0.035";
    orouter::Model tm;  // the model's own tokens (Gemini style): ~1290 per picture
    tm.id = "selftest/native-tokens";
    std::string perTok =
        "{\"endpoints\":[{\"pricing\":[{\"billable\":\"output_image\",\"unit\":\"token\",\"cost_usd\":0.00006}]},"
        "{\"pricing\":[{\"billable\":\"output_image\",\"unit\":\"token\",\"cost_usd\":0.00003}]}]}";
    bool p2 = orouter::parseEndpointPrice(perTok, tm) && tm.approx && std::fabs(tm.outCost - 0.0387) < 1e-6 &&
              orouter::priceText(tm, false, false) == "~$0.039";
    orouter::Model nm;  // OpenRouter image tokens: 4175 per 1K picture, about 4x at 2K
    nm.id = "selftest/or-tokens";
    nm.normTok = true;
    nm.resolutions = {"1K", "2K"};
    bool p3 = orouter::parseEndpointPrice(
                  "{\"endpoints\":[{\"pricing\":[{\"billable\":\"output_image\",\"unit\":\"token\",\"cost_usd\":0.0000016}]}]}", nm) &&
              orouter::priceText(nm, false, false) == "~$0.007" && orouter::priceText(nm, false, true) == "~$0.027";
    check(p1 && p2 && p3, "price per picture: per-image exact, token prices by OpenRouter's or the model's own tokens, 2K");
  }
  check(orouter::plausibleKey("sk-or-v1-0123456789abcdef0123") && !orouter::plausibleKey("sk-or-v1 has spaces 0123456") &&
            !orouter::plausibleKey("sk-ant-0123456789012345678"),
        "API key format check");
  {  // the status line and the error box
    orouter::KeyInfo ki;
    bool okK = orouter::parseKeyInfo(
        "{\"data\":{\"label\":\"x\",\"usage\":1.25,\"limit\":10,\"limit_remaining\":8.75,\"is_free_tier\":true,"
        "\"free_model_daily_requests\":{\"used\":3,\"limit\":50,\"remaining\":47}}}",
        ki);
    orouter::KeyInfo kn;
    bool okN = orouter::parseKeyInfo("{\"data\":{\"usage\":0,\"limit\":null,\"limit_remaining\":null,\"is_free_tier\":false}}", kn);
    check(okK && ki.usage == 1.25 && ki.remaining == 8.75 && ki.freeTier && ki.freeLeft == 47 && okN && kn.remaining < 0 &&
              !kn.freeTier,
          "key status: spending, credit left, free tier (null limits read as none)");
    std::string mk = orouter::maskKey("sk-or-v1-0123456789abcdefWXYZ");
    check(mk == "sk-or-v1-...WXYZ" && mk.find("0123") == std::string::npos, "the key is shown masked");
    using namespace orouter;
    check(errorKind("API key not accepted (401): User not found.") == ERR_KEY &&
              errorKind("not enough OpenRouter credit for this model (402)") == ERR_CREDIT &&
              errorKind("too many requests, try again shortly (429)") == ERR_BUSY &&
              errorKind("the AI took too long to answer (timeout)") == ERR_TIMEOUT &&
              errorKind("network error 12007") == ERR_NETWORK &&
              errorKind("the model returned no image (it may have refused the prompt)") == ERR_REFUSED &&
              errorKind("cancelled") == ERR_CANCELLED && errorKind("paint over what to remove first") == ERR_NEED_AREA &&
              errorKind("no blown-out area found; paint over the area instead") == ERR_NO_CLIP &&
              errorKind("this model cannot edit photos") == ERR_NEED_EDITS && errorKind("OpenRouter 500: boom") == ERR_OTHER,
          "every failure maps to a plain message");
  }
  int x, y, w, h;
  contextRect(500, 300, 600, 380, 1000, 400, 16.f / 9.f, x, y, w, h);
  check(x >= 0 && y >= 0 && x + w <= 1000 && y + h <= 400 && x <= 500 && x + w >= 600 && y <= 300 && y + h >= 380,
        "context crop stays inside the photo and holds the area");

  // the whole pipeline on a test photo: a red square on blue
  const int W = 600, H = 400;
  std::vector<uint8_t> px((size_t)W * H * 3);
  for (int yy = 0; yy < H; yy++)
    for (int xx = 0; xx < W; xx++) {
      uint8_t* q = &px[((size_t)yy * W + xx) * 3];
      bool sq = xx >= 260 && xx < 340 && yy >= 160 && yy < 240;
      q[0] = sq ? 220 : 40;
      q[1] = sq ? 30 : (uint8_t)(80 + yy / 8);
      q[2] = sq ? 30 : 180;
    }
  std::string photo = dir + "\\gen_photo.png";
  writeImage(photo, px.data(), W, H, true, 95, err);
  GenInput in;
  in.task = GEN_EDIT;
  in.photo = photo;
  in.prompt = "a bird here";
  in.key = "sk-or-v1-test-not-used-000000";
  in.model.id = "test/fake";
  in.model.edits = true;
  in.model.aspects = {"1:1", "4:3", "3:4", "16:9"};
  HealStroke st;
  st.radius = 30.f / W;
  st.pts = {270.f / W, 170.f / H, 330.f / W, 170.f / H, 330.f / W, 230.f / H, 270.f / W, 230.f / H};
  in.mask = {st};
  setGenHook(fakeModel);
  GenOutput out;
  bool ok = runGen(in, out);
  std::vector<uint8_t> rgba;
  int lw = 0, lh = 0;
  bool loaded = ok && out.layers.size() == 1 && loadRgbaFile(out.layers[0].file, rgba, lw, lh);
  check(loaded, (std::string("AI edit makes one layer file") + (out.err.empty() ? "" : ": " + out.err)).c_str());
  if (loaded) {
    const GenLayer& L = out.layers[0];
    check(std::fabs(L.cx - 0.5f) < 0.03f && std::fabs(L.cy - 0.5f) < 0.04f && L.scale > 0.12f && L.scale < 0.3f,
          "the layer sits over the painted area");
    const uint8_t* c = &rgba[((size_t)(lh / 2) * lw + lw / 2) * 4];
    check(c[3] == 255 && c[1] > 150 && c[0] < 90, "inside the area: the model's pixels, fully opaque");
    check(rgba[3] < 10 && rgba[((size_t)lh * lw - 1) * 4 + 3] < 10, "the edge fades out (corners transparent)");
    check(std::fabs(out.cost - 0.01) < 1e-9, "the cost is reported");
  }
  in.task = GEN_MOVE;
  in.prompt = "bird";  // the fake model wants the word
  ok = runGen(in, out);
  bool two = ok && out.layers.size() == 2 && loadRgbaFile(out.layers[1].file, rgba, lw, lh);
  check(two, "move: a background fill and the moved piece");
  if (two) {
    const uint8_t* c = &rgba[((size_t)(lh / 2) * lw + lw / 2) * 4];
    check(c[0] > 150 && c[1] < 90 && c[3] == 255, "the moved piece keeps the original pixels");
  }
  in.task = GEN_EDIT;
  in.model.edits = false;
  check(!runGen(in, out) && !out.err.empty(), "a text-only model is refused for photo edits");
  setGenHook(nullptr);

  // Cancel: a download stops at once (closing the app must not wait on the network), and a cancel
  // made before the worker runs is not lost. The "server" is a local socket that never answers.
  {
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    SOCKET ls = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in sa = {};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof(sa);
    bool up = bind(ls, (sockaddr*)&sa, sizeof(sa)) == 0 && listen(ls, 4) == 0 && getsockname(ls, (sockaddr*)&sa, &len) == 0;
    HttpRequest hr;
    hr.url = "https://127.0.0.1:" + std::to_string(ntohs(sa.sin_port)) + "/models";
    HttpCancel hc;
    hc.reset();
    bool got = true;
    int status = 0;
    long long length = 0;
    std::string e2;
    auto t0 = std::chrono::steady_clock::now();
    std::thread th([&] { got = httpRun(hr, hc, [](const char*, size_t) { return true; }, status, length, e2); });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    hc.cancel();
    th.join();
    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    printf("  (request cancelled after %.2f s: %s)\n", s, e2.c_str());
    check(up && !got && e2 == "cancelled" && s < 3.0, "cancelling a request that hangs returns at once");
    HttpRequest plain;
    plain.url = "http://127.0.0.1:" + std::to_string(ntohs(sa.sin_port)) + "/";
    hc.reset();
    check(!httpRun(plain, hc, [](const char*, size_t) { return true; }, status, length, e2), "unencrypted http is refused");
    closesocket(ls);
    WSACleanup();
    orouter::resetCancel(orouter::kGenerate);
    orouter::cancel(orouter::kGenerate);  // pressed before the request went out
    orouter::Result r2;
    std::string e3;
    orouter::Request rq2;
    rq2.model = "x/y";
    rq2.prompt = "p";
    bool sent = orouter::generate("sk-or-v1-test-not-a-real-key-0000", rq2, r2, e3);
    check(!sent && e3 == "cancelled", "a cancel pressed before the request goes out is kept");
    orouter::resetCancel(orouter::kGenerate);
  }
  // Real lists saved from openrouter.ai, when the tester put them in the folder.
  std::string ri, rp;
  if (readTextFile(dir + "\\or_img_models.json", ri) && readTextFile(dir + "\\or_models.json", rp)) {
    std::vector<orouter::Model> real;
    size_t edits = 0, freeN = 0;
    bool okR = orouter::parseModels(ri, rp, real);
    for (const orouter::Model& m : real) {
      edits += m.edits;
      freeN += m.free;
    }
    printf("  (real OpenRouter list: %d models, %d edit photos, %d free)\n", (int)real.size(), (int)edits, (int)freeN);
    check(okR && real.size() > 20 && edits > 10, "the real OpenRouter model lists parse");
  }
}

// Font list samples: each font draws its own letters (also saves font_samples.png to look at).
void testFontSamples(const std::string& dir) {
  const char* fams[] = {"Sarabun", "Kanit", "Sriracha", "Pacifico", "Bebas Neue", "Press Start 2P"};
  const char* sample = "\xe0\xb8\xaa\xe0\xb8\xa7\xe0\xb8\xb1\xe0\xb8\xaa\xe0\xb8\x94\xe0\xb8\xb5 Aa 123";
  const int H = 40, W = 360;
  std::vector<uint8_t> sheet((size_t)W * H * 6 * 4, 255);
  std::vector<std::vector<uint8_t>> got;
  bool allInk = true;
  for (int i = 0; i < 6; i++) {
    std::vector<uint8_t> al;
    int w = 0;
    bool ok = renderFontSample(fams[i], sample, H, W, al, w);
    size_t ink = 0;
    for (uint8_t v : al) ink += v > 128;
    allInk &= ok && ink > 50 && al.size() == (size_t)w * H;
    got.push_back(al);
    for (int y = 0; y < H && ok; y++)
      for (int x = 0; x < w; x++) {
        uint8_t v = 255 - al[(size_t)y * w + x];
        uint8_t* p = &sheet[(((size_t)i * H + y) * W + x) * 4];
        p[0] = p[1] = p[2] = v;
      }
  }
  check(allInk, "font samples render with ink, at the row height");
  check(got[0] != got[3] && got[1] != got[5], "each font's sample looks different");
  std::string err;
  writePngRgba(dir + "\\font_samples.png", sheet.data(), W, H * 6, err);

  // Typing in a text layer re-renders it on every key: it has to stay well under a frame budget.
  TextSpec ts;
  ts.font = "Sarabun";
  ts.text = "\xe0\xb8\xaa\xe0\xb8\xa7\xe0\xb8\xb1\xe0\xb8\xaa\xe0\xb8\x94\xe0\xb8\xb5 Circle Room\n2026";
  ts.outline = 4.f;
  std::vector<uint8_t> rgb, al;
  int tw = 0, th = 0;
  using Clk = std::chrono::steady_clock;
  auto msSince = [](Clk::time_point s) { return std::chrono::duration<double, std::milli>(Clk::now() - s).count(); };
  auto t0 = Clk::now();
  bool okT = renderText(ts, rgb, al, tw, th, err);
  double ms = msSince(t0);
  float aspect = 0.f;
  bool okM = true;
  double msM = 1e9;
  for (int rep = 0; rep < 3; rep++) {  // best of 3: the first call can pay for a cold font cache
    t0 = Clk::now();
    okM &= measureText(ts, aspect);
    msM = std::min(msM, msSince(t0));
  }
  printf("  (text layer: render %.1f ms, measure %.2f ms)\n", ms, msM);
  check(okT && okM && th > 0 && std::fabs(aspect - (float)tw / th) < 0.002f, "measuring text gives the rendered aspect exactly");
  check(msM < 30.0, "measuring text is fast enough to run on every key");
}

// Font maker: drawn glyphs -> traced outlines -> a TrueType font Windows can render.
void testFontMaker(const std::string& dir) {
  const int N = kGlyphCell;
  auto blank = [&] { return std::vector<uint8_t>((size_t)N * N, 0); };
  std::vector<uint8_t> O = blank(), I = blank(), mark = blank();
  for (int y = 0; y < N; y++)
    for (int x = 0; x < N; x++) {
      float d = std::hypot(x - 128.f, y - 120.f);
      if (d < 78 && d > 44) O[(size_t)y * N + x] = 255;  // a ring: one outer contour, one hole
      if (x >= 112 && x < 144 && y >= kGlyphCapHeight && y < kGlyphBaseline) I[(size_t)y * N + x] = 255;
      if (x >= 120 && x < 136 && y >= 10 && y < 30) mark[(size_t)y * N + x] = 255;
    }
  auto loops = traceBitmap(O, N, N);
  check(loops.size() == 2, "a ring traces to two contours (outside and hole)");
  std::vector<FmGlyph> G(1);
  G[0].advance = 600;
  G[0].contours = {{{60, 0}, {60, 700}, {540, 700}, {540, 0}}};
  const float k = 1100.f / N;
  auto toGlyph = [&](uint32_t cp, const std::vector<uint8_t>& ink, bool zeroWidth) {
    FmGlyph g;
    g.cp = cp;
    auto L = traceBitmap(ink, N, N);
    int x0 = 1 << 20, x1 = -(1 << 20);
    for (auto& c : L) {
      std::vector<std::pair<int, int>> m;
      for (auto& q : c) {
        m.push_back({(int)std::lround(q.first * k), (int)std::lround((kGlyphBaseline - q.second) * k)});
        x0 = std::min(x0, m.back().first);
        x1 = std::max(x1, m.back().second > -100000 ? m.back().first : x1);
      }
      g.contours.push_back(m);
    }
    // wind: largest contour clockwise, the rest the other way (good enough for these shapes)
    size_t big = 0;
    auto area = [](const std::vector<std::pair<int, int>>& c) {
      long long s = 0;
      for (size_t a = 0; a < c.size(); a++) s += (long long)c[a].first * c[(a + 1) % c.size()].second - (long long)c[(a + 1) % c.size()].first * c[a].second;
      return s;
    };
    for (size_t a = 1; a < g.contours.size(); a++)
      if (std::llabs(area(g.contours[a])) > std::llabs(area(g.contours[big]))) big = a;
    for (size_t a = 0; a < g.contours.size(); a++)
      if ((area(g.contours[a]) < 0) != (a == big)) std::reverse(g.contours[a].begin(), g.contours[a].end());
    for (auto& c : g.contours)
      for (auto& q : c) q.first += zeroWidth ? -300 : 60 - x0;
    g.advance = zeroWidth ? 0 : (x1 - x0) + 120;
    return g;
  };
  G.push_back(toGlyph('I', I, false));
  G.push_back(toGlyph('O', O, false));
  G.push_back(toGlyph(0x0E48, mark, true));
  std::vector<uint8_t> ttf = writeTrueType("CR Selftest Font", G);
  std::string file = dir + "\\selftest_font.ttf";
  writeBytes(file, ttf);
  check(ttf.size() > 500 && loadPrivateFont(file) && fontAvailable("CR Selftest Font"), "the made font loads into Windows");
  TextSpec t;
  t.font = "CR Selftest Font";
  t.text = "OI";
  t.color = 0x000000FF;
  std::vector<uint8_t> rgb, al;
  int w = 0, h = 0;
  std::string err;
  bool ok = renderText(t, rgb, al, w, h, err);
  int ink = 0;
  for (uint8_t v : al) ink += v > 128;
  check(ok && ink > 1000 && w > h, "text renders in the made font");
  // The O's hole must stay empty: scan the row through the O's middle for ink, gap, ink.
  bool hole = false;
  if (ok) {
    int y = h / 2, transitions = 0;
    bool prev = false;
    for (int x = 0; x < w; x++) {
      bool on = al[(size_t)y * w + x] > 128;
      transitions += on != prev;
      prev = on;
    }
    hole = transitions >= 6;  // O left edge, hole, O right edge, I: six changes along the row
  }
  check(hole, "contours are wound so the O keeps its hole");
}

// Camera RAW files come from anywhere: damaged or crafted ones must fail cleanly.
void testRaw(const std::string& dir) {
  check(isRawFile("C:\\p\\IMG_0001.CR2") && isRawFile("a.nef") && isRawFile("b.Dng") && isRawFile("c.cr3") &&
            !isRawFile("a.jpg") && !isRawFile("folder.nef\\photo.jpg") && !isRawFile("noext"),
        "RAW files are recognised by extension");
  ImageData img;
  std::string err;
  std::string junk = dir + "\\junk.nef";
  writeBytes(junk, std::vector<uint8_t>(4096, 0x5A));
  check(!loadImage(junk, 8192, img, err) && img.px16.empty(), ("a non-RAW file named .nef is refused: " + err).c_str());
  ai::SmallImage si;
  check(!ai::decodeScaled(junk, 512, si, nullptr, err), "the AI decoder refuses it too");
  // A TIFF header (what CR2, NEF, ARW and DNG start with) whose first directory points past the end.
  std::vector<uint8_t> tiff = {'I', 'I', 42, 0, 0xF0, 0xFF, 0xFF, 0x7F};
  tiff.resize(2048, 0);
  std::string fake = dir + "\\truncated.dng";
  writeBytes(fake, tiff);
  check(!loadImage(fake, 8192, img, err), "a truncated TIFF-based RAW fails cleanly");
  std::string empty = dir + "\\empty.cr2";
  writeBytes(empty, std::vector<uint8_t>());
  check(!loadImage(empty, 8192, img, err), "an empty RAW file fails cleanly");
}

void testUpdater(const std::string& dir) {
  check(compareVersions("1.3.0", "1.2.1") > 0 && compareVersions("1.2.10", "1.2.9") > 0 &&
            compareVersions("1.2", "1.2.0") == 0 && compareVersions("1.2.1", "1.10.0") < 0,
        "versions compare by number, not by text");
  check(sha256Hex("abc", 3) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256 is correct");
  check(crc32Of("123456789", 9) == 0xCBF43926u, "CRC-32 is correct");
  std::string rel;
  check(zipEntryPath("CircleRoom/ai/model.onnx", rel) && rel == "ai\\model.onnx", "release zip paths map into the program folder");
  check(!zipEntryPath("CircleRoom/../evil.exe", rel) && !zipEntryPath("CircleRoom/ai/../../x", rel) &&
            !zipEntryPath("Other/x.exe", rel) && !zipEntryPath("CircleRoom/C:/x", rel) &&
            !zipEntryPath("CircleRoom/a\\..\\x", rel),
        "zip entries cannot escape the program folder");
  check(!zipEntryPath("CircleRoom/settings.ini", rel) && !zipEntryPath("CircleRoom/presets/mine.plook", rel),
        "an update never overwrites settings or presets");
  ReleaseInfo r;
  std::string err;
  const std::string dl = "https://github.com/Godpoom/circle-room/releases/download/v1.3.0/";
  auto feedFrom = [](const std::string& base) {
    auto asset = [&](const char* name, int size) {
      return "{\"name\":\"" + std::string(name) + "\",\"size\":" + std::to_string(size) + ",\"browser_download_url\":\"" + base + name +
             "\"}";
    };
    return "{\"tag_name\":\"v1.3.0\",\"html_url\":\"https://github.com/Godpoom/circle-room/releases/tag/v1.3.0\","
           "\"body\":\"## New\\n- **Batch** edit\",\"assets\":[" +
           asset("CircleRoom_Lite.zip", 10) + "," + asset("CircleRoom_Portable.zip", 20) + "," + asset("SHA256SUMS.txt", 9) + "]}";
  };
  const std::string feed = feedFrom(dl);
  check(parseRelease(feed, false, r, err) && r.version == "1.3.0" && r.assetUrl == dl + "CircleRoom_Portable.zip" &&
            r.assetSize == 20 && r.sumsUrl == dl + "SHA256SUMS.txt" && r.notes.find("Batch edit") != std::string::npos,
        "release info picks the Portable zip for the full build");
  check(parseRelease(feed, true, r, err) && r.assetUrl == dl + "CircleRoom_Lite.zip", "and the Lite zip for Lite");
  bool foreign = false;
  for (const char* base : {"https://evil.example/", "http://github.com/Godpoom/circle-room/releases/download/v1.3.0/",
                           "https://github.com/someone/circle-room/releases/download/v1.3.0/", "http://127.0.0.1:8000/"}) {
    ReleaseInfo q;
    if (parseRelease(feedFrom(base), false, q, err) && !q.assetUrl.empty()) foreign = true;
  }
  check(!foreign, "a download address outside this project's GitHub releases is refused");
  check(releaseFileUrl(dl + "a.zip", "a.zip") && !releaseFileUrl(dl + "../../../x/a.zip", "a.zip") &&
            !releaseFileUrl(dl + "a.zip?x=1", "a.zip") && !releaseFileUrl("https://github.com@evil.example/a.zip", "a.zip"),
        "release addresses are matched exactly");
  const std::string h1(64, 'a'), h2(64, 'B');
  check(sumFor(h1 + "  a.zip\n" + h2 + " *b.zip\r\n", "b.zip") == std::string(64, 'b') && sumFor(h1 + "  xa.zip\n", "a.zip").empty() &&
            sumFor("abc  a.zip\n", "a.zip").empty(),
        "SHA256SUMS.txt: the right line, whole names and full hashes only");
  check(!zipEntryPath("CircleRoom/NUL", rel) && !zipEntryPath("CircleRoom/ai/con.txt", rel) && !zipEntryPath("CircleRoom/a:b", rel),
        "zip entries named after Windows devices are refused");
  check(!parseRelease("{\"tag_name\":\"v1.3.0; rm\"}", false, r, err), "a malformed version is refused");
  std::string zp = dir + "\\upd.zip";
  std::vector<uint8_t> zb = storedZip({{"CircleRoom/CircleRoom.exe", "new exe"}, {"CircleRoom/ai/m.onnx", "model"}});
  writeBytes(zp, zb);
  std::vector<ZipEntry> es;
  std::vector<uint8_t> data;
  check(zipList(zp, es, err) && es.size() == 2 && zipRead(zp, es[1], data, err) &&
            std::string(data.begin(), data.end()) == "model",
        "zip reader lists and extracts");
  zb[30 + 25 + 1] ^= 0xFF;  // flip a byte of the first file's data (after its 30-byte header and name)
  writeBytes(zp, zb);
  check(zipList(zp, es, err) && !zipRead(zp, es[0], data, err), "a corrupted zip entry fails its CRC check");
  writeBytes(zp, std::vector<uint8_t>(100, 0));
  check(!zipList(zp, es, err), "a file that is not a zip is refused");
}

// Camera information and colour profiles: what goes into an exported file, and hostile input.
struct TiffMaker {  // little-endian IFD writer for the tests
  std::vector<uint8_t> ents, tail;
  uint32_t base;
  int count = 0;
  explicit TiffMaker(uint32_t at, int entries) : base(at + 2 + entries * 12 + 4) {}
  void tag(unsigned id, unsigned type, uint32_t n, const std::vector<uint8_t>& v) {
    for (uint32_t x : {id, type}) {
      ents.push_back((uint8_t)x);
      ents.push_back((uint8_t)(x >> 8));
    }
    put32(ents, n);
    if (v.size() <= 4) {
      for (size_t i = 0; i < 4; i++) ents.push_back(i < v.size() ? v[i] : 0);
    } else {
      put32(ents, base + (uint32_t)tail.size());
      tail.insert(tail.end(), v.begin(), v.end());
    }
    count++;
  }
  void text(unsigned id, std::string s) {
    s += '\0';
    tag(id, 2, (uint32_t)s.size(), std::vector<uint8_t>(s.begin(), s.end()));
  }
  void number(unsigned id, uint32_t v) { tag(id, 4, 1, {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)}); }
  std::vector<uint8_t> done() const {
    std::vector<uint8_t> b = {(uint8_t)count, 0};
    b.insert(b.end(), ents.begin(), ents.end());
    put32(b, 0);
    b.insert(b.end(), tail.begin(), tail.end());
    return b;
  }
};
std::vector<uint8_t> tiffOf(const std::vector<uint8_t>& ifd) {
  std::vector<uint8_t> b = {'I', 'I', 42, 0, 8, 0, 0, 0};
  b.insert(b.end(), ifd.begin(), ifd.end());
  return b;
}
std::vector<uint8_t> box(const char* type, const std::vector<uint8_t>& data) {
  std::vector<uint8_t> b;
  putBE32(b, (uint32_t)data.size() + 8);
  for (int i = 0; i < 4; i++) b.push_back((uint8_t)type[i]);
  b.insert(b.end(), data.begin(), data.end());
  return b;
}
std::string tagOf(const std::vector<MetaTag>& v, unsigned id) {
  for (const MetaTag& t : v)
    if (t.id == id) return std::string(t.v.begin(), t.v.end()).c_str();
  return "";
}

// A plain picture with someone in it: a face box, a top and legs in the given colours.
ai::Person dressed(ai::SmallImage& im, float cx, float y, float h, const int top[3], const int legs[3]) {
  auto box = [&](float x0, float y0, float x1, float y1, const int c[3]) {
    for (int yy = std::max(0, (int)y0); yy < std::min(im.h, (int)y1); yy++)
      for (int xx = std::max(0, (int)x0); xx < std::min(im.w, (int)x1); xx++)
        for (int k = 0; k < 3; k++) im.rgb[((size_t)yy * im.w + xx) * 3 + k] = (uint8_t)c[k];
  };
  box(cx - h, y + 1.2f * h, cx + h, y + 3.6f * h, top);
  box(cx - h, y + 3.6f * h, cx + h, y + 5.8f * h, legs);
  std::vector<ai::Person> p;
  ai::describePeople(im, {{cx - h * 0.4f, y, h * 0.8f, h, 0.9f}}, p);
  return p.empty() ? ai::Person() : p[0];
}

void testRunners() {
  printf("telling runners apart\n");
  const int red[3] = {200, 40, 40}, redDim[3] = {160, 34, 32}, blue[3] = {40, 60, 200}, black[3] = {25, 25, 28}, white[3] = {235, 235, 230},
            navy[3] = {22, 30, 70};
  auto person = [&](const int* top, const int* legs, float h = 60.f, float cx = 300.f, float y = 60.f) {
    ai::SmallImage im;
    im.w = 768;
    im.h = 512;
    im.rgb.assign((size_t)im.w * im.h * 3, 120);
    return dressed(im, cx, y, h, top, legs);
  };
  ai::Person a = person(red, black);
  check(ai::samePerson(a, person(redDim, black, 64.f, 340.f), 0.f), "the same clothes, dimmer light, a step closer: the same runner");
  check(!ai::samePerson(a, person(blue, black), 0.f), "another top: someone else");
  check(!ai::samePerson(a, person(red, white), 0.f), "the same top, other shorts: someone else");
  check(!ai::samePerson(person(black, black), person(navy, black), 0.f), "navy is not black");
  check(!ai::samePerson(person(red, black, 80.f), a, 1.f), "the same clothes but suddenly further away: the next runner");
  check(!ai::samePerson(person(red, black, 60.f, 300.f, 450.f), person(red, black, 60.f, 300.f, 450.f), 0.f),
        "only a face in the picture: not enough to say");
  // Whole bursts. All photos look alike to CLIP (the same road), as in a real race.
  std::vector<ai::PhotoInfo> ph;
  auto shoot = [&](long long t, std::vector<ai::Person> who) {
    ai::PhotoInfo p;
    p.path = "p" + std::to_string(1000 + ph.size());
    p.shot = t;
    p.hasAi = true;
    p.emb[0] = 1.f;
    p.persons = (int)who.size();
    p.people = std::move(who);
    ph.push_back(p);
  };
  ai::Person b = person(blue, black), c = person(white, navy);
  shoot(100, {a}), shoot(100, {a}), shoot(101, {a});  // 0 1 2: one burst
  shoot(101, {b}), shoot(102, {b});                   // 3 4: the next runner, in the same second
  shoot(103, {a, b}), shoot(103, {b, a});             // 5 6: two together, any order
  shoot(104, {a, c});                                 // 7: someone new beside a
  shoot(300, {a});                                    // 8: much later
  shoot(301, {});                                     // 9: nobody's face seen
  std::vector<int> g = ai::groupRunners(ph);
  check(g[0] == g[1] && g[1] == g[2] && g[3] == g[4] && g[5] == g[6], "photos of one pass stay together");
  std::set<int> ids(g.begin(), g.end());
  check(ids.size() == 6 && g[0] != g[3] && g[4] != g[5] && g[6] != g[7] && g[2] != g[8], "different people are never put together");
  {  // someone far behind is found in one photo and missed in the next
    std::vector<ai::PhotoInfo> keep;
    keep.swap(ph);
    ai::Person behind = person(white, navy, 36.f), beside = person(white, navy, 55.f);
    shoot(500, {a}), shoot(500, {a, behind}), shoot(501, {a});  // 0 1 2
    shoot(700, {a}), shoot(700, {a, beside});                   // 3 4
    shoot(900, {a, behind}), shoot(900, {behind});              // 5 6
    ph[0].aesthetic = ph[2].aesthetic = 9.f;                    // the better photos lack the one behind
    std::vector<int> h = ai::groupRunners(ph);
    ai::RankSettings r;
    r.sports = true;
    bool shown = false;
    for (const auto& e : ai::rankPhotos(ph, h, {}, r)) shown |= e.idx == 1;
    check(h[0] == h[1] && h[1] == h[2] && shown, "a runner far behind does not split a burst, and stays in the photo that is kept");
    check(h[3] != h[4] && h[5] != h[6], "a runner alongside, or on their own next, gets their own photo");
    ph.swap(keep);
  }
  std::vector<int> old = ai::groupDuplicates(ph);
  check(old[0] == old[3], "(the general grouping does put them together: the reason for this mode)");
  ai::RankSettings rs;
  rs.sports = true;
  std::set<int> seen;
  auto r1 = ai::rankPhotos(ph, g, {}, rs);
  for (const auto& e : r1) seen.insert(e.group);
  rs.keep = 2;
  check(r1.size() == 6 && seen == ids && ai::rankPhotos(ph, g, {}, rs).size() == 9, "every runner keeps a photo, or as many as asked for");
}

void testCopySettings() {
  printf("copy and paste of settings\n");
  EditParams src, dst;
  // Every number of the source differs from the target, so a field left out (or taken by mistake) shows.
  deserializeParams("exposure=1\ncontrast=11\nhighlights=12\nshadows=13\nwhites=14\nblacks=15\ntemp=16\ntint=17\nvibrance=18\n"
                    "saturation=19\ntexture=20\nclarity=21\ndehaze=22\nsharpAmount=23\nsharpRadius=2\nsharpMasking=24\nnrLum=25\n"
                    "nrColor=26\nvigAmount=27\nvigMidpoint=28\nvigFeather=29\nvigRoundness=30\ngrainAmount=31\ngrainSize=32\n"
                    "grainRoughness=33\nhslHue2=34\nhslSat3=35\nhslLum4=36\ngrade1Hue=37\ngrade1Sat=38\ngrade1Lum=39\n"
                    "gradeBlending=40\ngradeBalance=41\ncurve0=0,0.1;1,0.9\ncropX=0.1\ncropW=0.5\nstraighten=3\nrotate90=1\n"
                    "layer0Enabled=1\nlayer0Region=1\nlayer0Exposure=1\nrecover=50\nheals=2\nimg0Enabled=1\nimg0Id=1\n", src, true);
  deserializeParams("recover=20\nheals=1\nimg2Enabled=1\nimg2Id=5\nimg2Path=C:\\x.jpg\n", dst, true);
  const EditParams was = dst;
  EditParams all = dst;
  copySettings(all, src, COPY_ALL);
  EditParams want = src;  // everything, except what belongs to one photo
  want.recover = was.recover;
  want.heals = was.heals;
  std::memcpy(want.img, was.img, sizeof(want.img));
  check(sameParams(all, want), "all groups together cover every setting; layers, eraser and highlight rebuild stay");
  EditParams one = dst;
  for (unsigned g = 1; g <= COPY_CROP; g <<= 1) copySettings(one, src, g);
  check(sameParams(one, all), "the groups one by one give the same");
  EditParams none = dst;
  copySettings(none, src, 0);
  check(sameParams(none, was), "no group: nothing changes");
  EditParams def = dst;
  copySettings(def, src, COPY_DEFAULT);
  check(def.exposure == 1.f && def.grade[1].sat == 38.f && def.cropW == 1.f && def.rotate90 == 0 && !def.layers[0].enabled,
        "the usual paste leaves crop and AI regions alone");
}

void testWatermark(const std::string& dir) {
  printf("watermark\n");
  const WatermarkOptions saved = watermarkOptions();
  const int W = 900, H = 600;
  auto marked = [&](const WatermarkOptions& o, int& x0, int& y0, int& x1, int& y1) {  // where pixels changed
    std::vector<uint8_t> px((size_t)W * H * 3, 100);
    std::string err;
    bool ok = applyWatermark(px.data(), W, H, o, err);
    x0 = W, y0 = H, x1 = y1 = -1;
    for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++)
        if (px[((size_t)y * W + x) * 3] != 100) x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
    return ok;
  };
  WatermarkOptions o;
  o.on = true;
  std::string err;
  int x0, y0, x1, y1;
  check(!marked(o, x0, y0, x1, y1) && x1 < 0, "no text: refused, picture untouched");
  // A logo: left half opaque red, right half clear.
  std::vector<uint8_t> logo(200 * 100 * 4, 0);
  for (int y = 0; y < 100; y++)
    for (int x = 0; x < 100; x++) logo[(y * 200 + x) * 4] = 255, logo[(y * 200 + x) * 4 + 3] = 255;
  std::string lp = dir + "\\logo.png";
  check(writePngRgba(lp, logo.data(), 200, 100, err), "logo file for the test");
  o.kind = WM_LOGO;
  o.logo = lp;
  o.size = 20.f;  // 180 x 90 on this picture; only its left half has ink
  o.margin = 2.f;
  o.opacity = 100.f;
  bool ok = true;
  for (int pos = 0; pos < 9; pos++) {
    o.pos = pos;
    int lx = pos % 3 == 0 ? 18 : pos % 3 == 1 ? 360 : W - 18 - 180, ly = pos / 3 == 0 ? 18 : pos / 3 == 1 ? 255 : H - 18 - 90;
    ok = marked(o, x0, y0, x1, y1) && std::abs(x0 - lx) <= 1 && std::abs(y0 - ly) <= 1 && std::abs(x1 - (lx + 89)) <= 1 &&
         std::abs(y1 - (ly + 89)) <= 1 && ok;
  }
  check(ok, "nine places, right size and margin, clear parts stay clear");
  {
    std::vector<uint8_t> px((size_t)W * H * 3, 100);
    o.pos = 4;
    o.opacity = 50.f;
    applyWatermark(px.data(), W, H, o, err);
    const uint8_t* p = &px[((size_t)300 * W + 400) * 3];
    check(std::abs(p[0] - 178) <= 1 && std::abs(p[1] - 50) <= 1, "half opacity mixes half and half");
  }
  o.opacity = 100.f;
  o.pos = kWmTiled;
  ok = marked(o, x0, y0, x1, y1) && x0 < 60 && y0 < 60 && x1 > W - 60 && y1 > H - 60;
  check(ok, "repeated mark reaches every side");
  o.size = 100.f;
  o.margin = 20.f;
  o.pos = 8;
  {
    std::vector<uint8_t> px(3 * 7 * 3, 10);  // tiny and tall pictures must not break it
    check(applyWatermark(px.data(), 3, 7, o, err) && applyWatermark(px.data(), 1, 21, o, err) && applyWatermark(px.data(), 21, 1, o, err),
          "tiny pictures");
  }
  o.logo = dir + "\\gone.png";
  check(!marked(o, x0, y0, x1, y1) && x1 < 0, "missing logo: refused, picture untouched");
  o.kind = WM_TEXT;
  o.text = "\xe0\xb8\xa0\xe0\xb8\xb2\xe0\xb8\x9e Studio";
  o.size = 30.f;
  o.margin = 2.f;
  check(marked(o, x0, y0, x1, y1) && x1 >= W - 26 && y1 >= H - 26 && x1 - x0 > 230 && x1 - x0 <= 271, "Thai text mark in the corner");
  // Settings survive a save, and rubbish in the file is made harmless.
  o.text = "a=b \xc2\xa9";
  o.color = 0x336699FF;
  setWatermarkOptions(o);
  WatermarkOptions r;
  std::string t = watermarkSettings();
  for (size_t p = 0; p < t.size();) {
    size_t e = t.find('\n', p);
    std::string line = t.substr(p, e - p);
    size_t eq = line.find('=');
    if (!setWatermarkSetting(line.substr(0, eq), line.substr(eq + 1), r)) r.text = "?";
    p = e + 1;
  }
  check(r.on && r.text == o.text && r.color == o.color && r.logo == o.logo && r.size == o.size && r.pos == o.pos, "settings round-trip");
  setWatermarkSetting("wmSize", "nan", r);
  setWatermarkSetting("wmPos", "77", r);
  setWatermarkSetting("wmKind", "-3", r);
  setWatermarkOptions(r);
  r = watermarkOptions();
  check(r.size == 22.f && r.pos == 8 && r.kind == WM_TEXT && !setWatermarkSetting("lastDir", "x", r), "bad values fall back");
  setWatermarkOptions(saved);
}

void testPhotoMeta(const std::string& dir) {
  printf("camera information and colour profiles\n");
  const MetaOptions saved = metaOptions();
  std::string err;
  // A photo with everything: EXIF, GPS, a maker note, keywords, a place name.
  PhotoMeta src;
  TiffMaker gps(400, 1);
  gps.text(1, "N");
  TiffMaker exif(200, 3);
  exif.text(0x9003, "2026:12:20 06:30:15");
  exif.text(0xA434, "Test Lens 70-200");
  exif.tag(0x927C, 7, 60, std::vector<uint8_t>(60, 'x'));
  TiffMaker main(8, 6);
  main.text(0x010F, "TestCam");
  main.tag(0x0112, 3, 1, {6, 0});
  main.text(0x013B, "Someone");
  main.number(0x8769, 200);
  main.text(0x8298, "Owner");
  main.number(0x8825, 400);
  std::vector<uint8_t> t = tiffOf(main.done());
  t.resize(200);
  std::vector<uint8_t> e = exif.done();
  t.insert(t.end(), e.begin(), e.end());
  t.resize(400);
  e = gps.done();
  t.insert(t.end(), e.begin(), e.end());
  parsePhotoMeta(t.data(), t.size(), src);
  check(src.orientation == 6 && tagOf(src.ifd0, 0x010F) == "TestCam" && tagOf(src.exif, 0xA434) == "Test Lens 70-200" &&
            src.gps.size() == 1 && src.artist == "Someone" && src.copyright == "Owner",
        "EXIF of a photo is read");
  check(tagOf(src.exif, 0x927C).empty(), "maker notes are left behind");
  src.keywords = {"run", "\xE0\xB8\xA7\xE0\xB8\xB4\xE0\xB9\x88\xE0\xB8\x87 <&>"};
  src.city = "Chiang Mai";
  src.rating = 4;

  // Written into a file and read back, for each choice.
  std::vector<uint8_t> px(64 * 48 * 3, 120);
  std::string from = dir + "\\meta_src.jpg", to = dir + "\\meta_out.jpg", png = dir + "\\meta_out.png";
  auto fileWith = [&](const MetaOptions& o) {
    std::vector<uint8_t> j, seg = jpegMetaSegments(src, o, 64, 48);
    encodeJpegMem(px.data(), 64, 48, 90, j);
    j.insert(j.begin() + 20, seg.begin(), seg.end());
    return j;
  };
  MetaOptions all;
  all.keep = META_ALL;
  std::vector<uint8_t> j = fileWith(all);
  writeBytes(from, j);
  PhotoMeta m;
  check(readPhotoMeta(from, m) && m.gps.size() == 1 && m.city == "Chiang Mai" && m.keywords == src.keywords && m.rating == 4 &&
            m.orientation == 1 && tagOf(m.exif, 0x9003) == "2026:12:20 06:30:15",
        "\"everything\" keeps place, keywords, date and rating");
  setMetaOptions(MetaOptions());
  bool w1 = writeImage(to, px.data(), 64, 48, false, 90, err, from), w2 = writeImage(png, px.data(), 64, 48, true, 90, err, from);
  std::vector<unsigned char> raw;
  readFileBytes(to, raw);
  std::string bytes(raw.begin(), raw.end());
  check(w1 && readPhotoMeta(to, m) && m.gps.empty() && m.city.empty() && bytes.find("Chiang") == std::string::npos &&
            tagOf(m.exif, 0xA434) == "Test Lens 70-200" && m.keywords == src.keywords,
        "by default an export keeps the camera details and drops the place");
  check(w2 && readPhotoMeta(png, m) && m.gps.empty() && tagOf(m.ifd0, 0x010F) == "TestCam" && m.keywords == src.keywords,
        "a PNG export carries the same");
  MetaOptions own;
  own.keep = META_CREDIT_ONLY;
  own.artist = "\xE0\xB8\x9B\xE0\xB8\xB9\xE0\xB8\xA1\nA=<b>";
  own.copyright = "(c) Me";
  setMetaOptions(own);
  check(writeImage(to, px.data(), 64, 48, false, 90, err, from) && readPhotoMeta(to, m) && m.exif.empty() &&
            tagOf(m.ifd0, 0x010F).empty() && m.keywords.empty() && m.artist == own.artist && m.copyright == "(c) Me",
        "\"credit only\" leaves just the names typed in");
  setMetaOptions(MetaOptions());
  ImageData img;
  check(loadImage(to, 8192, img, err) && img.w == 64 && img.h == 48 && !img.recoloured, "the exported JPEG opens, already sRGB");
  check(loadImage(png, 8192, img, err) && img.w == 64, "the exported PNG opens");
  check(writeImage(to, px.data(), 64, 48, false, 90, err, dir + "\\gone.jpg") && readPhotoMeta(to, m) && m.ifd0.size() <= 3,
        "a missing original costs the information, not the export");
  check(writeImage(to, px.data(), 64, 48, false, 90, err), "pixels only still works");
  readFileBytes(to, raw);
  check(embeddedProfile(raw.data(), raw.size()).empty(), "and adds nothing");

  // Canon CR3 keeps three small TIFFs in boxes.
  TiffMaker cm(8, 1), ce(8, 1), cg(8, 1);
  cm.text(0x010F, "Canon");
  ce.text(0x9003, "2026:01:02 03:04:05");
  cg.text(1, "S");
  std::vector<uint8_t> uuid = {0x85, 0xC0, 0xB6, 0x87, 0x82, 0x0F, 0x11, 0xE0, 0x81, 0x11, 0xF4, 0xCE, 0x46, 0x2B, 0x6A, 0x48};
  for (const auto& b : {box("CMT1", tiffOf(cm.done())), box("CMT2", tiffOf(ce.done())), box("CMT4", tiffOf(cg.done()))})
    uuid.insert(uuid.end(), b.begin(), b.end());
  std::vector<uint8_t> cr3 = box("ftyp", {'c', 'r', 'x', ' ', 0, 0, 0, 1, 'c', 'r', 'x', ' '});
  std::vector<uint8_t> moov = box("moov", box("uuid", uuid));
  cr3.insert(cr3.end(), moov.begin(), moov.end());
  m = PhotoMeta();
  parsePhotoMeta(cr3.data(), cr3.size(), m);
  check(tagOf(m.ifd0, 0x010F) == "Canon" && tagOf(m.exif, 0x9003) == "2026:01:02 03:04:05" && m.gps.size() == 1, "CR3 information is found");

  // Damaged copies of each: random bytes changed, cut short. No crash, no huge allocation.
  uint32_t r = 12345;
  auto rnd = [&r] { return r = r * 1664525u + 1013904223u, r >> 8; };
  std::vector<unsigned char> pngBytes;
  readFileBytes(png, pngBytes);
  const std::vector<uint8_t>* kinds[] = {&t, &j, &cr3, &pngBytes, &srgbProfile()};
  size_t most = 0;
  for (int i = 0; i < 30000; i++) {
    std::vector<uint8_t> b = *kinds[i % 5];
    for (int k = 1 + (int)(rnd() % 8); k > 0; k--) b[rnd() % std::min<size_t>(b.size(), 3000)] = (rnd() & 3) ? (uint8_t)rnd() : 0xFF;
    if (rnd() % 4 == 0) b.resize(rnd() % b.size());
    b.shrink_to_fit();
    PhotoMeta x;
    parsePhotoMeta(b.data(), b.size(), x);
    most = std::max(most, jpegMetaSegments(x, all, 10, 10).size() + pngMetaChunks(x, all, 10, 10).size());
    if (i % 5 == 4) colorFixFromIcc(b.data(), b.size());
    else if (i % 50 == 1) embeddedProfile(b.data(), b.size());
  }
  check(most < 400000, "30000 damaged files: read safely, and never written back oversized");
  // An IFD that points at itself, and a count far beyond the file.
  TiffMaker loop(8, 3);
  loop.number(0x8769, 8);
  loop.number(0x8825, 8);
  loop.tag(0x010F, 2, 0xFFFFFFFFu, {8, 0, 0, 0});
  std::vector<uint8_t> lt = tiffOf(loop.done());
  m = PhotoMeta();
  parsePhotoMeta(lt.data(), lt.size(), m);
  check(tagOf(m.ifd0, 0x010F).empty(), "an EXIF block that points at itself ends");
  PhotoMeta big;
  for (unsigned k = 0; k < 200; k++) {
    MetaTag g;
    g.id = (uint16_t)(0x9300 + k);
    g.type = 7;
    g.count = 8000;
    g.v.assign(8000, 'a');
    big.exif.push_back(g);
  }
  std::vector<uint8_t> seg = jpegMetaSegments(big, all, 10, 10);
  check(seg.size() > 4 && seg.size() < 70000 && seg[1] == 0xE1, "too much EXIF is trimmed to fit one segment");

  // Colour.
  const std::vector<uint8_t>& icc = srgbProfile();
  check(icc.size() < 4000 && !colorFixFromIcc(icc.data(), icc.size()).active, "our sRGB profile changes no colour");
  std::vector<uint8_t> c = {200, 60, 60, 128, 128, 128, 255, 255, 255, 0, 0, 0};
  colorFixAdobeRgb().apply8(c);
  check(c[0] > 215 && c[1] < 62 && std::abs(c[3] - 128) <= 1 && std::abs(c[4] - 128) <= 1 && c[6] == 255 && c[7] == 255 && c[8] == 255 && c[9] == 0,
        "AdobeRGB becomes stronger in sRGB; greys, white and black stay");
  check(!colorFixFromIcc(icc.data(), 100).active, "a cut-off profile is ignored");
  // A camera's AdobeRGB JPEG has no profile, only a mark: the editor and the AI must see the same colours.
  TiffMaker mk(8, 1), sub(100, 2), inter(200, 1);
  mk.number(0x8769, 100);
  sub.tag(0xA001, 3, 1, {0xFF, 0xFF});
  sub.number(0xA005, 200);
  inter.text(1, "R03");
  std::vector<uint8_t> ad = tiffOf(mk.done());
  for (const TiffMaker* part : {&sub, &inter}) {
    ad.resize(part == &sub ? 100 : 200);
    std::vector<uint8_t> d = part->done();
    ad.insert(ad.end(), d.begin(), d.end());
  }
  std::vector<uint8_t> red(64 * 48 * 3), jr, app = {0xFF, 0xE1, 0, (uint8_t)(ad.size() + 8), 'E', 'x', 'i', 'f', 0, 0};
  for (size_t i = 0; i < red.size(); i += 3) red[i] = 200, red[i + 1] = 60, red[i + 2] = 60;
  app.insert(app.end(), ad.begin(), ad.end());
  encodeJpegMem(red.data(), 64, 48, 95, jr);
  jr.insert(jr.begin() + 2, app.begin(), app.end());
  std::string ap = dir + "\\adobe.jpg";
  writeBytes(ap, jr);
  ai::SmallImage si;
  bool both = loadImage(ap, 8192, img, err) && ai::decodeScaled(ap, 64, si, nullptr, err);
  check(both && img.recoloured && img.px8[0] > 215 && std::abs((int)img.px8[0] - (int)si.rgb[0]) <= 2 &&
            std::abs((int)img.px8[1] - (int)si.rgb[1]) <= 3,
        "a camera's AdobeRGB JPEG is recognised, with the same colours in the editor and the AI");

  // Formats Windows decodes.
  TiffMaker tm(8, 9);
  std::vector<uint8_t> sixteen(8 * 8 * 6);
  for (size_t i = 0; i < sixteen.size(); i += 2) sixteen[i + 1] = 0x80;
  auto shorts = [](std::initializer_list<int> v) {
    std::vector<uint8_t> b;
    for (int x : v) b.push_back((uint8_t)x), b.push_back((uint8_t)(x >> 8));
    return b;
  };
  tm.tag(256, 3, 1, shorts({8}));
  tm.tag(257, 3, 1, shorts({8}));
  tm.tag(258, 3, 3, shorts({16, 16, 16}));
  tm.tag(259, 3, 1, shorts({1}));
  tm.tag(262, 3, 1, shorts({2}));
  tm.number(273, 300);
  tm.tag(277, 3, 1, shorts({3}));
  tm.tag(278, 3, 1, shorts({8}));
  tm.number(279, (uint32_t)sixteen.size());
  std::vector<uint8_t> tif = tiffOf(tm.done());
  tif.resize(300);
  tif.insert(tif.end(), sixteen.begin(), sixteen.end());
  std::string tp = dir + "\\deep.tif";
  writeBytes(tp, tif);
  check(loadImage(tp, 8192, img, err) && img.is16 && img.w == 8 && std::abs((int)img.px16[0] - 14060) < 200, "a 16-bit TIFF opens at full depth");
  for (size_t cut : {(size_t)20, (size_t)150, tif.size() - 100}) {
    std::vector<uint8_t> b(tif.begin(), tif.begin() + (std::ptrdiff_t)cut);
    writeBytes(tp, b);
    loadImage(tp, 8192, img, err);  // may show what is there; must not crash
  }
  std::vector<uint8_t> bomb = tif;
  for (size_t at : {(size_t)10, (size_t)22}) bomb[at + 8] = 0x40, bomb[at + 9] = 0x9C;  // claims 40000 x 40000
  writeBytes(tp, bomb);
  check(!loadImage(tp, 8192, img, err) && img.px16.empty(), ("a TIFF claiming 1.6 gigapixels is refused: " + err).c_str());
  std::vector<uint8_t> heic = box("ftyp", {'h', 'e', 'i', 'c', 0, 0, 0, 0, 'm', 'i', 'f', '1'});
  heic.resize(200);
  writeBytes(tp, heic);
  err.clear();
  check(!loadImage(tp, 8192, img, err) && !err.empty(), "a broken HEIC fails with a message");
  setMetaOptions(saved);
}

}  // namespace

int runSelfTest(const std::vector<std::string>& args) {
  attachParentConsole();
  std::string dir = args.size() > 2 ? args[2] : dirOf(exeDir()) + "\\selftest_tmp";
  ensureDir(dir);
  printf("Circle Room self-test in %s\n", dir.c_str());
  testCache(dir);
  testImages(dir);
  testParams();
  testStrokes();
  testPaths(dir);
  testWrites(dir);
  testAgentLog(dir);
  testHostileImages(dir);
  testHostileSvg(dir);
  testHostileText(dir);
  testPathRules(dir);
  testUpdater(dir);
  testRaw(dir);
  testPhotoMeta(dir);
  testCopySettings();
  testRunners();
  testWatermark(dir);
  testFontSamples(dir);
  {
    int idle = 0, bot = 0;
    bool ok = runnerSimCheck(idle, bot);
    printf("  (logo game: idle player %d, bot %d)\n", idle, bot);
    check(ok, "logo game: standing still crashes, a careful jumper survives 2 minutes");
  }
  testAiGen(dir);
  testFontMaker(dir);
  printf("%d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
