// Export many photos, without AI: every photo is saved exactly as it is edited, optionally after
// pasting the copied settings on it first. Several photos are decoded and encoded at once on
// worker threads; only the short GPU render runs on the UI thread, so the app stays usable.
// The watermark window shared by every export dialog lives here too.
#pragma once
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "image_io.h"
#include "params.h"
#include "ui_cull.h"

// Watermark on/off with a button that opens its window (preview, text or logo, place, size).
void uiWatermark(void* hwnd, float scale);
void openWatermarkWindow();  // opens with the next uiWatermark (--ui-shot)
// Picture for the preview: fills an RGB image at most maxDim wide/high; false = none.
void setWatermarkPreview(std::function<bool(int maxDim, std::vector<uint8_t>& rgb, int& w, int& h)> fn);
// The groups of settings a paste takes over, as toggles.
void uiPasteGroups(unsigned& groups, float scale);

struct ExportManyHost {
  void* hwnd = nullptr;
  float scale = 1.f;
  std::function<Renderer*()> renderer;             // the small AI renderer
  std::function<void(const std::string&)> toast;
  std::function<void(const std::string&)> edited;  // a photo's .pedit was rewritten
  const EditParams* copied = nullptr;              // settings the user copied, or null
  std::string copiedFrom;                          // photo they came from
  unsigned* pasteGroups = nullptr;
  int *png = nullptr, *quality = nullptr, *resize = nullptr, *longEdge = nullptr;  // as in the export dialog
};

struct ExportManyOptions {
  bool paste = false, files = true, onlyEdited = false;
  unsigned groups = COPY_DEFAULT;
  EditParams copied;
  bool png = false;
  int quality = 92, longEdge = 0;  // longEdge 0: full size
  std::string outDir;
};

class ExportMany {
 public:
  ~ExportMany() { shutdown(); }
  void open(std::vector<std::string> photos, bool paste = false);  // shows the dialog for these photos
  void draw(ExportManyHost& h);                                    // dialog + progress card; every frame
  void start(std::vector<std::string> photos, const ExportManyOptions& o);
  void pump(ExportManyHost& h);  // every frame
  bool busy() const { return active_; }
  bool showing() const { return active_ || done_; }
  void shutdown();
  int exported() const { return exported_; }
  int pasted() const { return pasted_; }
  int failed() const { return failed_; }
  const std::string& error() const { return err_; }
  void undoPaste(ExportManyHost& h);  // puts back every .pedit the last run changed (and nobody touched since)

 private:
  enum Stage { DECODING, WAITING, ENCODING };
  struct Slot {  // one photo in the works
    Stage stage = DECODING;
    std::string path, sidecar, out, err;
    EditParams params;
    ImageData img;
    EditAssets assets;
    std::vector<uint8_t> rgb;
    int w = 0, h = 0;
    bool ok = false;
    std::thread th;
    std::atomic<bool> ready{false};
  };
  void run(Slot& s, std::function<void(Slot&)> fn);
  bool begin(ExportManyHost& h, const std::string& path);  // false: nothing left to do for this photo
  void fail(const std::string& path, const std::string& err);
  std::string outName(const std::string& path);
  void drawDialog(ExportManyHost& h);
  void drawCard(ExportManyHost& h);

  // dialog
  std::vector<std::string> pending_;
  bool openDlg_ = false;
  int editedCount_ = 0;
  ExportManyOptions opt_;
  std::string chosenDir_;
  // job
  std::vector<std::string> items_;
  std::vector<std::unique_ptr<Slot>> slots_;
  std::set<std::string> names_;  // output names in use by this run (lower case)
  bool active_ = false, cancel_ = false, done_ = false;
  size_t pos_ = 0, slotMax_ = 1;
  int exported_ = 0, pasted_ = 0, skipped_ = 0, failed_ = 0;
  std::string err_;
  struct Undo { std::string path, before, after; };
  std::vector<Undo> undo_;
  std::chrono::steady_clock::time_point started_;
  double seconds_ = 0;
};
