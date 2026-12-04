#include "recorder.h"

#include <dwmapi.h>
#include <mfapi.h>

#include <algorithm>

namespace sc {
namespace {

Recorder* g_hookOwner = nullptr;

enum Button { kLeft = 0, kRight, kMiddle, kX1, kX2, kButtonCount };
const char* const kButtonNames[kButtonCount] = {"left", "right", "middle", "x1", "x2"};

std::string ButtonsJson(unsigned mask) {
  std::string s = "[";
  bool first = true;
  for (int i = 0; i < kButtonCount; ++i) {
    if (!(mask & (1u << i))) continue;
    if (!first) s += ',';
    first = false;
    s += '"';
    s += kButtonNames[i];
    s += '"';
  }
  return s + "]";
}

std::string PosJson(POINT p, const RECT* mon) {
  JObj o;
  o.Num("x", p.x).Num("y", p.y);
  if (mon) o.Num("mx", p.x - mon->left).Num("my", p.y - mon->top);
  return o.Done();
}

std::string WindowJson(const WindowInfo& w) {
  if (!w.valid) return "null";
  return JObj()
      .Str("hwnd", HexStr(reinterpret_cast<uintptr_t>(w.hwnd)))
      .Str("title", w.title)
      .Str("class", w.cls)
      .Num("pid", w.pid)
      .Str("process", w.process)
      .Raw("rect", RectJson(w.rect))
      .Done();
}

HWND RootAt(POINT pt) {
  HWND h = WindowFromPoint(pt);
  return h ? GetAncestor(h, GA_ROOT) : nullptr;
}

// Renders a cursor on black and on white to recover colour + alpha, which
// works for colour, alpha and monochrome cursors alike.
std::shared_ptr<Image> RenderCursor(HCURSOR h, int w, int hgt) {
  BITMAPINFO bi = {};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -hgt;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  HDC screen = GetDC(nullptr);
  HDC dc = CreateCompatibleDC(screen);
  ReleaseDC(nullptr, screen);
  void* pb = nullptr;
  void* pw = nullptr;
  HBITMAP bb = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &pb, nullptr, 0);
  HBITMAP bw = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &pw, nullptr, 0);
  std::shared_ptr<Image> img;
  if (bb && bw) {
    const size_t n = static_cast<size_t>(w) * hgt;
    memset(pb, 0x00, n * 4);
    memset(pw, 0xFF, n * 4);
    HGDIOBJ old = SelectObject(dc, bb);
    DrawIconEx(dc, 0, 0, h, w, hgt, 0, nullptr, DI_NORMAL);
    SelectObject(dc, bw);
    DrawIconEx(dc, 0, 0, h, w, hgt, 0, nullptr, DI_NORMAL);
    SelectObject(dc, old);
    GdiFlush();
    img = std::make_shared<Image>();
    img->width = w;
    img->height = hgt;
    img->stride = w * 4;
    img->keepAlpha = true;
    img->pixels.resize(n * 4);
    const uint8_t* B = static_cast<const uint8_t*>(pb);
    const uint8_t* W = static_cast<const uint8_t*>(pw);
    uint8_t* o = img->pixels.data();
    for (size_t i = 0; i < n; ++i, B += 4, W += 4, o += 4) {
      int diff = W[1] - B[1];
      if (diff < 0) {  // inverting (XOR) pixel, e.g. classic I-beam: draw it black
        o[0] = o[1] = o[2] = 0;
        o[3] = 255;
        continue;
      }
      int a = std::clamp(255 - diff, 0, 255);
      for (int c = 0; c < 3; ++c) o[c] = a ? static_cast<uint8_t>(std::min(255, B[c] * 255 / a)) : 0;
      o[3] = static_cast<uint8_t>(a);
    }
  }
  if (bb) DeleteObject(bb);
  if (bw) DeleteObject(bw);
  DeleteDC(dc);
  return img;
}

}  // namespace

// ----------------------------------------------------------------- cursors

