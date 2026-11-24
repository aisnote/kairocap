#pragma once
#include "common.h"
#include "encoder.h"

#include <functional>
#include <memory>

namespace sc {

struct WindowInfo {
  bool valid = false;
  HWND hwnd = nullptr;
  std::wstring title, cls, process;
  DWORD pid = 0;
  RECT rect = {};
};

enum class FreshMode {
  Immediate,  // newest desktop image presented at or before the due time
  AfterDue,   // first desktop image presented at/after the due time (or newest after grace)
};

struct CaptureRequest {
  std::string trigger;  // left_down, left_up, right_down, ..., continuous, wheel
  int64_t eventQpc = 0;
  int64_t dueQpc = 0;
  int delayMs = 0;
  FreshMode mode = FreshMode::Immediate;
  int64_t eventId = -1;          // id in events.jsonl, -1 for continuous ticks
  POINT mousePos = {};           // mouse position at the event / tick
  unsigned buttons = 0;          // pressed buttons at the event / tick
  std::string cursor;            // cursor shape id
  WindowInfo window;             // target window
  int segmentId = 0;             // >0: video frame of file `segmentId`; 0 = PNG snapshot
  bool endSegment = false;       // control marker: close the video of segmentId
};

struct MonitorInfo {
  int index = 0;         // position in CaptureManager::Monitors() (0 = the recorded monitor)
  int displayNumber = 0; // 1-based position among all displays (RecordMonitor=N)
  HMONITOR hmon = nullptr;
  std::wstring device;
  RECT rect = {};
  bool primary = false;
  int rotation = 1;
  UINT dpi = 96;
};

struct CapturedFrame {
  CaptureRequest req;
  std::shared_ptr<const Image> image;  // set for PNG frames
  int64_t presentQpc = 0;  // when this desktop image was presented by DWM
  int64_t captureQpc = 0;  // when it was read back / sent to the encoder
  int monitorIndex = 0;
  std::string videoFile;   // set for frames encoded into a video segment
  int64_t videoFrame = -1;
  int64_t videoPtsUs = 0;
  bool dropped = false;    // no image could be kept for this frame
  std::string dropReason;
  std::string note;        // e.g. why video fell back to PNG
  std::string videoInfo;   // JSON, on the first frame of a video file (encoder used, ...)
};

struct VideoSettings {
  bool enabled = false;
  std::wstring dir;            // absolute path of <session>\video
  int fps = 30;
  bool hevc = true;            // preferred codec; falls back to H.264 if HEVC is unavailable
  double bitsPerPixel = 0.2;   // average bitrate = width * height * fps * bitsPerPixel
  int bitrateMbps = 0;         // > 0 overrides bitsPerPixel
  bool qualityMode = false;    // constant-quality rate control (lossless preset)
  std::string quality = "high";
};

using FrameCallback = std::function<void(CapturedFrame&&)>;
using FailCallback = std::function<void(const CaptureRequest&, const char* reason, int monitor)>;

class OutputDuplicator;

// One DXGI Desktop Duplication per monitor, each on its own thread.
class CaptureManager {
 public:
  CaptureManager();
  ~CaptureManager();
  // Captures one monitor: display number `displayNumber` (1-based) if > 0,
  // otherwise `preferred`, otherwise the primary monitor.
  bool Start(FrameCallback onFrame, FailCallback onFail, int graceMs, int displayNumber,
             HMONITOR preferred, std::string* err);
  const std::vector<MonitorInfo>& AllDisplays() const { return all_; }
  void SetVideo(const VideoSettings& v);
  void Submit(HMONITOR mon, CaptureRequest req);
  void EndSegment(int segmentId);  // finalize that segment's video files
  bool Drain(int timeoutMs);       // wait until every pending request is served
  void Stop();                     // also finalizes all open videos
  const std::vector<MonitorInfo>& Monitors() const { return monitors_; }
  void SetSynthetic(bool on) { synthetic_ = on; }  // test-only frame source

 private:
  bool synthetic_ = false;
  FrameCallback onFrame_;
  FailCallback onFail_;
  std::vector<std::unique_ptr<OutputDuplicator>> dups_;
  std::vector<MonitorInfo> monitors_;  // captured (one)
  std::vector<MonitorInfo> all_;       // every display, for session.json
};

}  // namespace sc
