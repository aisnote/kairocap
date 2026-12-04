// KairoCap - cursor-less screen recording with interaction data, and the
// "成片" step that turns a recording into a polished video with KairoFrame.
#include "mcp.h"
#include "polish.h"
#include "recorder.h"

#include <shellapi.h>
#include <shellscalingapi.h>
#include <timeapi.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

constexpr UINT WM_APP_STOPPED = WM_APP + 1;
constexpr UINT WM_APP_POLISHED = WM_APP + 2;
constexpr UINT WM_APP_MCP = WM_APP + 3;      // lParam: a std::function<void()>* to run here (sent, so the caller waits)
constexpr UINT WM_APP_MCP_END = WM_APP + 4;  // the MCP client is gone: save what is recording, then quit
constexpr UINT_PTR kTimer = 1;
enum : int { IDC_START = 101, IDC_PAUSE, IDC_STOP, IDC_AUDIO, IDC_POLISH, IDC_OPEN, IDC_STATUS };
constexpr int kButtons = 6;

// The "成片" job (one at a time, on its own thread).
std::thread g_polishThread;
std::mutex g_polishM;
std::wstring g_polishText;  // shown in the status line
bool g_polishing = false;

sc::Recorder* g_rec = nullptr;
HWND g_btn[kButtons] = {};
HWND g_status = nullptr;
HFONT g_font = nullptr;
bool g_closing = false;
bool g_mcp = false;  // started as an MCP server: the panel shows only while recording or polishing

int Scale(int v, UINT dpi) { return MulDiv(v, static_cast<int>(dpi), 96); }

struct Metrics {
  int pad, bw, bh, sh;
};
Metrics MetricsFor(UINT dpi) { return {Scale(6, dpi), Scale(72, dpi), Scale(30, dpi), Scale(38, dpi)}; }

SIZE ClientSizeFor(UINT dpi) {
  const Metrics m = MetricsFor(dpi);
  return {m.pad + kButtons * (m.bw + m.pad), m.pad + m.bh + m.pad + m.sh + m.pad};
}