std::string CursorRegistry::IdFor(HCURSOR h) {
  auto it = ids_.find(h);
  if (it != ids_.end()) return it->second;
  std::string id = "c" + std::to_string(++next_);
  ids_[h] = id;

  static const struct {
    LPCWSTR res;
    const char* name;
  } kStd[] = {{IDC_ARROW, "arrow"},       {IDC_IBEAM, "ibeam"},       {IDC_WAIT, "wait"},
              {IDC_CROSS, "cross"},       {IDC_UPARROW, "uparrow"},   {IDC_SIZENWSE, "size_nwse"},
              {IDC_SIZENESW, "size_nesw"}, {IDC_SIZEWE, "size_we"},   {IDC_SIZENS, "size_ns"},
              {IDC_SIZEALL, "size_all"},  {IDC_NO, "no"},             {IDC_HAND, "hand"},
              {IDC_APPSTARTING, "app_starting"}, {IDC_HELP, "help"}};
  std::string name = "custom";
  for (auto& s : kStd)
    if (LoadCursorW(nullptr, s.res) == h) {
      name = s.name;
      break;
    }

  int w = 0, hgt = 0;
  POINT hot = {};
  ICONINFO ii = {};
  if (GetIconInfo(h, &ii)) {
    hot.x = static_cast<LONG>(ii.xHotspot);
    hot.y = static_cast<LONG>(ii.yHotspot);
    BITMAP bm = {};
    if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm)) {
      w = bm.bmWidth;
      hgt = bm.bmHeight;
    } else if (ii.hbmMask && GetObjectW(ii.hbmMask, sizeof(bm), &bm)) {
      w = bm.bmWidth;
      hgt = bm.bmHeight / 2;  // AND mask on top of XOR mask
    }
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
  }
  std::string file;
  if (w > 0 && hgt > 0 && w <= 512 && hgt <= 512) {
    if (auto img = RenderCursor(h, w, hgt)) {
      file = "cursors/" + id + ".png";
      enc_->Submit({img, s_->Dir() + L"\\cursors\\" + FromUtf8(id) + L".png"});
    }
  }
  s_->cursors.Write(JObj()
                        .Str("id", id)
                        .Str("name", name)
                        .Str("file", file)
                        .Raw("hotspot", "[" + std::to_string(hot.x) + "," + std::to_string(hot.y) + "]")
                        .Num("width", w)
                        .Num("height", hgt)
                        .Done());
  return id;
}

// ---------------------------------------------------------------- recorder

Recorder::Recorder(const Config& cfg) : cfg_(cfg) {}
Recorder::~Recorder() { Shutdown(); }

bool Recorder::Init(HWND ui, bool installHooks) {
  ui_ = ui;
  int n = cfg_.encoderThreads;
  if (n <= 0) n = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 2, 2, 8);
  encoder_.SetMaxQueueBytes(static_cast<size_t>(cfg_.maxEncodeQueueMB) << 20);
  encoder_.Start(n);
  mfStarted_ = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
  procThread_ = std::thread(&Recorder::ProcLoop, this);
  recThread_ = std::thread(&Recorder::RecordLoop, this);
  if (!installHooks) return true;
  g_hookOwner = this;
  std::promise<bool> ready;
  auto fut = ready.get_future();
  hookThread_ = std::thread(&Recorder::HookLoop, this, &ready);
  return fut.get();
}

void Recorder::Shutdown() {
  if (shutdown_) return;
  shutdown_ = true;
  if (stopThread_.joinable()) stopThread_.join();
  StopBlocking();
  if (hookThread_.joinable()) {
    PostThreadMessageW(hookTid_, WM_QUIT, 0, 0);
    hookThread_.join();
  }
  g_hookOwner = nullptr;
  quit_ = true;
  rawCv_.notify_all();
  recCv_.notify_all();
  if (procThread_.joinable()) procThread_.join();
  if (recThread_.joinable()) recThread_.join();
  uia_.Stop();
  encoder_.Stop();
  if (mfStarted_) MFShutdown();
  mfStarted_ = false;
}

// Hooks live on their own thread with their own message loop so they are
// never delayed by the UI; the callbacks only timestamp and queue the event.
void Recorder::HookLoop(std::promise<bool>* ready) {
  hookTid_ = GetCurrentThreadId();
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  MSG msg;
  PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);  // create the queue
  HINSTANCE mod = GetModuleHandleW(nullptr);
  HHOOK mouse = SetWindowsHookExW(WH_MOUSE_LL, &Recorder::LowLevelMouseProc, mod, 0);
  HHOOK keys = cfg_.keyboardActivity
                   ? SetWindowsHookExW(WH_KEYBOARD_LL, &Recorder::LowLevelKeyboardProc, mod, 0)
                   : nullptr;
  ready->set_value(mouse != nullptr);
  if (mouse) {
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    }
    UnhookWindowsHookEx(mouse);
  }
  if (keys) UnhookWindowsHookEx(keys);
}

LRESULT CALLBACK Recorder::LowLevelMouseProc(int code, WPARAM wp, LPARAM lp) {
  if (code == HC_ACTION && g_hookOwner) {
    const auto* m = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
    g_hookOwner->PushRaw({QpcNow(), static_cast<UINT>(wp), m->pt, m->mouseData, m->flags});
  }
  return CallNextHookEx(nullptr, code, wp, lp);
}

LRESULT CALLBACK Recorder::LowLevelKeyboardProc(int code, WPARAM wp, LPARAM lp) {
  if (code == HC_ACTION && g_hookOwner) {
    const auto* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
    g_hookOwner->PushRaw({QpcNow(), static_cast<UINT>(wp), POINT{}, k->vkCode, k->flags});
  }
  return CallNextHookEx(nullptr, code, wp, lp);
}

void Recorder::InjectRaw(UINT msg, POINT pt, DWORD mouseData) {
  PushRaw({QpcNow(), msg, pt, mouseData, LLMHF_INJECTED});
}

