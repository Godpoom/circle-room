#include "ui_export.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <windows.h>
#include <shellapi.h>

#include "gl_loader.h"
#include "i18n.h"
#include "imgui.h"
#include "layer_content.h"
#include "photo_meta.h"
#include "platform_win.h"
#include "ui_panels.h"
#include "watermark.h"

using Clock = std::chrono::steady_clock;

// ---------------------------------------------------------------- watermark window
static std::function<bool(int, std::vector<uint8_t>&, int&, int&)> g_preview;
void setWatermarkPreview(std::function<bool(int, std::vector<uint8_t>&, int&, int&)> fn) { g_preview = std::move(fn); }

namespace {

struct Preview {  // the open photo, small, with the mark on it
  unsigned tex = 0;
  int w = 0, h = 0;
  std::vector<uint8_t> base;
  std::string shown, err;  // the setting it was made for
  void reload() {
    shown.clear();
    if (g_preview && g_preview(900, base, w, h) && w > 0 && h > 0) return;
    w = 900, h = 600;  // no photo open: a plain gradient, dark to light
    base.resize((size_t)w * h * 3);
    for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++)
        for (int c = 0; c < 3; c++) base[((size_t)y * w + x) * 3 + c] = (uint8_t)(50 + 150 * x / w);
  }
  void update(const WatermarkOptions& o) {
    std::string key = watermarkSettings();
    if (tex && key == shown) return;
    shown = key;
    err.clear();
    std::vector<uint8_t> px = base;
    applyWatermark(px.data(), w, h, o, err);
    if (!tex) glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGB, GL_UNSIGNED_BYTE, px.data());
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  }
  void drop() {
    if (tex) glDeleteTextures(1, &tex);
    tex = 0;
    std::vector<uint8_t>().swap(base);
  }
} g_pv;

void mutedLabel(const char* t) {
  ImGui::PushStyleColor(ImGuiCol_Text, pal::kMuted);
  ImGui::TextUnformatted(t);
  ImGui::PopStyleColor();
}

