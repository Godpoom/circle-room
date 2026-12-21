#include "ai/cache.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>

#include "platform_win.h"

namespace ai {

static const char kMagic[4] = {'P', 'E', 'A', 'I'};
static const uint32_t kVersion = 3;     // v3: a list that can be added to, and people
static const uint32_t kOldVersion = 2;  // still read: a count, then records without people

// Limits for files read back from disk. A folder can hold someone else's cache files, so a
// damaged or crafted one must never make us allocate gigabytes or read past the data.
static const uint64_t kMaxCacheBytes = 768ull << 20;  // ~200k photos at ~2.6 KB each, some of them twice
static const uint32_t kMaxEntries = 200000;
static const uint32_t kMaxThumbBytes = 8u << 20;       // thumbnails are ~20-60 KB JPEGs

static std::string cachePath(const std::string& folder) { return folder + "\\.photoeditor_ai"; }
static std::string thumbPath(const std::string& folder) { return folder + "\\.photoeditor_thumbs"; }

static uint32_t checksum(const uint8_t* p, size_t n) {  // FNV-1a
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
  return h;
}

namespace {
struct Writer {
  std::vector<uint8_t> b;
  void raw(const void* p, size_t n) { b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n); }
  template <class T>
  void pod(const T& v) { raw(&v, sizeof(T)); }
  void str(const std::string& s) {
    pod((uint32_t)s.size());
    raw(s.data(), s.size());
  }
};
struct Reader {
  const uint8_t* p;
  const uint8_t* end;
  bool ok = true;
  void raw(void* d, size_t n) {
    if ((size_t)(end - p) < n) { ok = false; std::memset(d, 0, n); return; }
    std::memcpy(d, p, n);
    p += n;
  }
  template <class T>
  void pod(T& v) { raw(&v, sizeof(T)); }
  void str(std::string& s) {
    uint32_t n = 0;
    pod(n);
    if (!ok || n > 4096 || (size_t)(end - p) < n) { ok = false; return; }
    s.assign((const char*)p, n);
    p += n;
  }
};
}  // namespace

// One record: its length, a checksum, then the fields.
static void putRecord(Writer& out, const PhotoInfo& p) {
  Writer w;
  w.str(fileName(p.path));
  w.pod(p.size); w.pod(p.mtime); w.pod(p.w); w.pod(p.h); w.pod(p.shot);
  w.pod(p.feat);
  w.pod(p.faces); w.pod(p.faceSharp); w.pod(p.faceArea); w.pod(p.eyesOpen);
  uint8_t hasAi = p.hasAi;
  w.pod(hasAi);
  w.pod(p.aesthetic);
  w.raw(p.prompts, sizeof(p.prompts));
  w.raw(p.emb, sizeof(p.emb));
  w.raw(&p.tone, sizeof(p.tone));
  w.pod(p.thumbOff); w.pod(p.thumbLen);
  w.pod(p.persons);
  uint8_t n = (uint8_t)std::min<size_t>(p.people.size(), kMaxPeople);
  w.pod(n);
  for (int i = 0; i < n; i++) {
    w.pod(p.people[i].x); w.pod(p.people[i].y); w.pod(p.people[i].size); w.pod(p.people[i].sharp);
    w.raw(p.people[i].look, sizeof(p.people[i].look));
  }
  out.pod((uint32_t)w.b.size());
  out.pod(checksum(w.b.data(), w.b.size()));
  out.raw(w.b.data(), w.b.size());
}

static void putHeader(Writer& w) {
  w.raw(kMagic, 4);
  w.pod(kVersion);
  w.pod((uint32_t)sizeof(Features));
}

bool saveCache(const std::string& folder, const std::vector<PhotoInfo>& items) {
  std::string tmp = cachePath(folder) + ".tmp";
  FILE* f = ufopen(tmp, "wb");
  if (!f) return false;
  Writer w;
  putHeader(w);
  bool ok = true;
  for (const PhotoInfo& p : items) {
    putRecord(w, p);
    if (w.b.size() < (1u << 20)) continue;
    ok = fwrite(w.b.data(), 1, w.b.size(), f) == w.b.size() && ok;
    w.b.clear();
  }
  ok = fwrite(w.b.data(), 1, w.b.size(), f) == w.b.size() && ok;
  ok = (fclose(f) == 0) && ok;
  if (!ok) { deleteFileU(tmp); return false; }
  return replaceFileU(tmp, cachePath(folder)) && setHiddenU(cachePath(folder));
}