void Recorder::PushRaw(const RawEvent& e) {
  if (state_.load(std::memory_order_relaxed) != RecState::Running) return;
  {
    std::lock_guard<std::mutex> l(rawM_);
    raw_.push_back(e);
  }
  rawCv_.notify_one();
}

bool Recorder::Start(std::wstring* err) {
  std::lock_guard<std::mutex> g(sessM_);
  if (state_ != RecState::Idle) return false;
  // Record the display of the foreground window (the control panel never
  // takes focus), or the one under the cursor.
  HWND fg = GetForegroundWindow();
  POINT cur = {};
  GetCursorPos(&cur);
  HMONITOR preferred = (fg && fg != ui_) ? MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST)
                                         : MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
  std::string cerr;
  if (!capture_.Start([this](CapturedFrame&& f) { OnFrame(std::move(f)); },
                      [this](const CaptureRequest& r, const char* why, int mon) { OnFail(r, why, mon); },
                      cfg_.freshGraceMs, cfg_.recordMonitor, preferred, &cerr)) {
    *err = L"截图初始化失败: " + FromUtf8(cerr);
    return false;
  }
  recMon_ = capture_.Monitors()[0];
  std::string mons = "[";
  for (const auto& m : capture_.AllDisplays()) {
    if (mons.size() > 1) mons += ',';
    mons += JObj()
                .Num("display", m.displayNumber)
                .Bool("recorded", m.hmon == recMon_.hmon)
                .Str("device", m.device)
                .Raw("rect", RectJson(m.rect))
                .Num("width", m.rect.right - m.rect.left)
                .Num("height", m.rect.bottom - m.rect.top)
                .Bool("primary", m.primary)
                .Num("rotation", m.rotation)
                .Num("dpi", m.dpi)
                .Done();
  }
  mons += "]";
  if (!session_.Open(cfg_.outputDir, ConfigToJson(cfg_), mons, err)) {
    capture_.Stop();
    return false;
  }
  cursors_.Reset(&session_, &encoder_);

  VideoSettings vs;
  vs.enabled = mfStarted_;
  vs.dir = session_.Dir() + L"\\video";
  vs.fps = cfg_.videoFps;
  vs.quality = cfg_.videoQuality;
  if (cfg_.videoQuality == "standard") {
    vs.hevc = false;
    vs.bitsPerPixel = 0.12;
  } else if (cfg_.videoQuality == "lossless") {
    vs.hevc = true;
    vs.bitsPerPixel = 0.6;  // cap if the encoder has no constant-quality mode
    vs.qualityMode = true;
  } else {
    vs.hevc = true;
    vs.bitsPerPixel = 0.2;
  }
  if (cfg_.videoCodecForce == "h264") vs.hevc = false;
  if (cfg_.videoCodecForce == "hevc") vs.hevc = true;
  vs.bitrateMbps = cfg_.videoBitrateMbps;
  capture_.SetVideo(vs);

  buttons_ = 0;
  for (auto& s : skipUp_) s = false;
  for (auto& t : downTarget_) t = nullptr;
  keysDown_.reset();
  lastFocusQuery_ = 0;
  haveCursor_ = false;
  curCursor_ = "unknown";
  procNames_.clear();
  segCounter_ = 0;
  {
    std::lock_guard<std::mutex> l(frameM_);
    lastSnapPresent_ = 0;
    lastSnapIndex_ = -1;
    lastSnapFile_.clear();
    lastVideoPresent_ = -1;
  }
  nextEventId_ = 0;
  videoFrames_ = fallbackFrames_ = droppedFrames_ = snapCount_ = snapFiles_ = 0;
  failCount_ = 0;
  droppedTicks_ = 0;
  encodeFailBase_ = encoder_.Failures();
  {
    std::lock_guard<std::mutex> l(rawM_);
    raw_.clear();
  }
  {
    std::lock_guard<std::mutex> l(audioM_);
    audioSeg_ = 0;
  }
  {
    std::lock_guard<std::mutex> l(infoM_);
    sessionDir_ = session_.Dir();
    lastError_ = mfStarted_ ? L"" : L"Media Foundation 不可用，画面改存 PNG";
    wchar_t b[96];
    swprintf_s(b, L"显示器 %d  %dx%d", recMon_.displayNumber, recMon_.rect.right - recMon_.rect.left,
               recMon_.rect.bottom - recMon_.rect.top);
    monitorDesc_ = b;
  }
  if (cfg_.uiaElements || cfg_.keyboardActivity)
    uia_.Start([this](const char* type, int64_t qpc, const std::string& json) { LogUia(type, qpc, json); });
  session_.events.Write(Ev("session_start", session_.startQpc)
                            .Str("wall", session_.Wall(session_.startQpc))
                            .Num("display", recMon_.displayNumber)
                            .Raw("monitor_rect", RectJson(recMon_.rect))
                            .Done());
  CheckCursor(session_.startQpc);
  state_ = RecState::Running;
  recCv_.notify_all();
  SyncAudio();
  return true;
}

