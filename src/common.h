#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace sc {

struct Config {
  // --- screen video (always recorded while the session runs, without cursor) ---
  int videoFps = 30;
  std::string videoQuality = "high";  // standard (H.264) | high (HEVC) | lossless (HEVC quality mode)
  std::string videoCodecForce;        // empty = by quality; "h264" / "hevc" to force
  int videoBitrateMbps = 0;           // 0 = by quality preset
  int chunkSeconds = 300;             // start a new MP4 file this often (limits loss on a crash)
  int recordMonitor = 0;              // 0 = monitor of the foreground window at start, N = Nth display
  // --- lossless snapshots at clicks ---
  bool snapshots = true;    // PNG at left/right/middle button down and up
  int downDelayMs = 0;      // delay before the snapshot for a button-down
  int upDelayMs = 100;      // delay before the snapshot for a button-up
  int freshGraceMs = 50;    // after the delay, wait at most this long for a newer desktop image
  int encoderThreads = 0;   // PNG encoder threads, 0 = auto
  int maxEncodeQueueMB = 2048;  // PNG images waiting for disk; beyond this they are dropped
  // --- metadata for post-production ---
  bool recordMoves = true;       // log every mouse move (needed to redraw the cursor path)
  bool uiaElements = true;       // look up the UI element under each click (name, type, rect)
  bool keyboardActivity = false; // log when keys are pressed (never which key) + focused element
  std::wstring outputDir;        // empty = <exe dir>\captures
  bool audioSystem = true;          // the 录音 button records the computer's sound (loopback)
  bool audioMic = true;             // ... and the microphone
  std::wstring audioSystemDevice;   // part of a playback device name, empty = default device
  std::wstring audioMicDevice;      // part of a recording device name, empty = default device
};

// Reads kairocap.ini next to the exe (creates it with defaults if missing).
Config LoadConfig();
std::string ConfigToJson(const Config& c);

// High resolution clock (QueryPerformanceCounter).
int64_t QpcNow();
int64_t QpcFreq();
int64_t QpcToUs(int64_t ticks);
int64_t MsToQpc(int64_t ms);
void SleepUntilQpc(int64_t target);

std::wstring ExeDir();
std::wstring IniPath();  // kairocap.ini next to the exe (an older screencap.ini there is renamed to it)
std::string ToUtf8(const std::wstring& w);
std::wstring FromUtf8(const std::string& s);
std::string JsonQuote(const std::string& utf8);
std::string HexStr(uint64_t v);
std::string RectJson(const RECT& r);

// Minimal JSON object builder (one line per record, used for .jsonl files).
class JObj {
 public:
  JObj& Num(const char* k, int64_t v) {
    Key(k);
    s_ += std::to_string(v);
    return *this;
  }
  JObj& Bool(const char* k, bool v) {
    Key(k);
    s_ += v ? "true" : "false";
    return *this;
  }
  JObj& Str(const char* k, const std::string& utf8) {
    Key(k);
    s_ += JsonQuote(utf8);
    return *this;
  }
  JObj& Str(const char* k, const char* utf8) { return Str(k, std::string(utf8)); }
  JObj& Str(const char* k, const std::wstring& w) { return Str(k, ToUtf8(w)); }
  JObj& Raw(const char* k, const std::string& json) {
    Key(k);
    s_ += json;
    return *this;
  }
  std::string Done() const { return s_ + "}"; }

 private:
  void Key(const char* k) {
    if (!first_) s_ += ',';
    first_ = false;
    s_ += '"';
    s_ += k;
    s_ += "\":";
  }
  std::string s_ = "{";
  bool first_ = true;
};

}  // namespace sc