void watermarkWindow(void* hwnd, float s) {
  ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSize(ImVec2(860 * s, 0));
  if (!ImGui::BeginPopupModal(trId(T_WmTitle, "wmdlg"), nullptr, ImGuiWindowFlags_NoResize)) return;
  if (ImGui::IsWindowAppearing()) g_pv.reload();
  WatermarkOptions o = watermarkOptions();
  g_pv.update(o);
  const float pvW = 500 * s, pvH = 400 * s;
  ImGui::BeginChild("##wmpv", ImVec2(pvW, pvH), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
  {
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + pvW, p.y + pvH), pal::kCanvas);
    float k = std::min(pvW / g_pv.w, pvH / g_pv.h), iw = g_pv.w * k, ih = g_pv.h * k;
    ImVec2 a(p.x + (pvW - iw) * 0.5f, p.y + (pvH - ih) * 0.5f);
    dl->AddImage((ImTextureID)(intptr_t)g_pv.tex, a, ImVec2(a.x + iw, a.y + ih));
  }
  ImGui::EndChild();
  ImGui::SameLine(0, 18 * s);
  ImGui::BeginGroup();
  float colW = ImGui::GetContentRegionAvail().x;
  const char* kinds[2] = {tr(T_WmText), tr(T_WmLogo)};
  ImGui::PushItemWidth(colW);
  int k = uiSegmented("wmkind", kinds, 2, o.kind);
  if (k >= 0) o.kind = k;
  ImGui::Dummy(ImVec2(0, 2 * s));
  if (o.kind == WM_TEXT) {
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", o.text.c_str());
    if (ImGui::InputTextWithHint("##wmtext", tr(T_WmTextHint), buf, sizeof(buf))) o.text = buf;
    float cw = ImGui::GetFrameHeight();
    ImGui::SetNextItemWidth(colW - cw - ImGui::GetStyle().ItemSpacing.x);
    if (ImGui::BeginCombo("##wmfont", o.font.c_str())) {
      static std::vector<FontEntry> fonts;
      if (ImGui::IsWindowAppearing()) fonts = fontList();
      for (const FontEntry& f : fonts)
        if (ImGui::Selectable(f.family.c_str(), f.family == o.font)) o.font = f.family;
      ImGui::EndCombo();
    }
    ImGui::SameLine();
    float c[3] = {(o.color >> 24) / 255.f, (o.color >> 16 & 0xFF) / 255.f, (o.color >> 8 & 0xFF) / 255.f};
    if (ImGui::ColorEdit3("##wmcol", c, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel))
      o.color = (uint32_t)std::lround(c[0] * 255) << 24 | (uint32_t)std::lround(c[1] * 255) << 16 |
                (uint32_t)std::lround(c[2] * 255) << 8 | 0xFF;
    ImGui::Checkbox(trId(T_WmOutline, "wmout"), &o.outline);
  } else {
    if (ImGui::Button(trId(T_WmChoose, "wmpick"), ImVec2(colW, 0))) {
      std::string f = openImageDialog(hwnd, o.logo.empty() ? std::string() : dirOf(o.logo));
      if (!f.empty()) o.logo = f;
    }
    uiHint(o.logo.empty() ? tr(T_WmLogoHint) : fileName(o.logo).c_str());
  }
  ImGui::Dummy(ImVec2(0, 4 * s));
  EditResult tmp;
  uiSlider(tmp, T_WmSize, "wmsize", &o.size, 3, 100, 22, "%.0f%%");
  uiSlider(tmp, T_Opacity, "wmop", &o.opacity, 5, 100, 70, "%.0f%%");
  ImGui::BeginDisabled(o.pos == kWmTiled);
  uiSlider(tmp, T_WmMargin, "wmmar", &o.margin, 0, 15, 2, "%.1f%%");
  ImGui::EndDisabled();
  ImGui::Dummy(ImVec2(0, 4 * s));
  // Place: a small picture of the frame with nine spots, or repeated all over.
  mutedLabel(tr(T_WmPlace));
  {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float gw = 132 * s, gh = 84 * s;
    dl->AddRect(p, ImVec2(p.x + gw, p.y + gh), pal::kTrack, 2 * s);
    for (int i = 0; i < 9; i++) {
      ImGui::PushID(i);
      ImVec2 q(p.x + (i % 3) * gw / 3, p.y + (i / 3) * gh / 3);
      ImGui::SetCursorScreenPos(q);
      if (ImGui::InvisibleButton("##spot", ImVec2(gw / 3, gh / 3))) o.pos = i;
      bool hov = ImGui::IsItemHovered(), sel = o.pos == i;
      ImVec2 c(q.x + gw / 6, q.y + gh / 6);
      dl->AddRectFilled(ImVec2(c.x - 11 * s, c.y - 4 * s), ImVec2(c.x + 11 * s, c.y + 4 * s),
                        sel ? pal::kAccent : hov ? pal::kMuted : pal::kFrame, 2 * s);
      ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(ImVec2(p.x + gw + 14 * s, p.y));
    if (uiPill(trId(T_WmRepeat, "wmtile"), o.pos == kWmTiled)) o.pos = o.pos == kWmTiled ? 8 : kWmTiled;
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + gh));
    ImGui::Dummy(ImVec2(0, 0));
  }
  if (!g_pv.err.empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, pal::kAccent);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + colW);
    ImGui::TextUnformatted(tr(o.kind == WM_TEXT ? T_WmNeedText : T_WmNeedLogo));
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
  }
  ImGui::PopItemWidth();
  ImGui::EndGroup();
  ImGui::Dummy(ImVec2(0, 8 * s));
  if (uiPrimaryButton(trId(T_WmUse, "wmok"), ImVec2(200 * s, 0))) {
    o.on = true;
    ImGui::CloseCurrentPopup();
  }
  ImGui::SameLine();
  if (ImGui::Button(trId(T_WmOff, "wmoff"))) {
    o.on = false;
    ImGui::CloseCurrentPopup();
  }
  setWatermarkOptions(o);
  ImGui::EndPopup();
}

}  // namespace

static bool g_openWm = false;
void openWatermarkWindow() { g_openWm = true; }