void Recorder::Pause() {
  std::lock_guard<std::mutex> g(sessM_);
  if (state_ != RecState::Running) return;
  state_ = RecState::Paused;
  int64_t now = QpcNow();
  session_.events.Write(Ev("pause", now).Str("wall", session_.Wall(now)).Done());
  SyncAudio();
}

void Recorder::Resume() {
  {
    std::lock_guard<std::mutex> g(sessM_);
    if (state_ != RecState::Paused) return;
    int64_t now = QpcNow();
    session_.events.Write(Ev("resume", now).Str("wall", session_.Wall(now)).Done());
    state_ = RecState::Running;
    SyncAudio();
  }
  recCv_.notify_all();
}

bool Recorder::Configure(const std::function<void(Config&)>& change) {
  std::lock_guard<std::mutex> l(sessM_);
  if (state_.load() != RecState::Idle) return false;
  change(cfg_);
  return true;
}

void Recorder::SetAudio(bool on) {
  audioOn_ = on;
  std::lock_guard<std::mutex> g(sessM_);
  SyncAudio();
}

void Recorder::SyncAudio() {
  std::lock_guard<std::mutex> l(audioM_);
  const bool want = audioOn_ && state_ == RecState::Running && session_.IsOpen();
  if (want && audio_.empty()) {
    const int seg = ++audioSeg_;
    const int64_t start = QpcNow();
    auto add = [&](const char* kind, bool loopback, const std::wstring& match) {
      AudioSourceConfig c;
      c.kind = kind;
      c.loopback = loopback;
      c.deviceMatch = match;
      c.dir = session_.Dir() + L"\\audio";
      c.segment = seg;
      c.startQpc = start;
      audio_.push_back(std::make_unique<AudioSource>(
          c, [this](const char* type, int64_t qpc, const std::string& json) { LogAudio(type, qpc, json); }));
      audio_.back()->Start();
    };
    if (cfg_.audioSystem) add("system", true, cfg_.audioSystemDevice);
    if (cfg_.audioMic) add("mic", false, cfg_.audioMicDevice);
    if (audio_.empty()) {
      std::lock_guard<std::mutex> i(infoM_);
      lastError_ = L"ini 里没有启用任何录音源";
    }
  } else if (!want && !audio_.empty()) {
    for (auto& a : audio_) a->Stop();  // each closes its WAV file
    audio_.clear();
  }
}

void Recorder::LogAudio(const char* type, int64_t qpc, const std::string& json) {
  session_.events.Write(JObj()
                            .Num("id", nextEventId_++)
                            .Num("t_us", session_.RelUs(qpc))
                            .Str("type", type)
                            .Str("wall", session_.Wall(qpc))
                            .Raw("audio", json)
                            .Done());
}

void Recorder::LogUia(const char* type, int64_t qpc, const std::string& json) {
  session_.events.Write(JObj()
                            .Num("id", nextEventId_++)
                            .Num("t_us", session_.RelUs(qpc))
                            .Str("type", type)
                            .Raw("uia", json)
                            .Done());
}

bool Recorder::BeginStop() {
  std::lock_guard<std::mutex> g(sessM_);
  if (state_ != RecState::Running && state_ != RecState::Paused) return false;
  state_ = RecState::Stopping;
  recCv_.notify_all();
  return true;
}

void Recorder::CompleteStop() {
  {
    std::lock_guard<std::mutex> g(sessM_);
    SyncAudio();  // state is Stopping: closes the WAV files
  }
  for (int i = 0; i < 200 && recording_; ++i) Sleep(5);  // let the frame loop exit
  uia_.Stop();  // queued lookups are dropped; one in flight finishes (UIA timeout 1s)
  std::lock_guard<std::mutex> g(sessM_);
  {
    int64_t now = QpcNow();
    session_.events.Write(Ev("session_stop", now).Str("wall", session_.Wall(now)).Done());
  }
  // Snapshots may still wait for their delay. Stop() also finalizes the MP4s.
  capture_.Drain(cfg_.upDelayMs + cfg_.downDelayMs + cfg_.freshGraceMs + 3000);
  capture_.Stop();
  encoder_.WaitIdle();
  const int64_t now = QpcNow();
  std::string end = JObj()
                        .Str("end_local", session_.Wall(now))
                        .Num("duration_us", session_.RelUs(now))
                        .Num("video_frames", static_cast<int64_t>(videoFrames_.load()))
                        .Num("video_seconds_x1000", static_cast<int64_t>(videoFrames_.load()) * 1000000 / cfg_.videoFps)
                        .Num("video_files", segCounter_)
                        .Num("fallback_png_frames", static_cast<int64_t>(fallbackFrames_.load()))
                        .Num("dropped_frames", static_cast<int64_t>(droppedFrames_.load()))
                        .Num("dropped_ticks", static_cast<int64_t>(droppedTicks_.load()))
                        .Num("snapshots", static_cast<int64_t>(snapCount_.load()))
                        .Num("snapshot_files", static_cast<int64_t>(snapFiles_.load()))
                        .Num("events", nextEventId_.load())
                        .Num("capture_failures", static_cast<int64_t>(failCount_.load()))
                        .Num("encode_failures", static_cast<int64_t>(encoder_.Failures() - encodeFailBase_))
                        .Done();
  session_.Close(end);
  state_ = RecState::Idle;
}