void Layout(UINT dpi) {
  const Metrics m = MetricsFor(dpi);
  HFONT old = g_font;
  g_font = CreateFontW(-Scale(13, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH, L"Microsoft YaHei UI");
  for (int i = 0; i < kButtons; ++i) {
    SetWindowPos(g_btn[i], nullptr, m.pad + i * (m.bw + m.pad), m.pad, m.bw, m.bh,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    SendMessageW(g_btn[i], WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
  }
  SetWindowPos(g_status, nullptr, m.pad, m.pad * 2 + m.bh, kButtons * m.bw + (kButtons - 1) * m.pad,
               m.sh, SWP_NOZORDER | SWP_NOACTIVATE);
  SendMessageW(g_status, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
  if (old) DeleteObject(old);
}

void SetTextIfChanged(HWND h, const std::wstring& text) {
  wchar_t cur[1024];
  GetWindowTextW(h, cur, ARRAYSIZE(cur));
  if (text != cur) SetWindowTextW(h, text.c_str());
}

std::wstring LeafName(const std::wstring& p) {
  size_t s = p.find_last_of(L"\\/");
  return s == std::wstring::npos ? p : p.substr(s + 1);
}

std::wstring Clock(double seconds) {
  const int t = static_cast<int>(seconds);
  wchar_t b[32];
  if (t >= 3600) swprintf_s(b, L"%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);
  else swprintf_s(b, L"%02d:%02d", t / 60, t % 60);
  return b;
}

void Refresh() {
  const sc::RecStats s = g_rec->Stats();
  using sc::RecState;
  const bool live = s.state == RecState::Running || s.state == RecState::Paused;
  bool polishing;
  std::wstring polishText;
  {
    std::lock_guard<std::mutex> l(g_polishM);
    polishing = g_polishing;
    polishText = g_polishText;
  }
  EnableWindow(g_btn[0], s.state == RecState::Idle && !polishing);
  EnableWindow(g_btn[1], live);
  EnableWindow(g_btn[2], live);
  EnableWindow(g_btn[3], s.state != RecState::Stopping);
  EnableWindow(g_btn[4], s.state == RecState::Idle && !s.sessionDir.empty() && !polishing);
  SetTextIfChanged(g_btn[1], s.state == RecState::Paused ? L"继续" : L"暂停");
  SetTextIfChanged(g_btn[3], s.audioOn ? L"录音: 开" : L"录音: 关");

  std::wstring line1, line2;
  wchar_t b[256];
  switch (s.state) {
    case RecState::Idle:
      if (s.sessionDir.empty()) {
        line1 = L"就绪 — 点「开始」录屏（画面不含鼠标，鼠标单独记录）";
      } else {
        swprintf_s(b, L"已保存 %s 视频，%llu 个点击快照", Clock(s.recordedSeconds).c_str(),
                   static_cast<unsigned long long>(s.snapshots));
        line1 = b;
        line2 = polishText.empty() ? L"→ " + LeafName(s.sessionDir) + L"   点「成片」生成剪辑后的视频" : polishText;
      }
      break;
    case RecState::Running:
    case RecState::Paused:
      swprintf_s(b, L"%s %s  %s  快照 %llu", s.state == RecState::Running ? L"● 录制中" : L"Ⅱ 已暂停",
                 Clock(s.recordedSeconds).c_str(), s.monitor.c_str(),
                 static_cast<unsigned long long>(s.snapshots));
      line1 = b;
      if (s.encodePending > 2) {
        swprintf_s(b, L"  待写 %zu", s.encodePending);
        line1 += b;
      }
      if (s.droppedFrames) {
        swprintf_s(b, L"  丢帧 %llu", static_cast<unsigned long long>(s.droppedFrames));
        line1 += b;
      }
      line2 = s.audioActive ? L"录音 " + s.audioStatus : (s.audioOn ? L"录音: 开" : L"录音: 关");
      break;
    case RecState::Stopping:
      swprintf_s(b, L"保存中…  待写 %zu", s.encodePending);
      line1 = b;
      break;
  }
  if (!s.lastError.empty() && s.state != RecState::Idle) line2 += L"  ⚠ " + s.lastError;
  SetTextIfChanged(g_status, line2.empty() ? line1 : line1 + L"\n" + line2);
  if (g_mcp) {  // the person always sees when an agent records (the panel is never in the picture)
    HWND panel = GetParent(g_status);
    const bool want = s.state != RecState::Idle || polishing;
    if (want != (IsWindowVisible(panel) != FALSE)) ShowWindow(panel, want ? SW_SHOWNOACTIVATE : SW_HIDE);
  }
}

void OpenFolder() {
  sc::RecStats s = g_rec->Stats();
  std::wstring dir = s.sessionDir.empty() ? g_rec->config().outputDir : s.sessionDir;
  CreateDirectoryW(dir.c_str(), nullptr);
  ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void StartPolish(HWND hwnd, const std::wstring& session) {
  {
    std::lock_guard<std::mutex> l(g_polishM);
    if (g_polishing || session.empty()) return;
    g_polishing = true;
    g_polishText = L"成片：准备中…";
  }
  if (g_polishThread.joinable()) g_polishThread.join();
  g_polishThread = std::thread([hwnd, session] {
    sc::PolishResult r = sc::Polish(session, sc::LoadPolishOptions(), [](const std::wstring& step) {
      std::lock_guard<std::mutex> l(g_polishM);
      g_polishText = L"成片：" + step;
    });
    std::wstring text;
    wchar_t b[256];
    if (r.ok && r.rendered) {
      swprintf_s(b, L"成片完成 → polished.mp4（%d:%02d，原 %d:%02d，放大 %d 处，渲染 %.0f 秒）",
                 static_cast<int>(r.outputSeconds) / 60, static_cast<int>(r.outputSeconds) % 60,
                 static_cast<int>(r.sourceSeconds) / 60, static_cast<int>(r.sourceSeconds) % 60, r.zoomShots,
                 r.renderSeconds);
      text = b;
    } else if (!r.project.empty() && r.error.find("not found") != std::string::npos) {
      text = L"已生成 index.html，但没找到 KairoFrame（请安装，或在 ini 的 [polish] 里设 KairoFramePath）";
    } else {
      text = L"成片失败：" + sc::FromUtf8(r.error);
    }
    {
      std::lock_guard<std::mutex> l(g_polishM);
      g_polishText = text;
      g_polishing = false;
    }
    PostMessageW(hwnd, WM_APP_POLISHED, 0, 0);
  });
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE: {
      const wchar_t* labels[kButtons] = {L"开始", L"暂停", L"结束", L"录音: 关", L"成片", L"目录"};
      for (int i = 0; i < kButtons; ++i)
        g_btn[i] = CreateWindowExW(0, L"BUTTON", labels[i], WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                   0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_START + i)),
                                   nullptr, nullptr);
      g_status = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                                 0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_STATUS)),
                                 nullptr, nullptr);
      Layout(GetDpiForWindow(hwnd));
      SetTimer(hwnd, kTimer, 200, nullptr);
      return 0;
    }
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;  // never steal focus from the program being recorded
    case WM_COMMAND: {
      const sc::RecStats s = g_rec->Stats();
      switch (LOWORD(wp)) {
        case IDC_START: {
          std::wstring err;
          if (!g_rec->Start(&err)) MessageBoxW(hwnd, err.c_str(), L"KairoCap", MB_ICONERROR | MB_TOPMOST);
          break;
        }
        case IDC_PAUSE:
          if (s.state == sc::RecState::Running) g_rec->Pause();
          else if (s.state == sc::RecState::Paused) g_rec->Resume();
          break;
        case IDC_STOP: g_rec->StopAsync(hwnd, WM_APP_STOPPED); break;
        case IDC_AUDIO: g_rec->SetAudio(!s.audioOn); break;
        case IDC_POLISH: StartPolish(hwnd, s.sessionDir); break;
        case IDC_OPEN: OpenFolder(); break;
      }
      Refresh();
      return 0;
    }
    case WM_TIMER:
      Refresh();
      return 0;
    case WM_APP_STOPPED:
      {
        std::lock_guard<std::mutex> l(g_polishM);
        g_polishText.clear();
      }
      Refresh();
      if (g_closing) DestroyWindow(hwnd);
      return 0;
    case WM_APP_POLISHED:
      if (g_polishThread.joinable()) g_polishThread.join();
      Refresh();
      return 0;
    case WM_APP_MCP:
      (*reinterpret_cast<const std::function<void()>*>(lp))();
      Refresh();
      return 0;
    case WM_APP_MCP_END: {
      g_closing = true;
      const sc::RecState st = g_rec->Stats().state;
      if (st == sc::RecState::Idle) DestroyWindow(hwnd);
      else if (st != sc::RecState::Stopping) g_rec->StopAsync(hwnd, WM_APP_STOPPED);
      return 0;
    }
    case WM_DPICHANGED: {
      const RECT* r = reinterpret_cast<const RECT*>(lp);
      SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
      Layout(HIWORD(wp));
      return 0;
    }
    case WM_CLOSE: {
      const sc::RecState st = g_rec->Stats().state;
      if (g_mcp) {  // the server stays for its client: closing the panel only stops a recording
        if (st == sc::RecState::Running || st == sc::RecState::Paused) g_rec->StopAsync(hwnd, WM_APP_STOPPED);
        else if (st == sc::RecState::Idle) ShowWindow(hwnd, SW_HIDE);
        return 0;
      }
      if (st == sc::RecState::Idle) {
        DestroyWindow(hwnd);
      } else {
        g_closing = true;  // save first, then close
        if (st != sc::RecState::Stopping) g_rec->StopAsync(hwnd, WM_APP_STOPPED);
      }
      return 0;
    }
    case WM_DESTROY:
      KillTimer(hwnd, kTimer);
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

// Headless check of the whole pipeline: synthetic mouse events go through the
// normal event path (no real input is generated), frames are captured, encoded
// and logged. Writes selftest.txt into the session folder's parent.
uint64_t DirBytes(const std::wstring& dir, const wchar_t* pattern, int* count) {
  uint64_t total = 0;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    total += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
    if (count) ++*count;
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return total;
}

// Describes every WAV in dir: format, duration and peak level.
std::wstring DescribeWavs(const std::wstring& dir) {
  std::wstring out;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((dir + L"\\*.wav").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return L"  (no wav files)\r\n";
  do {
    FILE* f = nullptr;
    if (_wfopen_s(&f, (dir + L"\\" + fd.cFileName).c_str(), L"rb") != 0 || !f) continue;
    std::vector<uint8_t> d;
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) d.insert(d.end(), buf, buf + n);
    fclose(f);
    uint32_t rate = 0, dataLen = 0;
    uint16_t ch = 0;
    size_t dataOff = 0;
    for (size_t p = 12; p + 8 <= d.size();) {  // walk RIFF chunks
      uint32_t len;
      memcpy(&len, &d[p + 4], 4);
      if (!memcmp(&d[p], "fmt ", 4) && p + 16 <= d.size()) {
        memcpy(&ch, &d[p + 10], 2);
        memcpy(&rate, &d[p + 12], 4);
      } else if (!memcmp(&d[p], "data", 4)) {
        dataOff = p + 8;
        dataLen = len;
        break;
      }
      p += 8 + len + (len & 1);
    }
    int peak = 0;
    const size_t samples = dataOff ? std::min<size_t>(dataLen, d.size() - dataOff) / 2 : 0;
    const int16_t* s = dataOff ? reinterpret_cast<const int16_t*>(&d[dataOff]) : nullptr;
    for (size_t i = 0; i < samples; ++i) peak = std::max(peak, std::abs(static_cast<int>(s[i])));
    wchar_t line[512];
    swprintf_s(line, L"  %s: %u Hz, %u ch, %.2f s, peak %.1f%%\r\n", fd.cFileName, rate, ch,
               rate && ch ? static_cast<double>(dataLen) / (2.0 * ch * rate) : 0.0, peak * 100.0 / 32767);
    out += line;
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return out;
}

struct SelfTestOptions {
  std::wstring dir;
  bool synthetic = false;
  bool audio = false;
  bool keys = false;
  int seconds = 6;
  int chunkSeconds = 0;  // 0 = from ini
  std::wstring quality;  // empty = from ini
};

// Counts lines of events.jsonl per "type" we care about, and keeps the first
// video_start record (encoder name, hardware flag, ...).
std::wstring EventSummary(const std::wstring& path, std::string* videoStart) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return L"  (no events.jsonl)\r\n";
  const char* const types[] = {"down",     "up",         "wheel",       "move",           "cursor",
                               "element",  "key_down",   "focus",       "record_start",   "video_chunk",
                               "video_start", "video_fallback", "capture_failed", "audio_start", "audio_error"};
  int counts[ARRAYSIZE(types)] = {};
  char line[65536];
  while (fgets(line, sizeof(line), f)) {
    for (size_t i = 0; i < ARRAYSIZE(types); ++i) {
      char key[64];
      snprintf(key, sizeof(key), "\"type\":\"%s\"", types[i]);
      if (strstr(line, key)) {
        ++counts[i];
        if (!strcmp(types[i], "video_start") && videoStart->empty()) *videoStart = line;
      }
    }
  }
  fclose(f);
  std::wstring out = L"  ";
  for (size_t i = 0; i < ARRAYSIZE(types); ++i) {
    wchar_t b[64];
    swprintf_s(b, L"%S=%d ", types[i], counts[i]);
    out += b;
  }
  return out + L"\r\n";
}

int RunSelfTest(const SelfTestOptions& opt) {
  sc::Config cfg = sc::LoadConfig();
  if (!opt.dir.empty()) cfg.outputDir = opt.dir;
  if (!opt.quality.empty()) cfg.videoQuality = sc::ToUtf8(opt.quality);
  if (opt.keys) cfg.keyboardActivity = true;
  sc::Recorder rec(cfg);
  if (opt.synthetic) rec.UseSyntheticCapture();
  if (opt.chunkSeconds > 0) rec.SetChunkSeconds(opt.chunkSeconds);
  rec.Init(nullptr, false);
  if (opt.audio) rec.SetAudio(true);  // armed before Start, like pressing 录音 first
  std::wstring err, report;
  int rc = 0;
  const int64_t t0 = sc::QpcNow();
  if (!rec.Start(&err)) {
    report = L"START FAILED: " + err + L"\r\n";
    rc = 2;
  } else {
    POINT p = {640, 360};
    auto click = [&](UINT down, UINT up) {
      rec.InjectRaw(down, p, 0);
      Sleep(60);
      rec.InjectRaw(up, p, 0);
      Sleep(300);
    };
    click(WM_LBUTTONDOWN, WM_LBUTTONUP);
    click(WM_RBUTTONDOWN, WM_RBUTTONUP);
    click(WM_MBUTTONDOWN, WM_MBUTTONUP);
    for (int i = 0; i < 4; ++i) {
      rec.InjectRaw(WM_MOUSEWHEEL, p, static_cast<DWORD>(static_cast<WORD>(-WHEEL_DELTA)) << 16);
      Sleep(100);
    }
    for (int i = 0; i < 10; ++i) {  // mouse path
      POINT q = {p.x + i * 20, p.y + i * 5};
      rec.InjectRaw(WM_MOUSEMOVE, q, 0);
      Sleep(16);
    }
    if (opt.keys)
      for (int i = 0; i < 5; ++i) {
        rec.InjectRaw(WM_KEYDOWN, p, 'A' + i);
        Sleep(40);
        rec.InjectRaw(WM_KEYUP, p, 'A' + i);
        Sleep(40);
      }
    // Pause / resume once: must produce a second video file.
    Sleep(500);
    rec.Pause();
    Sleep(400);
    rec.Resume();
    while (sc::QpcToUs(sc::QpcNow() - t0) < opt.seconds * 1000000LL) Sleep(20);
    const int64_t tStop = sc::QpcNow();
    rec.StopBlocking();
    const sc::RecStats s = rec.Stats();
    int mp4Count = 0, pngCount = 0;
    const uint64_t mp4Bytes = DirBytes(s.sessionDir + L"\\video", L"*.mp4", &mp4Count);
    const uint64_t pngBytes = DirBytes(s.sessionDir + L"\\clicks", L"*.png", &pngCount);
    std::string videoStart;
    const std::wstring events = EventSummary(s.sessionDir + L"\\events.jsonl", &videoStart);
    const double expected = (opt.seconds - 0.4) * cfg.videoFps;  // minus the pause
    wchar_t b[2048];
    swprintf_s(b,
               L"session: %s\r\nquality: %S\r\n"
               L"video: %llu frames (expected ~%.0f), %.1f s, %d mp4 files, %.1f MB -> %.1f MB/min\r\n"
               L"dropped: %llu   fallback png frames: %llu\r\n"
               L"snapshots: %llu records, %d png files (%.1f MB)\r\n"
               L"capture failures: %llu   encode failures: %llu   stop+flush ms: %lld\r\n",
               s.sessionDir.c_str(), cfg.videoQuality.c_str(), static_cast<unsigned long long>(s.videoFrames),
               expected, s.recordedSeconds, mp4Count, mp4Bytes / 1048576.0,
               s.recordedSeconds > 0 ? mp4Bytes / 1048576.0 / s.recordedSeconds * 60 : 0.0,
               static_cast<unsigned long long>(s.droppedFrames), static_cast<unsigned long long>(s.fallbackFrames),
               static_cast<unsigned long long>(s.snapshots), pngCount, pngBytes / 1048576.0,
               static_cast<unsigned long long>(s.captureFailures),
               static_cast<unsigned long long>(s.encodeFailures),
               static_cast<long long>(sc::QpcToUs(sc::QpcNow() - tStop) / 1000));
    report = b;
    report += L"events:\r\n" + events;
    if (!videoStart.empty()) report += L"first video_start: " + sc::FromUtf8(videoStart);
    if (opt.audio) report += L"audio:\r\n" + DescribeWavs(s.sessionDir + L"\\audio");
    if (s.videoFrames < expected * 0.9 || s.captureFailures || s.encodeFailures || s.droppedFrames ||
        s.fallbackFrames || mp4Count < 2)
      rc = 1;
  }
  rec.Shutdown();
  std::wstring path = cfg.outputDir + L"\\selftest.txt";
  CreateDirectoryW(cfg.outputDir.c_str(), nullptr);
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
    std::string u = sc::ToUtf8(report);
    fwrite(u.data(), 1, u.size(), f);
    fclose(f);
  }
  return rc;
}

// The control panel: top-right corner of the primary display, never activated,
// kept out of every capture. Not shown yet.
HWND CreatePanel(HINSTANCE inst) {
  WNDCLASSEXW wc = {sizeof(wc)};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
  wc.lpszClassName = L"KairoCapPanel";
  wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  RegisterClassExW(&wc);

  // Size for the primary monitor's DPI, top-right corner of its work area.
  POINT origin = {0, 0};
  HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
  UINT dpi = 96, dpiY = 96;
  GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpi, &dpiY);
  const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
  const DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
  SIZE cs = ClientSizeFor(dpi);
  RECT rc = {0, 0, cs.cx, cs.cy};
  AdjustWindowRectExForDpi(&rc, style, FALSE, exStyle, dpi);
  MONITORINFO mi = {sizeof(mi)};
  GetMonitorInfoW(mon, &mi);
  const int w = rc.right - rc.left, h = rc.bottom - rc.top;
  const int x = mi.rcWork.right - w - Scale(16, dpi), y = mi.rcWork.top + Scale(16, dpi);
  HWND hwnd = CreateWindowExW(exStyle, wc.lpszClassName, L"KairoCap 录屏", style, x, y, w, h,
                              nullptr, nullptr, inst, nullptr);
  // Keep the control panel itself out of every capture (Win10 2004+).
  if (hwnd) SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
  return hwnd;
}

