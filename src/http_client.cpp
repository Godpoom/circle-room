#include "http_client.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>

#include <cstring>
#include <vector>

#include "platform_win.h"

HttpCancel::HttpCancel() : ev_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
HttpCancel::~HttpCancel() {
  if (ev_) CloseHandle((HANDLE)ev_);
}
void HttpCancel::reset() {
  flag_ = false;
  if (ev_) ResetEvent((HANDLE)ev_);
}
void HttpCancel::cancel() {
  flag_ = true;
  if (ev_) SetEvent((HANDLE)ev_);
}

namespace {

// Filled by WinHTTP's callback. Lives on the stack of httpOnce, which does not return before the
// request handle's last callback (HANDLE_CLOSING).
struct Ctx {
  HANDLE step = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HANDLE closed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  std::atomic<DWORD> error{0}, bytes{0};
  ~Ctx() {
    if (step) CloseHandle(step);
    if (closed) CloseHandle(closed);
  }
};

void CALLBACK onStatus(HINTERNET, DWORD_PTR c, DWORD what, LPVOID info, DWORD len) {
  Ctx* x = (Ctx*)c;
  if (!x) return;
  switch (what) {
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
      x->error = 0;
      SetEvent(x->step);
      break;
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
      x->bytes = len;
      x->error = 0;
      SetEvent(x->step);
      break;
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
      DWORD e = info ? ((WINHTTP_ASYNC_RESULT*)info)->dwError : ERROR_WINHTTP_INTERNAL_ERROR;
      x->error = e ? e : (DWORD)ERROR_WINHTTP_INTERNAL_ERROR;
      SetEvent(x->step);
      break;
    }
    case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING: SetEvent(x->closed); break;
    default: break;
  }
}

std::string errorText(DWORD e) { return e == ERROR_WINHTTP_TIMEOUT ? "timeout" : "network " + std::to_string(e); }

struct Handles {
  HINTERNET ses = nullptr, con = nullptr, req = nullptr;
  Ctx* ctx = nullptr;
  ~Handles() {
    if (req) {
      WinHttpCloseHandle(req);
      WaitForSingleObject(ctx->closed, INFINITE);  // no callback and no buffer use after this
    }
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
  }
};

