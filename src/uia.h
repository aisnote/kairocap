#pragma once
#include "common.h"

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace sc {

// type = "element" (UI element under a click) or "focus" (focused element
// while typing); qpc = when it was requested; json = the result.
using UiaResultFn = std::function<void(const char* type, int64_t qpc, const std::string& json)>;

// Looks up UI Automation elements on a background thread so slow or hung
// target applications never delay input handling or capture. Records the
// element's name, control type, automation id, class and bounding rectangle
// (physical pixels) plus two ancestors - enough to zoom onto the exact
// control in post-production. Element values (typed text) are never read.
class UiaInspector {
 public:
  ~UiaInspector() { Stop(); }
  void Start(UiaResultFn fn);
  void Stop();
  void QueryPoint(int64_t eventId, POINT pt, int64_t qpc);
  void QueryFocus(int64_t qpc);

 private:
  struct Job {
    bool focus;
    int64_t eventId;
    POINT pt;
    int64_t qpc;
  };
  void Run();

  UiaResultFn fn_;
  std::thread thread_;
  std::mutex m_;
  std::condition_variable cv_;
  std::deque<Job> q_;
  bool stop_ = false;
};

}  // namespace sc