// kairocap.exe mcp [--synthetic]: the tools for agents over stdio. The panel
// and the recorder are the window program's own; the panel shows only while a
// recording or a polish runs. One recorder on the machine: when another
// KairoCap already has it, only the screenshot and session tools work here.
int RunMcp(HINSTANCE inst, bool synthetic) {
  g_mcp = true;
  CreateMutexW(nullptr, TRUE, L"Local\\KairoCapSingleInstance");
  const bool owner = GetLastError() != ERROR_ALREADY_EXISTS;
  sc::Recorder rec(sc::LoadConfig());
  if (synthetic) rec.UseSyntheticCapture();
  g_rec = &rec;
  HWND hwnd = CreatePanel(inst);
  if (!hwnd) return 1;
  bool hooked = false;
  sc::McpHost host;
  host.rec = owner ? &rec : nullptr;
  host.panel = hwnd;
  host.stoppedMsg = WM_APP_STOPPED;
  host.prepare = [&] {  // on the window's thread, like the window program's start-up
    if (!hooked) hooked = rec.Init(hwnd, true);
    return hooked;
  };
  host.onUi = [hwnd](const std::function<void()>& f) {
    SendMessageW(hwnd, WM_APP_MCP, 0, reinterpret_cast<LPARAM>(&f));
  };
  host.beginPolish = [] {
    std::lock_guard<std::mutex> l(g_polishM);
    if (g_polishing) return false;
    g_polishing = true;
    g_polishText = L"成片：准备中…";
    return true;
  };
  host.polishStatus = [](const std::wstring& text) {
    std::lock_guard<std::mutex> l(g_polishM);
    g_polishText = text;
  };
  host.endPolish = [hwnd](const std::wstring& text) {
    {
      std::lock_guard<std::mutex> l(g_polishM);
      g_polishText = text;
      g_polishing = false;
    }
    PostMessageW(hwnd, WM_APP_POLISHED, 0, 0);
  };
  host.stopped = [hwnd] { PostMessageW(hwnd, WM_APP_MCP_END, 0, 0); };
  std::thread server([&host] { sc::McpServe(host); });

  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) {
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  server.join();  // it ended first (stdin closed), so this returns at once
  rec.Shutdown();
  g_rec = nullptr;
  if (g_polishThread.joinable()) g_polishThread.detach();
  return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
  // Physical pixel coordinates everywhere: hook, cursor and DXGI all agree.
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  timeBeginPeriod(1);

  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  // kairocap.exe --selftest [outDir] [--synthetic] [--seconds N] [--chunk S]
  //                          [--quality standard|high|lossless] [--audio] [--keys]
  if (argc >= 2 && wcscmp(argv[1], L"--selftest") == 0) {
    SelfTestOptions opt;
    for (int i = 2; i < argc; ++i) {
      if (wcscmp(argv[i], L"--synthetic") == 0) opt.synthetic = true;
      else if (wcscmp(argv[i], L"--audio") == 0) opt.audio = true;
      else if (wcscmp(argv[i], L"--keys") == 0) opt.keys = true;
      else if (wcscmp(argv[i], L"--seconds") == 0 && i + 1 < argc) opt.seconds = _wtoi(argv[++i]);
      else if (wcscmp(argv[i], L"--chunk") == 0 && i + 1 < argc) opt.chunkSeconds = _wtoi(argv[++i]);
      else if (wcscmp(argv[i], L"--quality") == 0 && i + 1 < argc) opt.quality = argv[++i];
      else opt.dir = argv[i];
    }
    if (opt.seconds < 4) opt.seconds = 4;
    int rc = RunSelfTest(opt);
    LocalFree(argv);
    timeEndPeriod(1);
    return rc;
  }
  // kairocap.exe polish [sessionDir] [--zoom Z | --no-zoom] [--idle auto|speed|cut|off]
  //   [--idle-min S] [--idle-speed X] [--no-trim] [--width W] [--cursor-scale X]
  //   [--smooth MS] [--no-ripple] [--quality draft|standard|high] [--no-render]
  if (argc >= 2 && wcscmp(argv[1], L"polish") == 0) {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
      FILE* f = nullptr;
      freopen_s(&f, "CONOUT$", "w", stdout);
    }
    sc::PolishOptions o = sc::LoadPolishOptions();
    std::wstring dir;
    for (int i = 2; i < argc; ++i) {
      const std::wstring a = argv[i];
      const bool hasNext = i + 1 < argc;
      if (a == L"--no-zoom") o.autoZoom = false;
      else if (a == L"--zoom" && hasNext) o.zoom = std::clamp(_wtof(argv[++i]), 1.0, 4.0);
      else if (a == L"--idle" && hasNext) o.idleMode = sc::ToUtf8(argv[++i]);
      else if (a == L"--idle-min" && hasNext) o.idleMinSeconds = std::max(0.5, _wtof(argv[++i]));
      else if (a == L"--idle-speed" && hasNext) o.idleSpeed = std::clamp(_wtof(argv[++i]), 1.0, 10.0);
      else if (a == L"--no-trim") o.trimEnds = false;
      else if (a == L"--width" && hasNext) o.outputWidth = std::max(320, _wtoi(argv[++i]));
      else if (a == L"--cursor-scale" && hasNext) o.cursorScale = std::clamp(_wtof(argv[++i]), 0.25, 4.0);
      else if (a == L"--smooth" && hasNext) o.cursorSmoothMs = std::clamp(_wtof(argv[++i]), 0.0, 500.0);
      else if (a == L"--no-ripple") o.clickRipple = false;
      else if (a == L"--quality" && hasNext) o.quality = sc::ToUtf8(argv[++i]);
      else if (a == L"--no-render") o.render = false;
      else dir = a;
    }
    LocalFree(argv);
    if (dir.empty()) dir = sc::LatestSession(sc::LoadConfig().outputDir);
    if (dir.empty()) {
      printf("no session folder given and none found\n");
      return 2;
    }
    printf("polishing %s\n", sc::ToUtf8(dir).c_str());
    sc::PolishResult r = sc::Polish(dir, o, nullptr);
    printf("source %.1f s -> output %.1f s, %d cut(s), %d speed-up(s), %d zoom shot(s)\n", r.sourceSeconds,
           r.outputSeconds, r.cuts, r.speedUps, r.zoomShots);
    if (!r.project.empty()) printf("project: %s\n", sc::ToUtf8(r.project).c_str());
    if (r.rendered) printf("video:   %s (rendered in %.1f s)\n", sc::ToUtf8(r.video).c_str(), r.renderSeconds);
    if (!r.ok) printf("error: %s\n", r.error.c_str());
    fflush(stdout);
    return r.ok ? 0 : 1;
  }
  // kairocap.exe mcp [--synthetic]: an MCP server over stdio (see mcp.h)
  if (argc >= 2 && wcscmp(argv[1], L"mcp") == 0) {
    const bool synthetic = argc >= 3 && wcscmp(argv[2], L"--synthetic") == 0;
    LocalFree(argv);
    const int rc = RunMcp(inst, synthetic);
    timeEndPeriod(1);
    return rc;
  }
  LocalFree(argv);

  CreateMutexW(nullptr, TRUE, L"Local\\KairoCapSingleInstance");
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    MessageBoxW(nullptr, L"KairoCap 已在运行。", L"KairoCap", MB_ICONINFORMATION | MB_TOPMOST);
    return 0;
  }

  sc::Recorder rec(sc::LoadConfig());
  g_rec = &rec;
  HWND hwnd = CreatePanel(inst);
  if (!hwnd) return 1;
  if (!rec.Init(hwnd, true)) {
    MessageBoxW(hwnd, L"无法安装全局鼠标钩子。", L"KairoCap", MB_ICONERROR | MB_TOPMOST);
    return 1;
  }
  ShowWindow(hwnd, SW_SHOWNOACTIVATE);
  Refresh();

  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) {
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  rec.Shutdown();
  g_rec = nullptr;
  // A render still running keeps going in its own KairoFrame process.
  if (g_polishThread.joinable()) g_polishThread.detach();
  timeEndPeriod(1);
  return 0;
}