void Recorder::StopAsync(HWND notify, UINT msg) {
  if (!BeginStop()) return;
  if (stopThread_.joinable()) stopThread_.join();
  stopThread_ = std::thread([this, notify, msg] {
    CompleteStop();
    if (notify) PostMessageW(notify, msg, 0, 0);
  });
}

void Recorder::StopBlocking() {
  if (stopThread_.joinable()) stopThread_.join();
  if (BeginStop()) CompleteStop();
}

RecStats Recorder::Stats() {
  RecStats s;
  s.state = state_;
  s.videoFrames = videoFrames_;
  s.droppedFrames = droppedFrames_;
  s.snapshots = snapCount_;
  s.snapshotFiles = snapFiles_;
  s.fallbackFrames = fallbackFrames_;
  s.events = static_cast<uint64_t>(nextEventId_.load());
  s.captureFailures = failCount_;
  s.encodeFailures = encoder_.Failures() - encodeFailBase_;
  s.encodePending = encoder_.Pending();
  s.recordedSeconds = static_cast<double>(s.videoFrames + s.fallbackFrames) / cfg_.videoFps;
  s.recording = recording_;
  s.audioOn = audioOn_;
  {
    std::lock_guard<std::mutex> l(audioM_);
    s.audioActive = !audio_.empty();
    std::string err;
    for (auto& a : audio_) {
      s.audioStatus += a->Kind() == "system" ? L"系统" : L"麦";
      s.audioStatus += a->Recording() ? L"✓ " : L"✗ ";
      if (!a->Recording() && err.empty()) err = a->LastError();
    }
    if (!err.empty()) s.audioStatus += L"(" + FromUtf8(err) + L")";
  }
  std::lock_guard<std::mutex> l(infoM_);
  s.sessionDir = sessionDir_;
  s.lastError = lastError_;
  s.monitor = monitorDesc_;
  return s;
}

// ------------------------------------------------------ event processing

void Recorder::ProcLoop() {
  std::deque<RawEvent> batch;
  int64_t lastFlush = QpcNow();
  while (!quit_) {
    {
      std::unique_lock<std::mutex> l(rawM_);
      rawCv_.wait_for(l, std::chrono::milliseconds(250), [&] { return quit_ || !raw_.empty(); });
      batch.swap(raw_);
    }
    std::lock_guard<std::mutex> g(sessM_);
    for (const auto& e : batch)
      if (state_ == RecState::Running) HandleEvent(e);
    batch.clear();
    int64_t now = QpcNow();
    if (session_.IsOpen() && now - lastFlush > MsToQpc(1000)) {
      session_.events.Flush();
      session_.snapshots.Flush();
      session_.videoIndex.Flush();
      session_.cursors.Flush();
      lastFlush = now;
    }
  }
}

JObj Recorder::Ev(const char* type, int64_t qpc, int64_t* id) {
  int64_t i = nextEventId_++;
  if (id) *id = i;
  JObj o;
  o.Num("id", i).Num("t_us", session_.RelUs(qpc)).Str("type", type);
  return o;
}

WindowInfo Recorder::QueryWindow(HWND root) {
  WindowInfo w;
  if (!root || !IsWindow(root)) return w;
  w.valid = true;
  w.hwnd = root;
  wchar_t buf[512];
  int n = GetWindowTextW(root, buf, ARRAYSIZE(buf));
  w.title.assign(buf, n > 0 ? n : 0);
  n = GetClassNameW(root, buf, ARRAYSIZE(buf));
  w.cls.assign(buf, n > 0 ? n : 0);
  if (FAILED(DwmGetWindowAttribute(root, DWMWA_EXTENDED_FRAME_BOUNDS, &w.rect, sizeof(w.rect))))
    GetWindowRect(root, &w.rect);
  GetWindowThreadProcessId(root, &w.pid);
  auto it = procNames_.find(w.pid);
  if (it == procNames_.end()) {
    std::wstring name;
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, w.pid)) {
      wchar_t path[MAX_PATH * 2];
      DWORD len = ARRAYSIZE(path);
      if (QueryFullProcessImageNameW(p, 0, path, &len)) {
        name.assign(path, len);
        size_t s = name.find_last_of(L"\\/");
        if (s != std::wstring::npos) name = name.substr(s + 1);
      }
      CloseHandle(p);
    }
    it = procNames_.emplace(w.pid, name).first;
  }
  w.process = it->second;
  return w;
}

