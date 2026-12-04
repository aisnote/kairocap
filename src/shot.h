#pragma once
#include "common.h"

namespace sc {

// Still screenshots for the MCP tools: a whole display, one window, or a
// rectangle of the desktop, scaled down and encoded in memory.

struct MonitorDesc {
  int index = 0;  // from 1, in the order Windows lists them (the recorder's RecordMonitor=N)
  RECT rect{};    // desktop coordinates, physical pixels
  bool primary = false;
  UINT dpi = 96;
  std::wstring device;  // e.g. \\.\DISPLAY1
};
std::vector<MonitorDesc> ListMonitors();
int MonitorIndexAt(POINT p);  // 0 when outside every display

struct WindowDesc {
  HWND hwnd = nullptr;
  std::wstring title, className, process;
  DWORD pid = 0;
  RECT rect{};  // visible frame (without the invisible resize borders)
  bool minimized = false;
  bool foreground = false;
  int monitor = 0;
};
// Visible top-level windows with a title, front to back. Our own windows are left out.
std::vector<WindowDesc> ListWindows();

struct ShotRequest {
  int monitor = 0;         // 0 = the display of the foreground window
  HWND window = nullptr;   // a window instead of a display
  bool hasRegion = false;  // a desktop rectangle instead of a display
  RECT region{};
  bool cursor = false;     // draw the mouse pointer
  int maxSize = 1568;      // longest side of the image, 0 = as captured
  bool jpeg = false;
  int quality = 85;        // JPEG quality
};

struct Shot {
  int width = 0, height = 0;  // of the encoded image
  RECT source{};              // the desktop rectangle shown (physical pixels)
  double scale = 1;           // image pixels per desktop pixel (<= 1)
  bool blank = false;         // all black: the screen could not be read (locked, or a disconnected remote session)
  std::string how;            // "screen" or "window" (the window drawn by itself, also when covered)
  std::string mime;
  std::string bytes;
};

bool TakeShot(const ShotRequest& req, Shot* out, std::string* err);
std::string Base64(const std::string& bytes);

}  // namespace sc
