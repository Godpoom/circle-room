#include "updater.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <mutex>
#include <climits>
#include <cstdio>
#include <cstring>

#include "mcp_json.h"
#include "platform_win.h"
#include "stb_image.h"  // zlib inflate (the implementation lives in image_io.cpp)
#include "version.h"

namespace {

const char* kFeed = "https://api.github.com/repos/Godpoom/circle-room/releases/latest";
const char* kSums = "SHA256SUMS.txt";

const char* kFiles = "https://github.com/Godpoom/circle-room/releases/download/";
const long long kMaxDownload = 1500LL << 20;  // the Portable zip is about 400 MB
const uint32_t kMaxEntry = 256u << 20;        // the largest model is about 115 MB
// Held while an update is being installed, so a second Circle Room neither installs nor tidies up.
const wchar_t* kBusyMutex = L"Local\\CircleRoomUpdate";

// GitHub serves release files from its own storage hosts.
bool githubHost(const std::string& h) {
  const std::string tail = ".githubusercontent.com";
  return h == "github.com" || h == "api.github.com" ||
         (h.size() > tail.size() && h.compare(h.size() - tail.size(), tail.size(), tail) == 0);
}

// GET into memory (body) or into a file.
bool httpGet(const std::string& url, std::string* body, const std::string& file, long long maxBytes,
             std::atomic<long long>* got, std::atomic<long long>* total, HttpCancel& cancel, std::string& err) {
  HttpRequest rq;
  rq.url = url;
  rq.agent = std::string("CircleRoom-Updater/") + CR_VERSION_STR;
  rq.headers = "Accept: application/vnd.github+json, application/octet-stream, */*\r\n";
  rq.maxBytes = maxBytes;
  rq.redirectOk = githubHost;
#ifdef CIRCLEROOM_TEST_FEED
  rq.allowLocalHttp = true;
#endif
  FILE* out = file.empty() ? nullptr : ufopen(file, "wb");
  if (!file.empty() && !out) {
    err = "!nowrite";
    return false;
  }
  int status = 0;
  long long length = -1;
  std::string e;
  bool ok = httpRun(rq, cancel, [&](const char* d, size_t n) {
    if (status != 200) return true;
    if (total && length > 0) *total = length;
    if (out && fwrite(d, 1, n, out) != n) return false;
    if (body) body->append(d, n);
    if (got) *got += (long long)n;
    return true;
  }, status, length, e);
  if (out && fclose(out) != 0 && ok) {
    ok = false;
    e = "stopped";
  }
  if (ok && status != 200) {
    err = "!http " + std::to_string(status);
    return false;
  }
  if (!ok) err = e == "cancelled" ? "!cancelled" : e == "stopped" ? "!nowrite" : e.compare(0, 7, "network") == 0 ? "!" + e : "!network " + e;
  return ok;
}

// "## Fixes\n**Bold** item" -> plain lines for the dialog.
std::string plainNotes(const std::string& md) {
  std::string out;
  size_t pos = 0;
  while (pos <= md.size() && out.size() < 6000) {
    size_t e = md.find('\n', pos);
    std::string ln = md.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
    pos = e == std::string::npos ? md.size() + 1 : e + 1;
    if (!ln.empty() && ln.back() == '\r') ln.pop_back();
    size_t i = 0;
    while (i < ln.size() && ln[i] == '#') i++;
    if (i) ln = ln.substr(ln.find_first_not_of(' ', i) == std::string::npos ? ln.size() : ln.find_first_not_of(' ', i));
    std::string clean;
    for (size_t k = 0; k < ln.size(); k++) {
      if (ln.compare(k, 2, "**") == 0) {
        k++;
        continue;
      }
      if (ln[k] == '`') continue;
      clean += ln[k];
    }
    if (clean.compare(0, 2, "- ") == 0 || clean.compare(0, 2, "* ") == 0) clean = "\xe2\x80\xa2 " + clean.substr(2);
    out += clean + "\n";
  }
  while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
  return out;
}

// A symbolic link or junction. (Not any reparse point: OneDrive marks its ordinary files with those.)
bool isLink(const std::string& path) {
  WIN32_FIND_DATAW fd;
  HANDLE f = FindFirstFileW(utf8ToWide(path).c_str(), &fd);
  if (f == INVALID_HANDLE_VALUE) return false;
  FindClose(f);
  return (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
         (fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK || fd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
}

// Whether rel, below dir, passes through a link to somewhere else.
bool throughLink(const std::string& dir, const std::string& rel) {
  for (size_t e = rel.find('\\');; e = rel.find('\\', e + 1)) {
    if (isLink(dir + "\\" + rel.substr(0, e))) return true;
    if (e == std::string::npos) return false;
  }
}

bool mkdirs(const std::string& dir) {
  if (dir.size() < 3 || isDirectory(dir)) return true;
  if (!mkdirs(dirOf(dir))) return false;
  return ensureDir(dir) || isDirectory(dir);
}

// Deletes a folder we own (the staging area), files first. Links are removed, never followed.
void removeTree(const std::string& dir) {
  if (isLink(dir)) {
    if (!RemoveDirectoryW(utf8ToWide(dir).c_str())) DeleteFileW(utf8ToWide(dir).c_str());
    return;
  }
  WIN32_FIND_DATAW fd;
  HANDLE f = FindFirstFileW(utf8ToWide(dir + "\\*").c_str(), &fd);
  if (f != INVALID_HANDLE_VALUE) {
    do {
      std::wstring n = fd.cFileName;
      if (n == L"." || n == L"..") continue;
      std::string p = dir + "\\" + wideToUtf8(n);
      if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || isLink(p)) removeTree(p);
      else {
        SetFileAttributesW(utf8ToWide(p).c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(utf8ToWide(p).c_str());
      }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
  }
  SetFileAttributesW(utf8ToWide(dir).c_str(), FILE_ATTRIBUTE_NORMAL);
  RemoveDirectoryW(utf8ToWide(dir).c_str());
}

bool crcOfFile(const std::string& path, uint32_t& crc) {
  FILE* f = ufopen(path, "rb");
  if (!f) return false;
  std::vector<char> buf(1 << 16);
  crc = 0;
  size_t n;
  while ((n = fread(buf.data(), 1, buf.size(), f)) > 0) crc = crc32Of(buf.data(), n, crc);
  bool ok = !ferror(f);
  fclose(f);
  return ok;
}

uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

}  // namespace

// ---------------------------------------------------------------- small pieces
std::string updateFeedUrl() {
#ifdef CIRCLEROOM_TEST_FEED  // a local fake release; never defined in a build that is published
  wchar_t buf[1024];
  DWORD n = GetEnvironmentVariableW(L"CIRCLEROOM_UPDATE_FEED", buf, 1024);
  if (n > 0 && n < 1024) return wideToUtf8(buf);
#endif
  return kFeed;
}

bool releaseFileUrl(const std::string& url, const std::string& name) {
#ifdef CIRCLEROOM_TEST_FEED
  if (url.compare(0, 17, "http://127.0.0.1:") == 0) return true;
#endif
  const std::string pre = kFiles, tail = "/" + name;
  if (url.size() <= pre.size() + tail.size() || url.compare(0, pre.size(), pre) != 0 ||
      url.compare(url.size() - tail.size(), tail.size(), tail) != 0)
    return false;
  // between them: the tag, as one plain path part
  std::string tag = url.substr(pre.size(), url.size() - pre.size() - tail.size());
  return tag.find("..") == std::string::npos &&
         tag.find_first_not_of("0123456789.-_abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") == std::string::npos;
}

std::string sumFor(const std::string& sums, const std::string& name) {
  size_t pos = 0;
  while (pos < sums.size()) {
    size_t e = sums.find('\n', pos);
    std::string ln = sums.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
    pos = e == std::string::npos ? sums.size() : e + 1;
    while (!ln.empty() && (ln.back() == '\r' || ln.back() == ' ')) ln.pop_back();
    if (ln.find_first_not_of("0123456789abcdefABCDEF") != 64 || ln[64] != ' ') continue;
    size_t at = ln.find_first_not_of(" *", 64);
    if (at == std::string::npos || ln.substr(at) != name) continue;
    std::string hex = ln.substr(0, 64);
    for (char& c : hex) c = (char)tolower((unsigned char)c);
    return hex;
  }
  return "";
}

int compareVersions(const std::string& a, const std::string& b) {
  size_t i = 0, j = 0;
  for (int part = 0; part < 4; part++) {
    long x = 0, y = 0;
    while (i < a.size() && a[i] >= '0' && a[i] <= '9') x = std::min(x * 10 + (a[i++] - '0'), 1000000L);
    while (j < b.size() && b[j] >= '0' && b[j] <= '9') y = std::min(y * 10 + (b[j++] - '0'), 1000000L);
    if (x != y) return x < y ? -1 : 1;
    if (i < a.size() && a[i] == '.') i++;
    if (j < b.size() && b[j] == '.') j++;
  }
  return 0;
}

bool parseRelease(const std::string& text, bool lite, ReleaseInfo& out, std::string& err) {
  Json j;
  if (!json::parse(text, j) || !j.isObj()) {
    err = "!badfeed";
    return false;
  }
  std::string tag = j.str("tag_name");
  if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag.erase(0, 1);
  if (tag.empty() || tag.size() > 20 || tag.find_first_not_of("0123456789.") != std::string::npos || !isdigit((unsigned char)tag[0])) {
    err = "!badfeed";
    return false;
  }
  out = ReleaseInfo();
  out.version = tag;
  out.notes = plainNotes(j.str("body"));
  out.pageUrl = j.str("html_url");
  out.assetName = lite ? "CircleRoom_Lite.zip" : "CircleRoom_Portable.zip";
  if (const Json* as = j.get("assets"))
    for (const Json& a : as->a) {
      if (!a.isObj()) continue;
      std::string n = a.str("name");
      if (n == out.assetName) {
        out.assetUrl = a.str("browser_download_url");
        out.assetSize = (long long)std::clamp(a.num("size", 0), 0.0, 1e12);
      } else if (n == kSums) {
        out.sumsUrl = a.str("browser_download_url");
      }
    }
  if (!releaseFileUrl(out.assetUrl, out.assetName) || !releaseFileUrl(out.sumsUrl, kSums) || out.assetSize > kMaxDownload) {
    out.assetUrl.clear();
    out.sumsUrl.clear();
    err = "!noasset";  // the update can still be downloaded by hand from the release page
    return true;
  }
  return true;
}

bool zipEntryPath(const std::string& name, std::string& rel) {
  const std::string root = "CircleRoom/";
  if (name.compare(0, root.size(), root) != 0 || name.size() == root.size() || name.back() == '/') return false;
  std::string r = name.substr(root.size());
  if (r.find('\\') != std::string::npos || r.find(':') != std::string::npos) return false;
  for (unsigned char c : r)
    if (c < 32) return false;
  size_t pos = 0;
  while (pos <= r.size()) {
    size_t e = r.find('/', pos);
    std::string part = r.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
    if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ' || reservedFileName(part)) return false;
    pos = e == std::string::npos ? r.size() + 1 : e + 1;
  }
  std::replace(r.begin(), r.end(), '/', '\\');
  std::string low = r;
  for (char& c : low) c = (char)tolower((unsigned char)c);
  // never the user's own files, nor our staging area
  if (low == "settings.ini" || low.compare(0, 8, "presets\\") == 0 || low.compare(0, 8, ".update\\") == 0 ||
      (low.size() > 4 && low.compare(low.size() - 4, 4, ".old") == 0))
    return false;
  rel = r;
  return true;
}

uint32_t crc32Of(const void* data, size_t n, uint32_t crc) {
  static uint32_t T[256];
  static std::once_flag once;  // thread-safe: called from worker threads too
  std::call_once(once, [] {
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      T[i] = c;
    }
  });
  const uint8_t* p = (const uint8_t*)data;
  crc = ~crc;
  for (size_t i = 0; i < n; i++) crc = T[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
  return ~crc;
}

namespace {
struct Sha {
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_HASH_HANDLE h = nullptr;
  bool ok = false;
  Sha() {
    ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
         BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0;
  }
  ~Sha() {
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
  }
  void add(const void* d, size_t n) {
    const uint8_t* p = (const uint8_t*)d;
    while (ok && n > 0) {
      ULONG k = (ULONG)std::min<size_t>(n, 1u << 30);
      ok = BCryptHashData(h, (PUCHAR)p, k, 0) == 0;
      p += k;
      n -= k;
    }
  }
  std::string hex() {
    uint8_t d[32];
    if (!ok || BCryptFinishHash(h, d, 32, 0) != 0) return std::string();
    static const char* X = "0123456789abcdef";
    std::string s;
    for (uint8_t b : d) {
      s += X[b >> 4];
      s += X[b & 15];
    }
    return s;
  }
};
}  // namespace

std::string sha256Hex(const void* data, size_t n) {
  Sha s;
  s.add(data, n);
  return s.hex();
}

bool sha256File(const std::string& path, std::string& hex) {
  FILE* f = ufopen(path, "rb");
  if (!f) return false;
  Sha s;
  std::vector<char> buf(1 << 16);
  size_t n;
  while ((n = fread(buf.data(), 1, buf.size(), f)) > 0) s.add(buf.data(), n);
  bool ok = !ferror(f);
  fclose(f);
  hex = ok ? s.hex() : std::string();
  return !hex.empty();
}

// ---------------------------------------------------------------- zip (stored / deflate, no zip64)
bool zipList(const std::string& zip, std::vector<ZipEntry>& out, std::string& err) {
  out.clear();
  err = "!badzip";
  FILE* f = ufopen(zip, "rb");
  if (!f) return false;
  _fseeki64(f, 0, SEEK_END);
  long long size = _ftelli64(f);
  long long tailLen = std::min<long long>(size, 65535 + 22);
  std::vector<uint8_t> tail((size_t)tailLen);
  _fseeki64(f, size - tailLen, SEEK_SET);
  bool ok = tailLen >= 22 && fread(tail.data(), 1, tail.size(), f) == tail.size();
  long long eocd = -1;
  for (long long i = tailLen - 22; ok && i >= 0; i--)
    if (rd32(&tail[(size_t)i]) == 0x06054b50) {
      eocd = i;
      break;
    }
  if (eocd < 0) {
    fclose(f);
    return false;
  }
  const uint8_t* e = &tail[(size_t)eocd];
  uint32_t count = rd16(e + 10), cdSize = rd32(e + 12), cdOff = rd32(e + 16);
  if (count == 0xFFFF || cdOff == 0xFFFFFFFFu || (long long)cdOff + cdSize > size || cdSize > (64u << 20) || count > 20000) {
    fclose(f);
    return false;
  }
  std::vector<uint8_t> cd(cdSize);
  _fseeki64(f, cdOff, SEEK_SET);
  ok = cdSize > 0 && fread(cd.data(), 1, cd.size(), f) == cd.size();
  fclose(f);
  size_t p = 0;
  for (uint32_t i = 0; ok && i < count; i++) {
    if (p + 46 > cd.size() || rd32(&cd[p]) != 0x02014b50) return false;
    ZipEntry z;
    z.flags = rd16(&cd[p + 8]);
    z.method = rd16(&cd[p + 10]);
    z.crc = rd32(&cd[p + 16]);
    z.csize = rd32(&cd[p + 20]);
    z.usize = rd32(&cd[p + 24]);
    uint16_t n = rd16(&cd[p + 28]), x = rd16(&cd[p + 30]), c = rd16(&cd[p + 32]);
    z.offset = rd32(&cd[p + 42]);
    if (p + 46 + n + x + c > cd.size()) return false;
    z.name.assign((const char*)&cd[p + 46], n);
    p += 46 + (size_t)n + x + c;
    out.push_back(z);
  }
  if (!ok) return false;
  err.clear();
  return true;
}

bool zipRead(const std::string& zip, const ZipEntry& z, std::vector<uint8_t>& out, std::string& err) {
  err = "!badzip " + z.name;
  out.clear();
  if ((z.flags & 1) || (z.method != 0 && z.method != 8) || z.usize > kMaxEntry || z.csize > kMaxEntry + (1u << 20) ||
      (z.method == 0 && z.csize != z.usize))
    return false;
  FILE* f = ufopen(zip, "rb");
  if (!f) return false;
  _fseeki64(f, 0, SEEK_END);
  long long size = _ftelli64(f);
  uint8_t h[30] = {};
  _fseeki64(f, z.offset, SEEK_SET);
  bool ok = fread(h, 1, 30, f) == 30 && rd32(h) == 0x04034b50;
  long long data = (long long)z.offset + 30 + rd16(h + 26) + rd16(h + 28);
  ok = ok && data + z.csize <= size;
  std::vector<uint8_t> in;
  if (ok) {
    in.resize(z.csize);
    _fseeki64(f, data, SEEK_SET);
    ok = z.csize == 0 || fread(in.data(), 1, in.size(), f) == in.size();
  }
  fclose(f);
  if (!ok) return false;
  if (z.method == 0) {
    out.swap(in);
  } else {
    out.resize(z.usize);
    if (z.usize > 0 && z.csize > 0) {
      int r = stbi_zlib_decode_noheader_buffer((char*)out.data(), (int)z.usize, (const char*)in.data(), (int)in.size());
      if (r != (int)z.usize) {
        out.clear();
        return false;
      }
    } else if (z.usize > 0) {
      out.clear();
      return false;
    }
  }
  if (crc32Of(out.data(), out.size()) != z.crc) {
    out.clear();
    return false;
  }
  err.clear();
  return true;
}

// ---------------------------------------------------------------- Updater
bool Updater::liteBuild() { return !fileExists(exeDir() + "\\ai\\onnxruntime.dll"); }

ReleaseInfo Updater::latest() const {
  std::lock_guard<std::mutex> lk(m_);
  return rel_;
}
std::string Updater::error() const {
  std::lock_guard<std::mutex> lk(m_);
  return err_;
}
void Updater::fail(const std::string& e) {
  {
    std::lock_guard<std::mutex> lk(m_);
    err_ = e;
  }
  state_ = Failed;
}

void Updater::check(bool manual) {
  if (working() || state_ == Ready) return;
  poll();
  if (th_.joinable()) return;
  manual_ = manual;
  cancel_.reset();
  done_ = false;
  state_ = Checking;
  th_ = std::thread([this]() { run(false); });
}

void Updater::install() {
  if (state_ != Available && state_ != Failed) return;
  poll();
  if (th_.joinable()) return;
  ReleaseInfo r = latest();
  if (r.assetUrl.empty()) return;
  cancel_.reset();
  done_ = false;
  got_ = 0;
  total_ = r.assetSize;
  state_ = Downloading;
  th_ = std::thread([this]() { run(true); });
}

void Updater::poll() {
  if (done_ && th_.joinable()) {
    th_.join();
    done_ = false;
  }
}

void Updater::shutdown() {
  cancel_.cancel();
  if (th_.joinable()) th_.join();
}

void Updater::run(bool doInstall) {
  std::string err;
  try {
    if (!doInstall) {
      std::string body;
      ReleaseInfo r;
      if (!httpGet(updateFeedUrl(), &body, "", 2 << 20, nullptr, nullptr, cancel_, err) ||
          !parseRelease(body, liteBuild(), r, err)) {
        fail(err);
      } else {
        {
          std::lock_guard<std::mutex> lk(m_);
          rel_ = r;
          err_ = err;  // "!noasset": newer, but only by manual download
        }
        state_ = compareVersions(r.version, CR_VERSION_STR) > 0 ? Available : UpToDate;
      }
      done_ = true;
      return;
    }
    const std::string stage = exeDir() + "\\.update";
    HANDLE busy = CreateMutexW(nullptr, FALSE, kBusyMutex);
    if (busy && GetLastError() == ERROR_ALREADY_EXISTS) {
      fail("!install another Circle Room is updating");
    } else {
      bool ok = false;
      try {
        ok = installFiles(latest(), stage, err);
      } catch (const std::exception& e) {
        err = std::string("!install ") + e.what();
      }
      if (!ok) removeTree(stage);  // a failed or cancelled attempt leaves nothing behind
      if (ok) state_ = Ready;
      else fail(err);
    }
    if (busy) CloseHandle(busy);
  } catch (const std::exception& e) {
    fail(std::string("!install ") + e.what());
  }
  done_ = true;
}

bool Updater::installFiles(const ReleaseInfo& r, const std::string& stage, std::string& err) {
  const std::string dir = exeDir();
  removeTree(stage);  // leftovers of an interrupted attempt
  const std::string zip = stage + "\\" + r.assetName, part = zip + ".part";
  err = "!nowrite";
  if (!mkdirs(stage) || !writeTextFile(stage + "\\probe", "x")) return false;
  setHiddenU(stage);

  // The expected hash first: without it there is no point in downloading the rest.
  std::string sums, have;
  if (!httpGet(r.sumsUrl, &sums, "", 64 << 10, nullptr, nullptr, cancel_, err)) return false;
  const std::string want = sumFor(sums, r.assetName);
  if (want.empty()) {
    err = "!badhash";
    return false;
  }
  long long cap = r.assetSize > 0 ? std::min(r.assetSize, kMaxDownload) : kMaxDownload;
  if (!httpGet(r.assetUrl, nullptr, part, cap, &got_, &total_, cancel_, err)) return false;
  state_ = Installing;
  if (!replaceFileU(part, zip)) {
    err = "!nowrite";
    return false;
  }
  if (!sha256File(zip, have) || have != want) {
    err = "!badhash";
    return false;
  }

  std::vector<ZipEntry> entries;
  if (!zipList(zip, entries, err)) return false;
  // Stage every changed file first; nothing in the program folder changes until all are ready.
  std::vector<std::pair<std::string, std::string>> files;  // target, staged
  long long unpacked = 0;
  for (const ZipEntry& z : entries) {
    if (cancel_.cancelled()) {
      err = "!cancelled";
      return false;
    }
    if (z.name.empty() || z.name.back() == '/') continue;
    std::string rel;
    unpacked += z.usize;
    if (!zipEntryPath(z.name, rel) || unpacked > 2 * kMaxDownload || throughLink(dir, rel)) {
      err = "!badzip " + z.name;
      return false;
    }
    std::string target = dir + "\\" + rel;
    unsigned long long sz = 0;
    long long mt = 0;
    uint32_t crc = 0;
    if (fileInfo(target, sz, mt) && sz == z.usize && crcOfFile(target, crc) && crc == z.crc) continue;  // unchanged
    std::vector<uint8_t> data;
    if (!zipRead(zip, z, data, err)) return false;
    std::string staged = stage + "\\new\\" + rel;
    FILE* f = mkdirs(dirOf(staged)) ? ufopen(staged, "wb") : nullptr;
    bool w = f && (data.empty() || fwrite(data.data(), 1, data.size(), f) == data.size());
    if (f && fclose(f) != 0) w = false;
    if (!w) {
      err = "!nowrite";
      return false;
    }
    files.push_back({target, staged});
  }

  // Swap in: the old file (even the running exe) is renamed aside first; undo all on any failure.
  struct Moved {
    std::string target, old;
  };
  std::vector<Moved> moved;
  moved.reserve(files.size());
  const unsigned long long tag = GetTickCount64() + 100000;  // always 6 digits or more, see cleanupOld
  DWORD bad = 0;
  for (const auto& fl : files) {
    std::wstring t = utf8ToWide(fl.first);
    std::string old;
    if (fileExists(fl.first)) {
      old = fl.first + "." + std::to_string(tag) + ".old";
      if (!MoveFileExW(t.c_str(), utf8ToWide(old).c_str(), MOVEFILE_REPLACE_EXISTING)) bad = GetLastError() | 0x80000000u;
    } else if (!mkdirs(dirOf(fl.first))) {
      bad = GetLastError() | 0x80000000u;
    }
    if (bad) break;
    if (!MoveFileExW(utf8ToWide(fl.second).c_str(), t.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      bad = GetLastError() | 0x80000000u;
      if (!old.empty()) MoveFileExW(utf8ToWide(old).c_str(), t.c_str(), MOVEFILE_REPLACE_EXISTING);
      break;
    }
    moved.push_back({fl.first, old});
  }
  if (bad) {
    for (auto it = moved.rbegin(); it != moved.rend(); ++it) {
      std::wstring t = utf8ToWide(it->target);
      if (it->old.empty()) DeleteFileW(t.c_str());
      else MoveFileExW(utf8ToWide(it->old).c_str(), t.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    err = "!install " + std::to_string(bad & 0x7FFFFFFFu);
    return false;
  }
  deleteFileU(zip);
  err.clear();
  return true;
}

bool Updater::restart(const std::string& reopen) {
  std::wstring exe = utf8ToWide(exeDir() + "\\CircleRoom.exe");
  std::wstring cmd = L"\"" + exe + L"\"";
  if (!reopen.empty() && reopen.find('"') == std::string::npos)
    cmd += L" \"" + utf8ToWide(reopen) + (reopen.back() == '\\' ? L"\\\"" : L"\"");  // "C:\" would escape the quote
  STARTUPINFOW si;
  std::memset(&si, 0, sizeof(si));
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi;
  std::wstring dir = utf8ToWide(exeDir());
  if (!CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) return false;
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}

// "name.123456.old", the way installFiles() renames: the user's own *.old files are left alone.
static bool ourOldFile(const std::wstring& n) {
  if (n.size() < 12 || _wcsicmp(n.c_str() + n.size() - 4, L".old") != 0) return false;
  size_t e = n.size() - 4, b = e;
  while (b > 0 && n[b - 1] >= L'0' && n[b - 1] <= L'9') b--;
  return e - b >= 6 && b > 1 && n[b - 1] == L'.';
}

static void removeOldIn(const std::string& d, int depth) {
  WIN32_FIND_DATAW fd;
  HANDLE f = FindFirstFileW(utf8ToWide(d + "\\*").c_str(), &fd);
  if (f == INVALID_HANDLE_VALUE) return;
  do {
    std::wstring n = fd.cFileName;
    if (n == L"." || n == L"..") continue;
    std::string p = d + "\\" + wideToUtf8(n);
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
      if (ourOldFile(n)) DeleteFileW(utf8ToWide(p).c_str());
    } else if (depth > 0 && !isLink(p)) {
      removeOldIn(p, depth - 1);
    }
  } while (FindNextFileW(f, &fd));
  FindClose(f);
}

void Updater::cleanupOld() {
  if (HANDLE busy = OpenMutexW(SYNCHRONIZE, FALSE, kBusyMutex)) {  // another window is installing right now
    CloseHandle(busy);
    return;
  }
  std::string dir = exeDir();
  if (isDirectory(dir + "\\.update")) removeTree(dir + "\\.update");
  removeOldIn(dir, 0);
  for (const char* sub : {"\\ai", "\\LICENSES", "\\fonts"}) removeOldIn(dir + sub, 3);
}