void Recorder::CheckCursor(int64_t qpc) {
  CURSORINFO ci = {sizeof(ci)};
  if (!GetCursorInfo(&ci)) return;
  HCURSOR h = (ci.flags & CURSOR_SHOWING) ? ci.hCursor : nullptr;
  if (haveCursor_ && h == lastCursor_) return;
  haveCursor_ = true;
  lastCursor_ = h;
  curCursor_ = h ? cursors_.IdFor(h) : "hidden";
  session_.events.Write(Ev("cursor", qpc).Str("cursor", curCursor_).Done());
}

void Recorder::HandleEvent(const RawEvent& e) {
  switch (e.msg) {
    case WM_MOUSEMOVE:
      if (cfg_.recordMoves)
        session_.events.Write(Ev("move", e.qpc).Num("x", e.pt.x).Num("y", e.pt.y).Done());
      CheckCursor(e.qpc);
      break;
    case WM_LBUTTONDOWN: HandleButton(e, kLeft, true); break;
    case WM_LBUTTONUP: HandleButton(e, kLeft, false); break;
    case WM_RBUTTONDOWN: HandleButton(e, kRight, true); break;
    case WM_RBUTTONUP: HandleButton(e, kRight, false); break;
    case WM_MBUTTONDOWN: HandleButton(e, kMiddle, true); break;
    case WM_MBUTTONUP: HandleButton(e, kMiddle, false); break;
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
      HandleButton(e, HIWORD(e.data) == XBUTTON1 ? kX1 : kX2, e.msg == WM_XBUTTONDOWN);
      break;
    case WM_MOUSEWHEEL: HandleWheel(e, false); break;
    case WM_MOUSEHWHEEL: HandleWheel(e, true); break;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: HandleKey(e, true); break;
    case WM_KEYUP:
    case WM_SYSKEYUP: HandleKey(e, false); break;
    default: break;
  }
}

void Recorder::HandleButton(const RawEvent& e, int b, bool down) {
  HWND root = RootAt(e.pt);
  const bool onUi = ui_ && root == ui_;
  if (down) {
    if (onUi) {  // clicks on the control panel are not recorded
      skipUp_[b] = true;
      return;
    }
    skipUp_[b] = false;
    downTarget_[b] = root;
    buttons_ |= 1u << b;
  } else {
    if (skipUp_[b]) {
      skipUp_[b] = false;
      return;
    }
    buttons_ &= ~(1u << b);
    if (onUi || !root) root = downTarget_[b];
  }
  CheckCursor(e.qpc);

  const bool onRec = PtInRect(&recMon_.rect, e.pt) != FALSE;
  const bool snap = cfg_.snapshots && b <= kMiddle && onRec;  // side buttons: logged only
  const int delay = down ? cfg_.downDelayMs : cfg_.upDelayMs;
  WindowInfo wi = QueryWindow(root);

  int64_t id;
  JObj o = Ev(down ? "down" : "up", e.qpc, &id);
  o.Str("wall", session_.Wall(e.qpc)).Str("button", kButtonNames[b]).Num("x", e.pt.x).Num("y", e.pt.y);
  if (onRec) o.Num("mx", e.pt.x - recMon_.rect.left).Num("my", e.pt.y - recMon_.rect.top);
  o.Bool("on_recorded_monitor", onRec)
      .Raw("buttons", ButtonsJson(buttons_))
      .Str("cursor", curCursor_)
      .Bool("snapshot", snap);
  if (snap) o.Num("snapshot_delay_ms", delay);
  if (e.flags & LLMHF_INJECTED) o.Bool("injected", true);
  o.Raw("window", WindowJson(wi));
  session_.events.Write(o.Done());

  if (down && onRec && cfg_.uiaElements) uia_.QueryPoint(id, e.pt, e.qpc);
  if (!snap) return;
  CaptureRequest r;
  r.trigger = std::string(kButtonNames[b]) + (down ? "_down" : "_up");
  r.eventQpc = e.qpc;
  r.dueQpc = e.qpc + MsToQpc(delay);
  r.delayMs = delay;
  r.mode = delay > 0 ? FreshMode::AfterDue : FreshMode::Immediate;
  r.eventId = id;
  r.mousePos = e.pt;
  r.buttons = buttons_;
  r.cursor = curCursor_;
  r.window = std::move(wi);
  capture_.Submit(recMon_.hmon, std::move(r));
}

void Recorder::HandleWheel(const RawEvent& e, bool horizontal) {
  HWND root = RootAt(e.pt);
  if (ui_ && root == ui_) return;
  const bool onRec = PtInRect(&recMon_.rect, e.pt) != FALSE;
  JObj o = Ev("wheel", e.qpc);
  o.Str("wall", session_.Wall(e.qpc))
      .Str("axis", horizontal ? "horizontal" : "vertical")
      .Num("delta", static_cast<short>(HIWORD(e.data)))
      .Num("x", e.pt.x)
      .Num("y", e.pt.y);
  if (onRec) o.Num("mx", e.pt.x - recMon_.rect.left).Num("my", e.pt.y - recMon_.rect.top);
  o.Bool("on_recorded_monitor", onRec).Str("cursor", curCursor_).Raw("window", WindowJson(QueryWindow(root)));
  session_.events.Write(o.Done());
}