void uiWatermark(void* hwnd, float s) {
  WatermarkOptions o = watermarkOptions();
  bool open = g_openWm;
  g_openWm = false;
  if (ImGui::Checkbox(trId(T_WmTitle, "wmon"), &o.on)) {
    bool ready = o.kind == WM_TEXT ? !o.text.empty() : !o.logo.empty();
    if (o.on && !ready) {
      if (o.text.empty()) {  // a start: the name the user already gave for the file's information
        MetaOptions m = metaOptions();
        o.text = !m.copyright.empty() ? m.copyright : !m.artist.empty() ? "\xc2\xa9 " + m.artist : "";
      }
      open = true;
    }
    setWatermarkOptions(o);
  }
  ImGui::SameLine();
  if (ImGui::SmallButton(trId(T_WmSetUp, "wmset"))) open = true;
  if (o.on) uiHint(o.kind == WM_TEXT ? o.text.c_str() : fileName(o.logo).c_str());
  if (open) ImGui::OpenPopup("###wmdlg");
  watermarkWindow(hwnd, s);
  if (g_pv.tex && !ImGui::IsPopupOpen("###wmdlg")) g_pv.drop();
}

void uiPasteGroups(unsigned& groups, float s) {
  static const struct { unsigned bit; int label; } kGroups[] = {
      {COPY_LIGHT, T_PgLight},     {COPY_COLOR, T_PgColor}, {COPY_DETAIL, T_PgDetail},
      {COPY_EFFECTS, T_PgEffects}, {COPY_LOCAL, T_PgLocal}, {COPY_CROP, T_PgCrop}};
  float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  bool first = true;
  for (const auto& g : kGroups) {
    float w = ImGui::CalcTextSize(tr(g.label)).x + 16 * s;
    if (!first && ImGui::GetItemRectMax().x + 6 * s + w < right) ImGui::SameLine(0, 6 * s);
    first = false;
    ImGui::PushID((int)g.bit);
    if (uiPill(trId(g.label, "grp"), (groups & g.bit) != 0)) groups ^= g.bit;
    ImGui::PopID();
  }
}

// ---------------------------------------------------------------- job
void ExportMany::run(Slot& s, std::function<void(Slot&)> fn) {
  s.ready = false;
  s.th = std::thread([&s, fn]() {
    try {
      fn(s);
    } catch (const std::exception& e) {  // out of memory on one photo fails that photo only
      s.ok = false;
      s.err = e.what();
    }
    s.ready = true;
  });
}

void ExportMany::open(std::vector<std::string> photos, bool paste) {
  if (active_ || photos.empty()) return;
  pending_ = std::move(photos);
  editedCount_ = 0;
  for (const std::string& p : pending_) editedCount_ += fileExists(sidecarPath(p)) || fileExists(p + kLegacySidecarExt);
  opt_.paste = paste;
  opt_.files = !paste;
  opt_.onlyEdited = false;
  done_ = false;
  openDlg_ = true;
}

static size_t freeMemoryMB() {
  MEMORYSTATUSEX m = {};
  m.dwLength = sizeof(m);
  GlobalMemoryStatusEx(&m);
  return (size_t)(std::min(m.ullAvailPhys, m.ullAvailPageFile) >> 20);
}
constexpr size_t kSlotMB = 700;  // one 45-megapixel RAW while it is being decoded

void ExportMany::start(std::vector<std::string> photos, const ExportManyOptions& o) {
  if (active_ || photos.empty()) return;
  opt_ = o;
  items_ = std::move(photos);
  slots_.clear();
  names_.clear();
  undo_.clear();
  pos_ = 0;
  exported_ = pasted_ = skipped_ = failed_ = 0;
  err_.clear();
  cancel_ = done_ = false;
  active_ = true;
  slotMax_ = std::clamp<size_t>(std::min<size_t>(freeMemoryMB() / kSlotMB, std::thread::hardware_concurrency() / 2), 1, 8);
  started_ = Clock::now();
}

void ExportMany::shutdown() {
  cancel_ = true;
  for (auto& s : slots_)
    if (s->th.joinable()) s->th.join();  // a file being written is finished
  slots_.clear();
  active_ = false;
}

void ExportMany::fail(const std::string& path, const std::string& err) {
  failed_++;
  if (err_.empty()) err_ = fileName(path) + ": " + err;
}

// Free on the disk and not promised to another photo of this run, which may still be encoding.
std::string ExportMany::outName(const std::string& path) {
  const std::string ext = opt_.png ? ".png" : ".jpg", stem = fileStem(path);
  auto lower = [](std::string v) {
    for (char& c : v) c = (char)tolower((unsigned char)c);
    return v;
  };
  for (int k = 1; k < 100000; k++) {
    std::string p = opt_.outDir + "\\" + stem + (k > 1 ? " (" + std::to_string(k) + ")" : "") + ext;
    if (names_.count(lower(p)) || fileExists(p) || isDirectory(p) || fileExists(sidecarPath(p))) continue;
    names_.insert(lower(p));
    return p;
  }
  return "";
}