bool httpOnce(const HttpRequest& rq, const std::string& url, HttpCancel& cancel, const std::function<bool(const char*, size_t)>& sink,
              int& status, long long& length, std::string& location, std::string& err) {
  status = 0;
  length = -1;
  std::wstring w = utf8ToWide(url);
  wchar_t host[256], path[4096], extra[4096];
  URL_COMPONENTS uc;
  std::memset(&uc, 0, sizeof(uc));
  uc.dwStructSize = sizeof(uc);
  uc.lpszHostName = host;
  uc.dwHostNameLength = 256;
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = 4096;
  uc.lpszExtraInfo = extra;
  uc.dwExtraInfoLength = 4096;
  if (!WinHttpCrackUrl(w.c_str(), 0, 0, &uc)) {
    err = "network bad address";
    return false;
  }
  bool secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
  std::wstring h(host, uc.dwHostNameLength);
  if (!secure && !(rq.allowLocalHttp && h == L"127.0.0.1")) {
    err = "network refusing plain http";
    return false;
  }
  std::wstring agent = utf8ToWide(rq.agent), hdr = utf8ToWide(rq.headers);
  std::wstring obj = std::wstring(path, uc.dwUrlPathLength) + std::wstring(extra, uc.dwExtraInfoLength);
  std::vector<char> buf(1 << 16);  // declared before the handles: WinHTTP may write to it until they are closed
  struct Wipe {  // the headers may hold an API key
    std::wstring& s;
    ~Wipe() {
      if (!s.empty()) SecureZeroMemory(&s[0], s.size() * sizeof(wchar_t));
    }
  } wipe{hdr};
  Ctx ctx;
  Handles H;
  H.ctx = &ctx;
  if (!ctx.step || !ctx.closed || !cancel.event()) {
    err = "network out of resources";
    return false;
  }
  H.ses = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
  if (!H.ses)
    H.ses = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
  if (!H.ses) {
    err = errorText(GetLastError());
    return false;
  }
  WinHttpSetTimeouts(H.ses, 15000, 15000, 60000, rq.receiveMs);
  H.con = WinHttpConnect(H.ses, h.c_str(), uc.nPort, 0);
  HINTERNET req = H.con ? WinHttpOpenRequest(H.con, rq.method, obj.empty() ? L"/" : obj.c_str(), nullptr, WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0)
                        : nullptr;
  if (!req) {
    err = errorText(GetLastError());
    return false;
  }
  DWORD_PTR cv = (DWORD_PTR)&ctx;
  DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
  if (!WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof(never)) ||
      !WinHttpSetOption(req, WINHTTP_OPTION_CONTEXT_VALUE, &cv, sizeof(cv)) ||
      WinHttpSetStatusCallback(req, onStatus, WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) ==
          WINHTTP_INVALID_STATUS_CALLBACK) {
    err = errorText(GetLastError());
    WinHttpCloseHandle(req);
    return false;
  }
  H.req = req;

  // Waits for the step just started. False: failed or cancelled, with err set.
  auto wait = [&](BOOL started) {
    if (!started) {
      err = errorText(GetLastError());
      return false;
    }
    HANDLE hs[2] = {(HANDLE)cancel.event(), ctx.step};
    DWORD r = WaitForMultipleObjects(2, hs, FALSE, (DWORD)rq.receiveMs + 120000);
    if (r == WAIT_OBJECT_0) err = "cancelled";
    else if (r != WAIT_OBJECT_0 + 1) err = "timeout";
    else if (ctx.error) err = errorText(ctx.error);
    else return true;
    return false;
  };
  if (cancel.cancelled()) {
    err = "cancelled";
    return false;
  }
  DWORD n = rq.body ? (DWORD)rq.body->size() : 0;
  if (!wait(WinHttpSendRequest(req, hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr.c_str(), (DWORD)-1L,
                               n ? (LPVOID)rq.body->data() : WINHTTP_NO_REQUEST_DATA, n, n, cv)))
    return false;
  if (!wait(WinHttpReceiveResponse(req, nullptr))) return false;

  DWORD st = 0, sz = sizeof(st);
  WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz,
                      WINHTTP_NO_HEADER_INDEX);
  status = (int)st;
  wchar_t tmp[4096];
  sz = sizeof(tmp);
  if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, tmp, &sz, WINHTTP_NO_HEADER_INDEX))
    length = _wtoi64(tmp);
  if (st >= 300 && st < 400) {
    sz = sizeof(tmp);
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, tmp, &sz, WINHTTP_NO_HEADER_INDEX))
      location = wideToUtf8(tmp);
  }
  if (length > rq.maxBytes) {
    err = "too large";
    return false;
  }
  if (!location.empty() && rq.redirectOk) return true;  // the caller goes on with the new address
  long long got = 0;
  for (;;) {
    if (!wait(WinHttpReadData(req, buf.data(), (DWORD)buf.size(), nullptr))) return false;
    DWORD rd = ctx.bytes;
    if (rd == 0) return true;
    got += rd;
    if (got > rq.maxBytes) {
      err = "too large";
      return false;
    }
    if (!sink(buf.data(), rd)) {
      err = "stopped";
      return false;
    }
  }
}

std::string hostOf(const std::string& url) {
  size_t s = url.find("://");
  if (s == std::string::npos) return "";
  s += 3;
  std::string h = url.substr(s, url.find_first_of("/?#", s) - s);
  for (char& c : h) c = (char)tolower((unsigned char)c);
  return h;
}

}  // namespace

bool httpRun(const HttpRequest& rq, HttpCancel& cancel, const std::function<bool(const char*, size_t)>& sink, int& status,
             long long& length, std::string& err) {
  err.clear();
  std::string url = rq.url;
  for (int hop = 0; hop < 6; hop++) {
    std::string loc;
    if (!httpOnce(rq, url, cancel, sink, status, length, loc, err)) return false;
    if (loc.empty() || !rq.redirectOk) return true;
    if (loc[0] == '/' && loc.compare(0, 2, "//") != 0) loc = url.substr(0, url.find_first_of("/?#", url.find("://") + 3)) + loc;
    // The host must be plain: "https://good.example@evil.example/" is a different server.
    std::string host = hostOf(loc);
    if (loc.compare(0, 8, "https://") != 0 || host.find('@') != std::string::npos || !rq.redirectOk(host)) {
      err = "network unexpected redirect";
      return false;
    }
    url = loc;
  }
  err = "network too many redirects";
  return false;
}