// Only *that* a key went down/up is logged - never which key.
void Recorder::HandleKey(const RawEvent& e, bool down) {
  if (!cfg_.keyboardActivity) return;
  const size_t vk = e.data & 0xFF;
  if (down == keysDown_[vk]) return;  // auto-repeat, or an up without a recorded down
  keysDown_[vk] = down;
  session_.events.Write(Ev(down ? "key_down" : "key_up", e.qpc).Done());
  if (down && e.qpc - lastFocusQuery_ > MsToQpc(300)) {  // where is the user typing?
    lastFocusQuery_ = e.qpc;
    uia_.QueryFocus(e.qpc);
  }
}

// ----------------------------------------------------------- video frames

void Recorder::RecordLoop() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  const int64_t freq = QpcFreq();
  while (!quit_) {
    {
      std::unique_lock<std::mutex> l(recM_);
      recCv_.wait_for(l, std::chrono::milliseconds(20),
                      [&] { return quit_ || state_ == RecState::Running; });
    }
    if (quit_) break;
    if (state_ != RecState::Running) continue;

    const int64_t fps = cfg_.videoFps;
    const int64_t chunk = MsToQpc(static_cast<int64_t>(cfg_.chunkSeconds) * 1000);
    const int64_t runStart = QpcNow();
    int64_t segStart = runStart;
    int seg = 0;
    {
      std::lock_guard<std::mutex> g(sessM_);
      if (state_ != RecState::Running) continue;
      const bool first = segCounter_ == 0;
      seg = ++segCounter_;
      recording_ = true;
      session_.events.Write(Ev("record_start", runStart)
                                .Str("wall", session_.Wall(runStart))
                                .Str("reason", first ? "start" : "resume")
                                .Num("segment", seg)
                                .Num("fps", fps)
                                .Done());
    }
    int64_t k = 0;
    for (;;) {
      const int64_t due = runStart + k * freq / fps;
      SleepUntilQpc(due);
      if (quit_ || state_ != RecState::Running) break;
      {
        std::lock_guard<std::mutex> g(sessM_);
        if (state_ != RecState::Running) break;
        if (due - segStart >= chunk) {  // next MP4 file, seamlessly
          capture_.EndSegment(seg);
          const int prev = seg;
          seg = ++segCounter_;
          segStart = due;
          session_.events.Write(Ev("video_chunk", due).Num("from_segment", prev).Num("segment", seg).Done());
        }
        SubmitTick(due, seg);
      }
      ++k;
      // If we fell more than a frame behind (system stall), skip ahead.
      const int64_t now = QpcNow();
      if (now > runStart + (k + 1) * freq / fps) {
        int64_t kk = (now - runStart) * fps / freq + 1;
        droppedTicks_ += static_cast<uint64_t>(kk - k);
        k = kk;
      }
    }
    std::lock_guard<std::mutex> g(sessM_);
    capture_.EndSegment(seg);  // queued behind this file's frames
    recording_ = false;
    if (session_.IsOpen()) {
      int64_t now = QpcNow();
      session_.events.Write(Ev("record_stop", now).Str("wall", session_.Wall(now)).Num("segment", seg).Done());
    }
  }
}

void Recorder::SubmitTick(int64_t due, int segment) {
  CheckCursor(due);  // catches shape changes without mouse movement (e.g. busy cursor)
  CaptureRequest r;
  r.trigger = "frame";
  r.eventQpc = r.dueQpc = due;
  r.mode = FreshMode::Immediate;
  r.segmentId = segment;
  capture_.Submit(recMon_.hmon, std::move(r));
}

// -------------------------------------------- results from capture threads

