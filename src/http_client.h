// One HTTPS request at a time, blocking the calling worker thread, for the updater and the
// OpenRouter client. Cancelling from another thread only sets an event: every WinHTTP handle is
// opened, used and closed by the thread that runs the request, so a handle can never be closed
// (and its number handed to another request) while it is in use.
#pragma once
#include <atomic>
#include <functional>
#include <string>

// Reset it on the starting thread before launching the worker, never in the worker: a cancel
// pressed right after the start is then never lost.
class HttpCancel {
 public:
  HttpCancel();
  ~HttpCancel();
  HttpCancel(const HttpCancel&) = delete;
  HttpCancel& operator=(const HttpCancel&) = delete;
  void reset();
  void cancel();
  bool cancelled() const { return flag_; }
  void* event() const { return ev_; }

 private:
  std::atomic<bool> flag_{false};
  void* ev_;
};

struct HttpRequest {
  const wchar_t* method = L"GET";
  std::string url;
  std::string agent = "CircleRoom";
  std::string headers;             // "Name: value\r\n..."
  const std::string* body = nullptr;
  int receiveMs = 20000;
  long long maxBytes = 2 << 20;    // a longer answer is an error
  bool allowLocalHttp = false;     // tests: http://127.0.0.1
  // Redirects are followed only when this is set and accepts the new host (https only). Without
  // it a 3xx answer is returned as it is: headers may hold a key that no other host should see.
  bool (*redirectOk)(const std::string& host) = nullptr;
};

// False on network errors, with err = "cancelled", "timeout", "too large", "stopped" (sink returned
// false) or "network <code>". status and length (-1 unknown) are set before the first sink call.
bool httpRun(const HttpRequest& rq, HttpCancel& cancel, const std::function<bool(const char*, size_t)>& sink, int& status,
             long long& length, std::string& err);
