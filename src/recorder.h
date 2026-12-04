#pragma once
#include "audio.h"
#include "capture.h"
#include "common.h"
#include "encoder.h"
#include "session.h"
#include "uia.h"

#include <atomic>
#include <bitset>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <thread>

namespace sc {

enum class RecState { Idle, Running, Paused, Stopping };

struct RecStats {
  RecState state = RecState::Idle;
  uint64_t videoFrames = 0;         // frames written to MP4
  uint64_t droppedFrames = 0;       // video frames / snapshots dropped (encoder behind)
  uint64_t snapshots = 0;           // click snapshot records
  uint64_t snapshotFiles = 0;       // ... of which new PNG files (the rest are duplicates)
  uint64_t fallbackFrames = 0;      // video frames saved as PNG because no encoder worked
  uint64_t events = 0;
  uint64_t captureFailures = 0;
  uint64_t encodeFailures = 0;
  size_t encodePending = 0;
  double recordedSeconds = 0;       // video duration so far
  bool recording = false;           // video loop running
  bool audioOn = false;             // the "录音" switch
  bool audioActive = false;         // audio sources currently running
  std::wstring audioStatus;         // e.g. "系统✓ 麦✗"
  std::wstring monitor;             // recorded display, e.g. "显示器 1 3840x2160"
  std::wstring sessionDir;
  std::wstring lastError;
};

// Saves each distinct cursor shape once (PNG with alpha + hotspot) so the
// video renderer can redraw the real cursor.
class CursorRegistry {
 public:
  void Reset(Session* s, EncoderPool* enc) {
    ids_.clear();
    next_ = 0;
    s_ = s;
    enc_ = enc;
  }
  std::string IdFor(HCURSOR h);

 private:
  std::map<HCURSOR, std::string> ids_;
  int next_ = 0;
  Session* s_ = nullptr;
  EncoderPool* enc_ = nullptr;
};

// Records the screen as cursor-less video (hardware HEVC/H.264), plus
// lossless PNG snapshots at clicks, plus everything needed to polish the
// video afterwards: the full mouse path, buttons, wheel, cursor shapes, UI
// elements under clicks, optional keyboard activity, and audio.
class Recorder {
 public:
  explicit Recorder(const Config& cfg);
  ~Recorder();
  Recorder(const Recorder&) = delete;
  Recorder& operator=(const Recorder&) = delete;

  // ui: the control window (clicks on it are ignored). installHooks=false is
  // used by the self test, which feeds events through InjectRaw.
  bool Init(HWND ui, bool installHooks);
  bool Start(std::wstring* err);
  void Pause();
  void Resume();
  void StopAsync(HWND notify, UINT msg);  // posts msg to notify when saved
  void StopBlocking();
  void SetAudio(bool on);  // records computer sound + microphone while the session runs
  // Changes the settings of the next recording (the MCP tools' display, quality, keyboard switch).
  // Only while idle: false otherwise.
  bool Configure(const std::function<void(Config&)>& change);
  RecStats Stats();
  const Config& config() const { return cfg_; }
  void InjectRaw(UINT msg, POINT pt, DWORD mouseData);
  void UseSyntheticCapture() { capture_.SetSynthetic(true); }  // self test only
  void SetChunkSeconds(int s) { cfg_.chunkSeconds = s; }     // self test only
  void Shutdown();

 private:
  struct RawEvent {
    int64_t qpc;
    UINT msg;
    POINT pt;
    DWORD data;   // mouseData for mouse events, virtual key for keyboard (never logged)
    DWORD flags;
  };

  static LRESULT CALLBACK LowLevelMouseProc(int code, WPARAM wp, LPARAM lp);
  static LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wp, LPARAM lp);
  void HookLoop(std::promise<bool>* ready);
  void PushRaw(const RawEvent& e);
  void ProcLoop();
  void RecordLoop();

  // The following run with sessM_ held.
  void HandleEvent(const RawEvent& e);
  void HandleButton(const RawEvent& e, int button, bool down);
  void HandleWheel(const RawEvent& e, bool horizontal);
  void HandleKey(const RawEvent& e, bool down);
  void CheckCursor(int64_t qpc);
  void SubmitTick(int64_t due, int segment);
  JObj Ev(const char* type, int64_t qpc, int64_t* id = nullptr);
  WindowInfo QueryWindow(HWND root);
  void SyncAudio();  // start/stop audio to match (switch on && Running)

  // Called from other threads; they only write to the (thread-safe) logs.
  void LogAudio(const char* type, int64_t qpc, const std::string& json);
  void LogUia(const char* type, int64_t qpc, const std::string& json);
  void OnFrame(CapturedFrame&& f);
  void OnFail(const CaptureRequest& r, const char* why, int monitor);
  bool BeginStop();
  void CompleteStop();

  Config cfg_;
  HWND ui_ = nullptr;
  bool shutdown_ = false;
  bool mfStarted_ = false;

  std::atomic<RecState> state_{RecState::Idle};
  std::atomic<bool> quit_{false};
  std::atomic<bool> recording_{false};

  std::thread hookThread_;
  DWORD hookTid_ = 0;
  std::thread procThread_;
  std::thread recThread_;
  std::thread stopThread_;

  std::mutex rawM_;
  std::condition_variable rawCv_;
  std::deque<RawEvent> raw_;

  std::mutex recM_;
  std::condition_variable recCv_;

  // ---- guarded by sessM_ ----
  std::mutex sessM_;
  Session session_;
  CaptureManager capture_;
  CursorRegistry cursors_;
  MonitorInfo recMon_;  // the recorded display
  unsigned buttons_ = 0;
  bool skipUp_[5] = {};
  HWND downTarget_[5] = {};
  std::bitset<256> keysDown_;  // only to skip auto-repeat; key identity is never logged
  int64_t lastFocusQuery_ = 0;
  bool haveCursor_ = false;
  HCURSOR lastCursor_ = nullptr;
  std::string curCursor_ = "unknown";
  std::map<DWORD, std::wstring> procNames_;
  int segCounter_ = 0;
  // ---------------------------

  UiaInspector uia_;
  EncoderPool encoder_;
  uint64_t encodeFailBase_ = 0;

  // Snapshot de-duplication and video "changed" flag (capture/video threads).
  std::mutex frameM_;
  int64_t lastSnapPresent_ = 0;
  int64_t lastSnapIndex_ = -1;
  std::string lastSnapFile_;
  int64_t lastVideoPresent_ = -1;

  // Lock order: sessM_ before audioM_. Audio threads only write to the logs.
  std::mutex audioM_;
  std::vector<std::unique_ptr<AudioSource>> audio_;
  int audioSeg_ = 0;
  std::atomic<bool> audioOn_{false};

  std::atomic<int64_t> nextEventId_{0};
  std::atomic<uint64_t> videoFrames_{0};
  std::atomic<uint64_t> fallbackFrames_{0};
  std::atomic<uint64_t> droppedFrames_{0};
  std::atomic<uint64_t> snapCount_{0};
  std::atomic<uint64_t> snapFiles_{0};
  std::atomic<uint64_t> failCount_{0};
  std::atomic<uint64_t> droppedTicks_{0};

  std::mutex infoM_;
  std::wstring sessionDir_;
  std::wstring lastError_;
  std::wstring monitorDesc_;
};

}  // namespace sc