// Called from the capture thread (snapshots, dropped frames) and the video
// writer thread (encoded frames).
void Recorder::OnFrame(CapturedFrame&& f) {
  const CaptureRequest& r = f.req;
  if (r.segmentId > 0) {  // ---- a video frame ----
    bool changed;
    {
      std::lock_guard<std::mutex> l(frameM_);
      changed = f.presentQpc != lastVideoPresent_;
      lastVideoPresent_ = f.presentQpc;
    }
    std::string file, dropped;
    int64_t vframe = -1, pts = -1;
    if (f.dropped) {
      dropped = f.dropReason;
      ++droppedFrames_;
    } else if (!f.videoFile.empty()) {
      file = f.videoFile;
      vframe = f.videoFrame;
      pts = f.videoPtsUs;
      ++videoFrames_;
    } else if (f.image) {  // no working encoder: keep the frame as PNG
      const uint64_t n = fallbackFrames_++;
      CreateDirectoryW((session_.Dir() + L"\\frames").c_str(), nullptr);
      wchar_t name[32];
      swprintf_s(name, L"%06llu.png", static_cast<unsigned long long>(n));
      if (encoder_.TrySubmit({f.image, session_.Dir() + L"\\frames\\" + name})) {
        file = "frames/" + ToUtf8(name);
      } else {
        dropped = "encoder_backlog";
        ++droppedFrames_;
      }
    }
    char line[512];
    snprintf(line, sizeof(line), "%lld,%d,%s,%lld,%lld,%d,%lld,%s",
             static_cast<long long>(session_.RelUs(r.dueQpc)), r.segmentId, file.c_str(),
             static_cast<long long>(vframe), static_cast<long long>(pts), changed ? 1 : 0,
             static_cast<long long>(session_.RelUs(f.presentQpc)), dropped.c_str());
    session_.videoIndex.Write(line);
    if (!f.videoInfo.empty()) {
      session_.events.Write(JObj()
                                .Num("id", nextEventId_++)
                                .Num("t_us", session_.RelUs(r.dueQpc))
                                .Str("type", "video_start")
                                .Num("segment", r.segmentId)
                                .Raw("video", f.videoInfo)
                                .Done());
    }
    if (!f.note.empty()) {
      session_.events.Write(JObj()
                                .Num("id", nextEventId_++)
                                .Num("t_us", session_.RelUs(f.captureQpc))
                                .Str("type", "video_fallback")
                                .Num("segment", r.segmentId)
                                .Str("reason", f.note)
                                .Done());
      std::lock_guard<std::mutex> l(infoM_);
      lastError_ = L"视频编码不可用，已改存 PNG";
    }
    return;
  }

  // ---- a click snapshot ----
  const RECT& mon = recMon_.rect;
  const uint64_t idx = snapCount_++;
  std::string file, dropped;
  int64_t duplicateOf = -1;
  int width = mon.right - mon.left, height = mon.bottom - mon.top;
  if (f.dropped) {
    dropped = f.dropReason;
  } else if (f.image) {
    width = f.image->OutWidth();
    height = f.image->OutHeight();
    std::lock_guard<std::mutex> l(frameM_);
    if (lastSnapIndex_ >= 0 && lastSnapPresent_ == f.presentQpc) {  // screen did not change
      file = lastSnapFile_;
      duplicateOf = lastSnapIndex_;
    } else {
      wchar_t name[32];
      swprintf_s(name, L"%06llu.png", static_cast<unsigned long long>(idx));
      if (encoder_.TrySubmit({f.image, session_.Dir() + L"\\clicks\\" + name})) {
        file = "clicks/" + ToUtf8(name);
        lastSnapPresent_ = f.presentQpc;
        lastSnapIndex_ = static_cast<int64_t>(idx);
        lastSnapFile_ = file;
        ++snapFiles_;
      } else {
        dropped = "encoder_backlog";
      }
    }
  }
  if (!dropped.empty()) ++droppedFrames_;
  POINT cur = {};
  GetCursorPos(&cur);
  JObj o;
  o.Num("index", static_cast<int64_t>(idx));
  if (file.empty()) o.Raw("file", "null");
  else o.Str("file", file);
  if (duplicateOf >= 0) o.Num("duplicate_of", duplicateOf);
  if (!dropped.empty()) o.Str("dropped", dropped);
  o.Str("trigger", r.trigger)
      .Num("t_us", session_.RelUs(r.dueQpc))
      .Str("wall", session_.Wall(r.dueQpc))
      .Num("event_t_us", session_.RelUs(r.eventQpc))
      .Num("event_id", r.eventId)
      .Num("delay_ms", r.delayMs)
      .Num("present_t_us", session_.RelUs(f.presentQpc))
      .Num("captured_t_us", session_.RelUs(f.captureQpc))
      .Num("width", width)
      .Num("height", height)
      .Raw("mouse", PosJson(r.mousePos, &mon))
      .Raw("mouse_at_capture", PosJson(cur, &mon))
      .Raw("buttons", ButtonsJson(r.buttons))
      .Str("cursor", r.cursor)
      .Raw("window", WindowJson(r.window));
  session_.snapshots.Write(o.Done());
}

void Recorder::OnFail(const CaptureRequest& r, const char* why, int monitor) {
  ++failCount_;
  const int64_t now = QpcNow();
  session_.events.Write(JObj()
                            .Num("id", nextEventId_++)
                            .Num("t_us", session_.RelUs(now))
                            .Str("type", "capture_failed")
                            .Str("trigger", r.trigger)
                            .Num("event_id", r.eventId)
                            .Num("segment", r.segmentId)
                            .Num("monitor", monitor)
                            .Str("reason", why)
                            .Done());
  std::lock_guard<std::mutex> l(infoM_);
  lastError_ = L"截图失败: " + FromUtf8(why);
}

}  // namespace sc