bool ExportMany::begin(ExportManyHost& h, const std::string& path) {
  std::string sc;
  EditParams p;
  if (readSidecar(path, sc)) deserializeParams(sc, p, true);
  if (opt_.onlyEdited && isDefault(p)) {
    skipped_++;
    return false;
  }
  if (opt_.paste) {
    EditParams was = p;
    copySettings(p, opt_.copied, opt_.groups);
    if (!sameParams(was, p)) {
      std::string text = isDefault(p) ? std::string() : serializeParams(p, true) + sidecarStrokeLines(sc);
      if (!writeSidecar(path, text)) {
        fail(path, "cannot save the settings beside the photo");
        return false;
      }
      undo_.push_back({path, sc, text});
      sc = text;
      if (h.edited) h.edited(path);
    }
    pasted_++;
  }
  if (!opt_.files) return false;
  auto s = std::make_unique<Slot>();
  s->path = path;
  s->sidecar = sc;
  s->params = p;
  Renderer* r = h.renderer();
  int maxDim = r ? r->maxTextureSize() : 8192;
  slots_.push_back(std::move(s));
  run(*slots_.back(), [maxDim](Slot& x) {
    prepareEdited(x.path, x.params, x.assets);  // AI regions and highlight rebuild, only where used
    x.ok = loadImage(x.path, maxDim, x.img, x.err);
  });
  return true;
}

void ExportMany::pump(ExportManyHost& h) {
  if (!active_) return;
  for (auto& sp : slots_) {
    Slot& s = *sp;
    if (s.stage == WAITING || !s.ready) continue;
    s.th.join();
    if (s.stage == DECODING && s.ok && !cancel_) {
      s.stage = WAITING;
      continue;
    }
    if (s.stage == ENCODING && s.ok) exported_++;
    else if (!cancel_ || s.stage == ENCODING) {
      fail(s.path, s.err);
      ULARGE_INTEGER freeB;
      if (s.stage == ENCODING && GetDiskFreeSpaceExW(utf8ToWide(opt_.outDir).c_str(), &freeB, nullptr, nullptr) &&
          freeB.QuadPart < (64ull << 20)) {
        err_ = tr(T_ExpDiskFull);  // every photo after this one would fail too
        cancel_ = true;
      }
    }
    sp.reset();
  }
  if (cancel_)
    for (auto& sp : slots_)
      if (sp && sp->stage == WAITING) sp.reset();
  slots_.erase(std::remove(slots_.begin(), slots_.end(), nullptr), slots_.end());
  for (auto& sp : slots_) {  // one GPU render per frame, oldest first
    Slot& s = *sp;
    if (s.stage != WAITING) continue;
    Renderer* r = h.renderer();
    s.ok = r && renderEdited(*r, s.path, s.params, s.sidecar, s.img, s.rgb, s.w, s.h, s.err, opt_.longEdge, &s.assets);
    s.assets = EditAssets();
    s.out = s.ok ? outName(s.path) : std::string();
    s.stage = ENCODING;
    bool png = opt_.png;
    int q = opt_.quality;
    run(s, [png, q](Slot& x) {
      if (x.ok) x.ok = applyWatermark(x.rgb, x.w, x.h, x.err) && writeImage(x.out, x.rgb.data(), x.w, x.h, png, q, x.err, x.path);
      std::vector<uint8_t>().swap(x.rgb);
    });
    break;
  }
  auto t0 = Clock::now();
  while (!cancel_ && pos_ < items_.size() && slots_.size() < slotMax_ &&
         (slots_.empty() || freeMemoryMB() > kSlotMB)) {
    begin(h, items_[pos_++]);
    if (Clock::now() - t0 > std::chrono::milliseconds(12)) break;  // pasting only: keep the app smooth
  }
  if (slots_.empty() && (cancel_ || pos_ >= items_.size())) {
    active_ = false;
    done_ = true;
    seconds_ = std::chrono::duration<double>(Clock::now() - started_).count();
    trimWorkingSet();
  }
}