bool appendCache(const std::string& folder, const std::vector<PhotoInfo>& items, size_t from) {
  if (from >= items.size()) return true;
  bool fresh = !fileExists(cachePath(folder));
  Writer w;
  if (fresh) putHeader(w);
  for (size_t i = from; i < items.size(); i++) putRecord(w, items[i]);
  FILE* f = ufopen(cachePath(folder), "ab");
  if (!f) return false;
  setvbuf(f, nullptr, _IONBF, 0);  // one write: a program reading meanwhile sees whole records
  bool ok = fwrite(w.b.data(), 1, w.b.size(), f) == w.b.size();
  ok = (fclose(f) == 0) && ok;
  if (fresh) setHiddenU(cachePath(folder));
  return ok;
}

// Smallest possible record: empty name plus every fixed-size field.
static size_t minRecordBytes() {
  PhotoInfo p;
  return sizeof(uint32_t) + sizeof(p.size) + sizeof(p.mtime) + sizeof(p.w) + sizeof(p.h) + sizeof(p.shot) +
         sizeof(p.feat) + sizeof(p.faces) + sizeof(p.faceSharp) + sizeof(p.faceArea) + sizeof(p.eyesOpen) + 1 +
         sizeof(p.aesthetic) + sizeof(p.prompts) + sizeof(p.emb) + sizeof(p.tone) + sizeof(p.thumbOff) + sizeof(p.thumbLen);
}

static bool finite(const float* v, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (!std::isfinite(v[i])) return false;
  return true;
}

// Values that later feed sorting and maths: NaN would break std::sort's ordering.
static bool plausible(const PhotoInfo& p) {
  static_assert(sizeof(Features) % sizeof(float) == 0, "Features holds floats only");
  return p.w >= 0 && p.h >= 0 && p.faces >= 0 && p.faces <= 1000 &&
         finite((const float*)&p.feat, sizeof(p.feat) / sizeof(float)) && std::isfinite(p.faceSharp) &&
         std::isfinite(p.faceArea) && std::isfinite(p.eyesOpen) && std::isfinite(p.aesthetic) &&
         finite(p.prompts, P_COUNT) && finite(p.emb, kEmbDim) && finite(p.tone.v, kToneDim) && p.thumbLen <= kMaxThumbBytes &&
         p.persons >= -1 && p.persons <= 1000 &&
         std::all_of(p.people.begin(), p.people.end(),
                     [](const Person& q) { return std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.size) && std::isfinite(q.sharp); });
}

// A bare file name: a crafted cache must not point outside its folder.
static bool plainName(const std::string& n) {
  return !n.empty() && n != "." && n != ".." && n.find_first_of(std::string("\\/:\0", 4)) == std::string::npos;
}

static void readFields(Reader& r, const std::string& folder, PhotoInfo& p, std::string& name) {
  r.str(name);
  p.path = folder + "\\" + name;
  r.pod(p.size); r.pod(p.mtime); r.pod(p.w); r.pod(p.h); r.pod(p.shot);
  r.pod(p.feat);
  r.pod(p.faces); r.pod(p.faceSharp); r.pod(p.faceArea); r.pod(p.eyesOpen);
  uint8_t hasAi = 0;
  r.pod(hasAi);
  p.hasAi = hasAi != 0;
  r.pod(p.aesthetic);
  r.raw(p.prompts, sizeof(p.prompts));
  r.raw(p.emb, sizeof(p.emb));
  r.raw(&p.tone, sizeof(p.tone));
  r.pod(p.thumbOff); r.pod(p.thumbLen);
}

