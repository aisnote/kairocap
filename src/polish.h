#pragma once
#include "common.h"

#include <functional>

namespace sc {

// How a recording is turned into a finished video ([polish] in screencap.ini).
struct PolishOptions {
  bool autoZoom = true;
  double zoom = 2.0;            // zoom level on clicks (2.0 = lossless for a 4K source at 1080p)
  std::string idleMode = "auto";  // auto (cut if the screen is still, else speed up) | speed | cut | off
  double idleMinSeconds = 2.0;  // no mouse, keyboard or sound for this long = idle
  double idleSpeed = 4.0;       // speed of idle parts that are not cut (more for long ones, max 10)
  bool trimEnds = true;         // drop mouse-only lead-in and tail (e.g. moving to the 结束 button)
  int outputWidth = 1920;       // output width (height follows the source aspect), never upscaled
  double cursorScale = 1.0;
  double cursorSmoothMs = 40;   // smooths hand jitter without adding lag (0 = raw path)
  bool clickRipple = true;
  bool render = true;           // run KairoFrame after writing the project
  std::string quality = "standard";  // KairoFrame render quality: draft | standard | high
  std::wstring kairoframe;      // path to kairoframe.exe; empty = PATH, then %LOCALAPPDATA%\KairoFrame\bin
};

PolishOptions LoadPolishOptions();  // reads / completes the [polish] section of screencap.ini

struct PolishResult {
  bool ok = false;
  bool rendered = false;
  std::wstring project;      // index.html
  std::wstring video;        // the rendered MP4
  double sourceSeconds = 0;  // recorded
  double outputSeconds = 0;  // after cutting idle parts
  double renderSeconds = 0;
  int zoomShots = 0, cuts = 0, speedUps = 0;
  std::string error;         // empty when ok
};

// Writes <session>\index.html (a KairoFrame project using the session's
// files in place) and renders it to <session>\polished.mp4.
PolishResult Polish(const std::wstring& sessionDir, const PolishOptions& opt,
                    const std::function<void(const std::wstring&)>& progress);

// Newest session_* folder in dir, or empty.
std::wstring LatestSession(const std::wstring& dir);

}  // namespace sc