void ExportMany::undoPaste(ExportManyHost& h) {
  for (const Undo& u : undo_) {
    std::string now;
    readSidecar(u.path, now);
    if (now != u.after) continue;  // edited again since: the newer work stays
    if (writeSidecar(u.path, u.before) && h.edited) h.edited(u.path);
  }
  undo_.clear();
}

// ---------------------------------------------------------------- windows
void ExportMany::drawDialog(ExportManyHost& h) {
  float s = h.scale;
  if (openDlg_) {
    ImGui::OpenPopup("###exportmany");
    openDlg_ = false;
    if (!h.copied) opt_.paste = false;
    if (!opt_.paste) opt_.files = true;
  }
  ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSize(ImVec2(520 * s, 0));
  if (!ImGui::BeginPopupModal(trId(opt_.files ? T_ExpManyTitle : T_PasteManyTitle, "exportmany"), nullptr,
                              ImGuiWindowFlags_AlwaysAutoResize))
    return;
  char b[400];
  snprintf(b, sizeof(b), tr(T_BatchCount), (int)pending_.size());
  ImGui::PushFont(g_fontBold);
  ImGui::TextUnformatted(b);
  ImGui::PopFont();
  if (!opt_.paste) uiHint(tr(T_ExpManyHint));
  ImGui::Dummy(ImVec2(0, 4 * s));
  ImGui::BeginDisabled(!h.copied);
  ImGui::Checkbox(trId(T_ExpPaste, "empaste"), &opt_.paste);
  ImGui::EndDisabled();
  ImGui::Indent(30 * s);
  if (!h.copied) {
    uiHint(tr(T_ExpPasteNone));
  } else if (opt_.paste) {
    snprintf(b, sizeof(b), tr(T_ExpPasteFrom), h.copiedFrom.c_str());
    uiHint(b);
    if (h.pasteGroups) uiPasteGroups(*h.pasteGroups, s);
    uiHint(tr(T_ExpPasteHint));
  }
  ImGui::Unindent(30 * s);
  ImGui::Checkbox(trId(T_ExpFiles, "emfiles"), &opt_.files);
  std::string dir = chosenDir_.empty() ? dirOf(pending_.front()) + "\\export" : chosenDir_;
  if (opt_.files) {
    ImGui::Indent(30 * s);
    const char* fmts[2] = {"JPEG", "PNG"};
    int f = uiSegmented("emfmt", fmts, 2, *h.png);
    if (f >= 0) *h.png = f;
    EditResult tmp;
    if (!*h.png) {
      float q = (float)*h.quality;
      uiSlider(tmp, T_Quality, "emq", &q, 10, 100, 92, "%.0f");
      *h.quality = (int)q;
    }
    bool rs = *h.resize != 0;
    if (ImGui::Checkbox(trId(T_ResizeLong, "emresize"), &rs)) *h.resize = rs;
    if (rs) {
      ImGui::SameLine();
      ImGui::SetNextItemWidth(-FLT_MIN);
      ImGui::InputInt("##emlong", h.longEdge, 100, 500);
      *h.longEdge = std::clamp(*h.longEdge, 64, 65535);
    }
    uiWatermark(h.hwnd, s);
    if (!opt_.paste) {
      snprintf(b, sizeof(b), tr(T_ExpOnlyEdited), editedCount_);
      ImGui::BeginDisabled(editedCount_ == 0);
      ImGui::Checkbox((std::string(b) + "###emonly").c_str(), &opt_.onlyEdited);
      ImGui::EndDisabled();
    }
    ImGui::Dummy(ImVec2(0, 2 * s));
    uiMetaOptions(s);
    ImGui::Dummy(ImVec2(0, 2 * s));
    mutedLabel(tr(T_ExpFolder));
    ImGui::SameLine();
    if (ImGui::SmallButton(trId(T_ExpChange, "emdir"))) {
      std::string d = pickFolderDialog(h.hwnd, dirOf(pending_.front()));
      if (!d.empty()) chosenDir_ = d;
    }
    uiHint(dir.c_str());
    ImGui::Unindent(30 * s);
  }
  ImGui::Dummy(ImVec2(0, 8 * s));
  ImGui::BeginDisabled(!opt_.files && !(opt_.paste && h.copied));
  if (uiPrimaryButton(trId(opt_.files ? T_ExpStart : T_PasteStart, "emgo"), ImVec2(240 * s, 0))) {
    ImGui::CloseCurrentPopup();
    if (opt_.files && !ensureDir(dir)) {
      h.toast(std::string(tr(T_ExportFailed)) + ": " + dir);
    } else {
      opt_.outDir = dir;
      opt_.png = *h.png != 0;
      opt_.quality = *h.quality;
      opt_.longEdge = *h.resize ? *h.longEdge : 0;
      if (h.pasteGroups) opt_.groups = *h.pasteGroups;
      if (h.copied) opt_.copied = *h.copied;
      if (opt_.paste || !opt_.files) opt_.onlyEdited = false;
      ExportManyOptions o = opt_;
      start(std::move(pending_), o);
    }
    pending_.clear();
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button(trId(T_Cancel, "emcancel"))) {
    pending_.clear();
    ImGui::CloseCurrentPopup();
  }
  ImGui::EndPopup();
}