bool loadCache(const std::string& folder, std::vector<PhotoInfo>& out, CacheState* state) {
  out.clear();
  CacheState st;
  if (state) *state = st;
  unsigned long long fsize = 0;
  long long mtime = 0;
  if (!fileInfo(cachePath(folder), fsize, mtime) || fsize > kMaxCacheBytes) return false;  // too big: re-analyse
  std::vector<unsigned char> b;
  if (!readFileBytes(cachePath(folder), b)) return false;
  Reader r{b.data(), b.data() + b.size()};
  char magic[4];
  uint32_t ver = 0, featSize = 0;
  r.raw(magic, 4);
  r.pod(ver);
  r.pod(featSize);
  if (!r.ok || std::memcmp(magic, kMagic, 4) != 0 || (ver != kVersion && ver != kOldVersion) || featSize != sizeof(Features)) return false;
  if (ver == kOldVersion) {
    uint32_t n = 0;
    r.pod(n);
    // The count must fit in the bytes that follow; otherwise the file is damaged.
    if (!r.ok || n > kMaxEntries || (size_t)(r.end - r.p) / minRecordBytes() < n) return false;
    out.reserve(n);
    for (uint32_t i = 0; i < n && r.ok; i++) {
      PhotoInfo p;
      std::string name;
      readFields(r, folder, p, name);
      if (r.ok && plainName(name) && plausible(p)) out.push_back(std::move(p));  // a bad entry is just analysed again
    }
    if (!r.ok) out.clear();
    return r.ok;
  }
  std::unordered_map<std::string, size_t> at;  // name -> place in out
  st.clean = true;
  while (r.p < r.end) {
    uint32_t len = 0, sum = 0;
    r.pod(len);
    r.pod(sum);
    // Cut short while it was being written, or damaged: what came before is still good.
    if (!r.ok || (size_t)(r.end - r.p) < len || len < minRecordBytes() || st.records >= 2 * (size_t)kMaxEntries ||
        checksum(r.p, len) != sum) {
      st.clean = false;
      break;
    }
    Reader one{r.p, r.p + len};
    r.p += len;
    st.records++;
    PhotoInfo p;
    std::string name;
    readFields(one, folder, p, name);
    one.pod(p.persons);
    uint8_t n = 0;
    one.pod(n);
    if (n > kMaxPeople) one.ok = false;
    for (int i = 0; i < n && one.ok; i++) {
      Person q;
      one.pod(q.x); one.pod(q.y); one.pod(q.size); one.pod(q.sharp);
      one.raw(q.look, sizeof(q.look));
      p.people.push_back(q);
    }
    if (p.persons != (int)p.people.size()) p.persons = -1, p.people.clear();  // look again when it matters
    if (!one.ok || !plainName(name) || !plausible(p)) continue;
    auto it = at.find(name);
    if (it != at.end()) {
      out[it->second] = std::move(p);
    } else if (out.size() < kMaxEntries) {
      at[name] = out.size();
      out.push_back(std::move(p));
    }
  }
  if (state) *state = st;
  return true;
}

int clearFolderCache(const std::string& folder) {
  int n = 0;
  for (const std::string& f : {cachePath(folder), cachePath(folder) + ".tmp", thumbPath(folder)})
    n += deleteFileU(f) ? 1 : 0;
  std::string dir = folder + "\\.photoeditor_cache";
  for (const std::string& f : listFiles(dir, "")) {
    std::string name = fileName(f);
    auto ends = [&](const char* suf) {
      size_t k = std::strlen(suf);
      return name.size() >= k && name.compare(name.size() - k, k, suf) == 0;
    };
    bool ours = ends(".recover.png") || (ends(".png") && name.find(".heal-") != std::string::npos) ||
                ends(".png.part") || ends(".tmp");
    if (ours && deleteFileU(f)) n++;
  }
  return n;
}

bool ThumbStore::openAppend(const std::string& folder) {
  close();
  f_ = ufopen(thumbPath(folder), "ab");
  if (f_) setHiddenU(thumbPath(folder));
  return f_ != nullptr;
}

bool ThumbStore::append(const std::vector<uint8_t>& jpeg, uint64_t& off, uint32_t& len) {
  if (!f_) return false;
  _fseeki64(f_, 0, SEEK_END);
  off = (uint64_t)_ftelli64(f_);
  len = (uint32_t)jpeg.size();
  return fwrite(jpeg.data(), 1, jpeg.size(), f_) == jpeg.size();
}

void ThumbStore::close() {
  if (f_) fclose(f_);
  f_ = nullptr;
}

bool readThumb(const std::string& folder, uint64_t off, uint32_t len, std::vector<uint8_t>& out) {
  out.clear();
  if (!len || len > kMaxThumbBytes) return false;
  FILE* f = ufopen(thumbPath(folder), "rb");
  if (!f) return false;
  // The slice must lie inside the file before anything is allocated.
  bool ok = _fseeki64(f, 0, SEEK_END) == 0;
  long long size = ok ? _ftelli64(f) : -1;
  ok = ok && size >= 0 && off <= (uint64_t)size && len <= (uint64_t)size - off;
  if (ok) {
    out.resize(len);
    ok = _fseeki64(f, (long long)off, SEEK_SET) == 0 && fread(out.data(), 1, len, f) == len;
  }
  fclose(f);
  if (!ok) out.clear();
  return ok;
}

}  // namespace ai