void ExportMany::drawCard(ExportManyHost& h) {
  if (!showing()) return;
  float s = h.scale;
  const ImGuiViewport* vp = ImGui::GetMainViewport();
  ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - 20 * s, vp->WorkPos.y + vp->WorkSize.y - 44 * s),
                          ImGuiCond_Always, ImVec2(1, 1));
  ImGui::SetNextWindowSize(ImVec2(400 * s, 0));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(28, 27, 25, 245));
  ImGui::PushStyleColor(ImGuiCol_Border, pal::kAccent);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * s, 12 * s));
  ImGui::Begin("##exportprogress", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                   ImGuiWindowFlags_NoNav | ImGuiWindowFlags_AlwaysAutoResize);
  char b[600];
  int n = (int)items_.size(), finished = (int)(pos_ - slots_.size());
  ImGui::PushFont(g_fontBold);
  if (active_) snprintf(b, sizeof(b), tr(opt_.files ? T_ExpProgress : T_PasteProgress), finished, n);
  else if (opt_.files) snprintf(b, sizeof(b), tr(T_ExpDone), exported_, seconds_);
  else snprintf(b, sizeof(b), tr(T_PasteDone), pasted_);
  ImGui::TextUnformatted(b);
  ImGui::PopFont();
  if (active_) {
    double t = std::chrono::duration<double>(Clock::now() - started_).count();
    ImGui::ProgressBar(n ? (float)finished / n : 1.f, ImVec2(-FLT_MIN, 6 * s), "");
    if (finished >= 3 && t > 2) {
      double left = t / finished * (n - finished);
      snprintf(b, sizeof(b), left >= 90 ? tr(T_ExpLeftMin) : tr(T_ExpLeftSec),
               left >= 90 ? (int)std::lround(left / 60) : std::max(1, (int)std::lround(left)));
      uiHint(b);
    }
    ImGui::BeginDisabled(cancel_);
    if (ImGui::SmallButton(trId(T_Cancel, "emstop"))) cancel_ = true;
    ImGui::EndDisabled();
  } else {
    if (failed_ || skipped_) {
      snprintf(b, sizeof(b), tr(T_ExpProblems), skipped_, failed_);
      uiHint(b);
    }
    if (!err_.empty()) {
      ImGui::PushStyleColor(ImGuiCol_Text, pal::kAccent);
      ImGui::PushTextWrapPos(0.f);
      ImGui::TextUnformatted(err_.c_str());
      ImGui::PopTextWrapPos();
      ImGui::PopStyleColor();
    }
    if (opt_.files && exported_) {
      uiHint(opt_.outDir.c_str());
      if (ImGui::SmallButton(trId(T_ExpOpenFolder, "emopen")))
        ShellExecuteW(nullptr, L"explore", utf8ToWide(opt_.outDir).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
      ImGui::SameLine();
    }
    if (!undo_.empty()) {
      if (ImGui::SmallButton(trId(T_PasteUndo, "emundo"))) {
        undoPaste(h);
        h.toast(tr(T_PasteUndone));
        done_ = false;
      }
      ImGui::SameLine();
    }
    if (ImGui::SmallButton(trId(T_Close, "emclose"))) done_ = false;
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
  ImGui::PopStyleColor(2);
}

void ExportMany::draw(ExportManyHost& h) {
  drawDialog(h);
  drawCard(h);
}
