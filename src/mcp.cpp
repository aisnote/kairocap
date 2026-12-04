// The MCP server (see mcp.h): JSON-RPC 2.0 over stdin / stdout, one message a
// line. Each tool call runs on a thread of its own, so a long polish does not
// hold up a screenshot or a status call; anything that touches the recorder
// runs on the control window's thread, exactly as a click on its buttons.
#include "mcp.h"

#include "json.h"
#include "polish.h"
#include "recorder.h"
#include "shot.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>

namespace sc {

namespace {

const McpHost* g_host = nullptr;
std::mutex g_outM;
HANDLE g_out = INVALID_HANDLE_VALUE;
std::atomic<int> g_progressSeq{0};

void Send(const std::string& json) {
  std::lock_guard<std::mutex> l(g_outM);
  std::string line = json + "\n";
  const char* p = line.data();
  size_t left = line.size();
  while (left) {
    DWORD n = 0;
    if (!WriteFile(g_out, p, static_cast<DWORD>(std::min<size_t>(left, 1 << 20)), &n, nullptr) || !n) return;
    p += n;
    left -= n;
  }
}

// An id or progress token, as JSON (a number or a string).
std::string RawJson(const JVal& v) {
  if (v.type == JVal::kStr) return JsonQuote(v.s);
  if (v.type == JVal::kNum) {
    char b[64];
    if (v.n == static_cast<double>(static_cast<long long>(v.n))) snprintf(b, sizeof(b), "%lld", static_cast<long long>(v.n));
    else snprintf(b, sizeof(b), "%.17g", v.n);
    return b;
  }
  return "null";
}

void Reply(const std::string& id, const std::string& result) {
  Send("{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":" + result + "}");
}
void ReplyError(const std::string& id, int code, const std::string& msg) {
  Send("{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"error\":{\"code\":" + std::to_string(code) + ",\"message\":" + JsonQuote(msg) + "}}");
}

std::string TextResult(const std::string& text, bool error = false) {
  return "{\"content\":[{\"type\":\"text\",\"text\":" + JsonQuote(text) + "}]" + (error ? ",\"isError\":true" : "") + "}";
}

int ArgInt(const JVal& a, const char* k, int def) { return a[k].type == JVal::kNum ? static_cast<int>(a[k].n) : def; }
double ArgNum(const JVal& a, const char* k, double def) { return a[k].type == JVal::kNum ? a[k].n : def; }
bool ArgBool(const JVal& a, const char* k, bool def) { return a[k].type == JVal::kBool ? a[k].b : def; }
std::string ArgStr(const JVal& a, const char* k) { return a[k].Str(); }

std::string Fixed(double v, int digits) {
  char b[64];
  snprintf(b, sizeof(b), "%.*f", digits, v);
  return b;
}

std::string RectObj(const RECT& r) {
  return JObj().Num("x", r.left).Num("y", r.top).Num("width", r.right - r.left).Num("height", r.bottom - r.top).Done();
}

std::wstring Lower(std::wstring s) {
  if (!s.empty()) CharLowerBuffW(&s[0], static_cast<DWORD>(s.size()));
  return s;
}

std::string HwndStr(HWND h) { return HexStr(reinterpret_cast<uintptr_t>(h)); }

std::string ReadAll(const std::wstring& path) {
  std::string s;
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return s;
  char buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
  fclose(f);
  return s;
}

bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::wstring OutputDir() { return g_host->rec ? g_host->rec->config().outputDir : LoadConfig().outputDir; }

// A session folder from a tool argument: a full path, a folder name under the
// output folder, or (empty) the one just recorded, else the newest.
std::wstring ResolveSession(const std::string& arg) {
  if (!arg.empty()) {
    const std::wstring a = FromUtf8(arg);
    if (Exists(a + L"\\session.json")) return a;
    const std::wstring b = OutputDir() + L"\\" + a;
    if (Exists(b + L"\\session.json")) return b;
    return std::wstring();
  }
  if (g_host->rec) {
    const std::wstring last = g_host->rec->Stats().sessionDir;
    if (!last.empty()) return last;
  }
  return LatestSession(OutputDir());
}

const char* StateName(RecState s) {
  switch (s) {
    case RecState::Idle: return "idle";
    case RecState::Running: return "recording";
    case RecState::Paused: return "paused";
    case RecState::Stopping: return "saving";
  }
  return "?";
}

std::string StatusJson(const RecStats& s) {
  return JObj()
      .Str("state", StateName(s.state))
      .Str("seconds", Fixed(s.recordedSeconds, 1))
      .Str("session", s.sessionDir)
      .Str("monitor", s.monitor)
      .Bool("audio", s.audioOn)
      .Str("audio_status", s.audioStatus)
      .Num("video_frames", static_cast<int64_t>(s.videoFrames))
      .Num("dropped_frames", static_cast<int64_t>(s.droppedFrames))
      .Num("click_snapshots", static_cast<int64_t>(s.snapshots))
      .Num("events", static_cast<int64_t>(s.events))
      .Str("last_error", s.lastError)
      .Done();
}

const char* kNoRecorder =
    "Another KairoCap window is open and owns recording. Close it (or use its buttons) to record from here; "
    "screenshots work regardless.";

// ------------------------------------------------------------------ the tools

const char* kTools = R"JSON([
{"name":"screenshot","description":"Takes a screenshot and returns it as an image. By default the whole display that holds the foreground window; or one display (monitor), one window (window: part of its title or process name, or an hwnd from list_windows; a window is drawn by itself, so other windows covering it do not show), or a desktop rectangle (region). The mouse pointer is left out unless include_cursor. The image is scaled so its longest side is at most max_size; the text part gives the scale and the desktop rectangle shown, so a point (ix, iy) in the image is at desktop (source.x + ix / scale, source.y + iy / scale) in physical pixels.","inputSchema":{"type":"object","properties":{"monitor":{"type":"integer","minimum":0,"description":"display number from list_monitors; 0 = the one with the foreground window"},"window":{"type":"string","description":"a window: part of its title or process name (the front-most match), \"foreground\", or an hwnd like 0x1234"},"region":{"type":"object","properties":{"x":{"type":"integer"},"y":{"type":"integer"},"width":{"type":"integer"},"height":{"type":"integer"}},"required":["x","y","width","height"],"description":"a desktop rectangle in physical pixels"},"include_cursor":{"type":"boolean","default":false},"max_size":{"type":"integer","default":1568,"description":"longest side in pixels; 0 = full size"},"format":{"type":"string","enum":["png","jpeg"],"default":"png"},"save_path":{"type":"string","description":"also write the image to this file"},"return_image":{"type":"boolean","default":true,"description":"false: only save it (save_path) and describe it"}}},"annotations":{"title":"Screenshot","readOnlyHint":true}},
{"name":"list_monitors","description":"The displays: number (as used by screenshot and start_recording), desktop rectangle in physical pixels, scaling, which is primary and which holds the foreground window.","inputSchema":{"type":"object","properties":{}},"annotations":{"title":"List displays","readOnlyHint":true}},
{"name":"list_windows","description":"Visible windows with a title, front to back: hwnd, title, process, rectangle (physical pixels), display, minimized, foreground.","inputSchema":{"type":"object","properties":{"filter":{"type":"string","description":"only windows whose title or process contains this (any case)"},"limit":{"type":"integer","default":60}}},"annotations":{"title":"List windows","readOnlyHint":true}},
{"name":"start_recording","description":"Starts recording one display as a video without the mouse pointer, with the pointer's path, clicks (a lossless PNG at each), the UI element under each click and optionally the computer's sound and the microphone, all on one time line. A small KairoCap panel shows on screen while recording (it is never in the video), and the person can stop it there. Ask the person before recording their screen.","inputSchema":{"type":"object","properties":{"monitor":{"type":"integer","minimum":0,"description":"display number from list_monitors; 0 = the one with the foreground window"},"audio":{"type":"boolean","default":false,"description":"record the computer's sound and the microphone"},"keyboard_activity":{"type":"boolean","description":"log when keys are pressed (never which key) and the focused element, for zooming in on typing"},"quality":{"type":"string","enum":["standard","high","lossless"],"description":"standard = H.264, high = HEVC (default, sharp at 2x zoom), lossless = HEVC constant quality (large)"}}},"annotations":{"title":"Start recording"}},
{"name":"pause_recording","description":"Pauses the recording: no picture, sound or events until resume_recording.","inputSchema":{"type":"object","properties":{}},"annotations":{"title":"Pause recording"}},
{"name":"resume_recording","description":"Resumes a paused recording (a new video file starts).","inputSchema":{"type":"object","properties":{}},"annotations":{"title":"Resume recording"}},
{"name":"stop_recording","description":"Stops the recording and waits until every file is written; returns the session folder and what is in it. Then polish makes the edited video, and session_summary lists the clicks.","inputSchema":{"type":"object","properties":{}},"annotations":{"title":"Stop recording"}},
{"name":"recording_status","description":"Whether KairoCap is recording, paused, saving or idle, for how long, the session folder, frames, click snapshots and audio.","inputSchema":{"type":"object","properties":{}},"annotations":{"title":"Recording status","readOnlyHint":true}},
{"name":"polish","description":"Turns a recorded session into a finished video with KairoFrame: smooth zoom on each click (on the clicked control), a redrawn smooth cursor with click ripples, idle parts cut or sped up, mouse-only start and end trimmed, sound kept in sync. Writes index.html (the KairoFrame project) and polished.mp4 in the session folder. Takes about as long as the recording or more; sends progress notifications when the call carries a progress token.","inputSchema":{"type":"object","properties":{"session":{"type":"string","description":"session folder (full path or its name); default: the one just recorded, else the newest"},"zoom":{"type":"number","minimum":0,"maximum":4,"description":"zoom on clicks, 0 = no zoom (default from kairocap.ini, 2)"},"idle":{"type":"string","enum":["auto","speed","cut","off"],"description":"idle parts: auto = cut if the screen is still, else speed up"},"width":{"type":"integer","description":"output width in pixels (never upscaled; default 1920)"},"quality":{"type":"string","enum":["draft","standard","high"]},"render":{"type":"boolean","default":true,"description":"false: only write index.html"}}},"annotations":{"title":"Polish a recording"}},
{"name":"list_sessions","description":"Recorded sessions, newest first: folder, start time, length, clicks, whether polished.mp4 exists.","inputSchema":{"type":"object","properties":{"limit":{"type":"integer","default":20}}},"annotations":{"title":"List recordings","readOnlyHint":true}},
{"name":"session_summary","description":"What a recorded session holds: length, the display, video and audio files, polished.mp4, and each click with its time, position on the recorded display, window, the UI element clicked (name and type) and the lossless PNG taken at it.","inputSchema":{"type":"object","properties":{"session":{"type":"string","description":"session folder (full path or its name); default: the one just recorded, else the newest"},"limit":{"type":"integer","default":50,"description":"at most this many clicks"}}},"annotations":{"title":"Summarize a recording","readOnlyHint":true}}
])JSON";

std::string ToolScreenshot(const JVal& a) {
  ShotRequest req;
  req.monitor = std::max(0, ArgInt(a, "monitor", 0));
  req.cursor = ArgBool(a, "include_cursor", false);
  req.maxSize = std::max(0, ArgInt(a, "max_size", 1568));
  req.jpeg = ArgStr(a, "format") == "jpeg" || ArgStr(a, "format") == "jpg";
  const std::string win = ArgStr(a, "window");
  if (!win.empty()) {
    if (win == "foreground" || win == "active") {
      req.window = GetForegroundWindow();
    } else if (win.size() > 2 && win[0] == '0' && (win[1] == 'x' || win[1] == 'X')) {
      req.window = reinterpret_cast<HWND>(static_cast<uintptr_t>(strtoull(win.c_str() + 2, nullptr, 16)));
    } else {
      const std::wstring want = Lower(FromUtf8(win));
      for (const auto& w : ListWindows())
        if (!w.minimized && (Lower(w.title).find(want) != std::wstring::npos || Lower(w.process).find(want) != std::wstring::npos)) {
          req.window = w.hwnd;
          break;
        }
    }
    if (!req.window) return TextResult("No visible window matches \"" + win + "\" (list_windows shows them).", true);
  } else if (a["region"].type == JVal::kObj) {
    const JVal& r = a["region"];
    req.hasRegion = true;
    req.region = {static_cast<LONG>(r["x"].Num()), static_cast<LONG>(r["y"].Num()),
                  static_cast<LONG>(r["x"].Num() + r["width"].Num()), static_cast<LONG>(r["y"].Num() + r["height"].Num())};
  }
  Shot shot;
  std::string err;
  if (!TakeShot(req, &shot, &err)) return TextResult("Screenshot failed: " + err, true);
  std::string saved;
  const std::string path = ArgStr(a, "save_path");
  if (!path.empty()) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, FromUtf8(path).c_str(), L"wb") != 0 || !f) return TextResult("Cannot write " + path, true);
    fwrite(shot.bytes.data(), 1, shot.bytes.size(), f);
    fclose(f);
    saved = path;
  }
  JObj info;
  info.Num("width", shot.width).Num("height", shot.height).Str("scale", Fixed(shot.scale, 4)).Raw("source", RectObj(shot.source))
      .Str("captured", shot.how).Num("bytes", static_cast<int64_t>(shot.bytes.size()));
  if (!saved.empty()) info.Str("saved", saved);
  if (shot.blank)
    info.Str("warning", "the image is all black: the screen could not be read (a locked screen, or a remote session "
                        "that is disconnected). A single window can often still be captured with window.");
  std::string content = "[";
  if (ArgBool(a, "return_image", true))
    content += "{\"type\":\"image\",\"data\":\"" + Base64(shot.bytes) + "\",\"mimeType\":\"" + shot.mime + "\"},";
  content += "{\"type\":\"text\",\"text\":" + JsonQuote(info.Done()) + "}]";
  return "{\"content\":" + content + "}";
}

std::string ToolListMonitors() {
  HWND fg = GetForegroundWindow();
  RECT fr{};
  if (fg) GetWindowRect(fg, &fr);
  const POINT mid = {(fr.left + fr.right) / 2, (fr.top + fr.bottom) / 2};
  std::string arr = "[";
  for (const auto& m : ListMonitors()) {
    if (arr.size() > 1) arr += ',';
    arr += JObj()
               .Num("monitor", m.index)
               .Raw("rect", RectObj(m.rect))
               .Bool("primary", m.primary)
               .Num("scale_percent", MulDiv(m.dpi, 100, 96))
               .Bool("has_foreground_window", fg && PtInRect(&m.rect, mid))
               .Str("device", m.device)
               .Done();
  }
  return TextResult(arr + "]");
}

std::string ToolListWindows(const JVal& a) {
  const std::wstring want = Lower(FromUtf8(ArgStr(a, "filter")));
  const int limit = std::max(1, ArgInt(a, "limit", 60));
  std::string arr = "[";
  int n = 0;
  for (const auto& w : ListWindows()) {
    if (!want.empty() && Lower(w.title).find(want) == std::wstring::npos && Lower(w.process).find(want) == std::wstring::npos) continue;
    if (n++ >= limit) break;
    if (arr.size() > 1) arr += ',';
    arr += JObj()
               .Str("hwnd", HwndStr(w.hwnd))
               .Str("title", w.title)
               .Str("process", w.process)
               .Num("pid", w.pid)
               .Raw("rect", RectObj(w.rect))
               .Num("monitor", w.monitor)
               .Bool("minimized", w.minimized)
               .Bool("foreground", w.foreground)
               .Done();
  }
  return TextResult(arr + "]");
}

std::string ToolStart(const JVal& a, const Config& base) {
  Recorder* rec = g_host->rec;
  if (!rec) return TextResult(kNoRecorder, true);
  const std::string quality = ArgStr(a, "quality");
  if (!quality.empty() && quality != "standard" && quality != "high" && quality != "lossless")
    return TextResult("quality: standard, high or lossless", true);
  const int monitor = std::max(0, ArgInt(a, "monitor", base.recordMonitor));
  if (monitor > 0 && monitor > static_cast<int>(ListMonitors().size()))
    return TextResult("No display " + std::to_string(monitor) + " (list_monitors shows them).", true);
  std::string err;
  g_host->onUi([&] {
    const RecStats s = rec->Stats();
    if (s.state != RecState::Idle) {
      err = std::string("Already ") + StateName(s.state) + "; stop_recording first.";
      return;
    }
    rec->Configure([&](Config& c) {
      c.recordMonitor = monitor;
      c.videoQuality = quality.empty() ? base.videoQuality : quality;
      c.keyboardActivity = ArgBool(a, "keyboard_activity", base.keyboardActivity);
    });
    if (!g_host->prepare()) {
      err = "Could not install the mouse hooks.";
      return;
    }
    rec->SetAudio(ArgBool(a, "audio", false));
    std::wstring werr;
    if (!rec->Start(&werr)) err = "Could not start: " + ToUtf8(werr);
  });
  if (!err.empty()) return TextResult(err, true);
  return TextResult(StatusJson(rec->Stats()));
}

std::string ToolPauseResume(bool pause) {
  Recorder* rec = g_host->rec;
  if (!rec) return TextResult(kNoRecorder, true);
  std::string err;
  g_host->onUi([&] {
    const RecState st = rec->Stats().state;
    if (pause && st == RecState::Running) rec->Pause();
    else if (!pause && st == RecState::Paused) rec->Resume();
    else err = std::string("Cannot ") + (pause ? "pause" : "resume") + " while " + StateName(st) + ".";
  });
  if (!err.empty()) return TextResult(err, true);
  return TextResult(StatusJson(rec->Stats()));
}

std::string ToolStop() {
  Recorder* rec = g_host->rec;
  if (!rec) return TextResult(kNoRecorder, true);
  std::string err;
  g_host->onUi([&] {
    const RecState st = rec->Stats().state;
    if (st == RecState::Idle) err = "Not recording.";
    else if (st != RecState::Stopping) rec->StopAsync(g_host->panel, g_host->stoppedMsg);
  });
  if (!err.empty()) return TextResult(err, true);
  for (int i = 0; i < 6000 && rec->Stats().state != RecState::Idle; ++i) Sleep(100);  // the files are written
  const RecStats s = rec->Stats();
  if (s.state != RecState::Idle) return TextResult("Still saving after 10 minutes: " + StatusJson(s), true);
  return TextResult(StatusJson(s));
}

std::string ToolPolish(const JVal& a, const std::string& progressToken) {
  const std::wstring dir = ResolveSession(ArgStr(a, "session"));
  if (dir.empty()) return TextResult("No such session (list_sessions shows them).", true);
  if (g_host->rec) {
    const RecStats s = g_host->rec->Stats();
    if (s.state != RecState::Idle && Lower(s.sessionDir) == Lower(dir))
      return TextResult("That session is still being recorded; stop_recording first.", true);
  }
  PolishOptions o = LoadPolishOptions();
  if (a["zoom"].type == JVal::kNum) {
    const double z = a["zoom"].n;
    o.autoZoom = z >= 1.01;
    if (o.autoZoom) o.zoom = std::clamp(z, 1.0, 4.0);
  }
  const std::string idle = ArgStr(a, "idle");
  if (!idle.empty()) o.idleMode = idle;
  if (ArgInt(a, "width", 0) > 0) o.outputWidth = std::max(320, ArgInt(a, "width", 0));
  const std::string q = ArgStr(a, "quality");
  if (!q.empty()) o.quality = q;
  o.render = ArgBool(a, "render", true);
  if (!g_host->beginPolish()) return TextResult("A polish is already running.", true);
  PolishResult r = Polish(dir, o, [&](const std::wstring& step) {
    g_host->polishStatus(L"成片：" + step);
    if (!progressToken.empty())
      Send("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\",\"params\":{\"progressToken\":" + progressToken +
           ",\"progress\":" + std::to_string(++g_progressSeq) + ",\"message\":" + JsonQuote(ToUtf8(step)) + "}}");
  });
  g_host->endPolish(r.ok ? (r.rendered ? L"成片完成 → polished.mp4" : L"已生成 index.html") : L"成片失败：" + FromUtf8(r.error));
  const std::string json = JObj()
                               .Bool("ok", r.ok)
                               .Bool("rendered", r.rendered)
                               .Str("video", r.video)
                               .Str("project", r.project)
                               .Str("source_seconds", Fixed(r.sourceSeconds, 1))
                               .Str("output_seconds", Fixed(r.outputSeconds, 1))
                               .Str("render_seconds", Fixed(r.renderSeconds, 1))
                               .Num("zoom_shots", r.zoomShots)
                               .Num("cuts", r.cuts)
                               .Num("speed_ups", r.speedUps)
                               .Str("error", r.error)
                               .Done();
  return TextResult(json, !r.ok);
}

std::string ToolListSessions(const JVal& a) {
  const int limit = std::max(1, ArgInt(a, "limit", 20));
  const std::wstring out = OutputDir();
  std::vector<std::wstring> names;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((out + L"\\session_*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) names.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  std::sort(names.rbegin(), names.rend());  // session_YYYYMMDD_HHMMSS: newest first
  std::string arr = "[";
  for (int i = 0; i < static_cast<int>(names.size()) && i < limit; ++i) {
    const std::wstring dir = out + L"\\" + names[i];
    JVal meta;
    ParseJson(ReadAll(dir + L"\\session.json"), &meta);
    if (arr.size() > 1) arr += ',';
    JObj o;
    o.Str("session", names[i]).Str("path", dir).Str("started", meta["start_local"].Str());
    if (!meta["end"].IsNull()) {
      o.Str("seconds", Fixed(meta["end"]["video_seconds_x1000"].Num() / 1e6, 1))
          .Num("click_snapshots", static_cast<int64_t>(meta["end"]["snapshots"].Num()));
    } else {
      o.Bool("unfinished", true);
    }
    o.Bool("polished", Exists(dir + L"\\polished.mp4"));
    arr += o.Done();
  }
  return TextResult(JObj().Str("folder", out).Num("sessions", static_cast<int64_t>(names.size())).Raw("newest", arr + "]").Done());
}

std::string ToolSessionSummary(const JVal& a) {
  const std::wstring dir = ResolveSession(ArgStr(a, "session"));
  if (dir.empty()) return TextResult("No such session (list_sessions shows them).", true);
  const int limit = std::max(0, ArgInt(a, "limit", 50));
  JVal meta;
  ParseJson(ReadAll(dir + L"\\session.json"), &meta);
  // the clicks, their UI elements and snapshots, matched by event id
  struct Click {
    int64_t id;
    std::string json;  // without its closing brace
  };
  std::vector<Click> clicks;
  std::map<int64_t, std::string> elements, snaps;
  int keys = 0, wheels = 0, totalClicks = 0;
  const std::string events = ReadAll(dir + L"\\events.jsonl");
  for (size_t p = 0; p < events.size();) {
    size_t e = events.find('\n', p);
    if (e == std::string::npos) e = events.size();
    const std::string line = events.substr(p, e - p);
    p = e + 1;
    if (line.find("\"type\":\"down\"") == std::string::npos && line.find("\"type\":\"element\"") == std::string::npos &&
        line.find("\"type\":\"key_down\"") == std::string::npos && line.find("\"type\":\"wheel\"") == std::string::npos)
      continue;
    JVal j;
    if (!ParseJson(line, &j)) continue;
    const std::string type = j["type"].Str();
    if (type == "key_down") ++keys;
    else if (type == "wheel") ++wheels;
    else if (type == "element") {
      const JVal& el = j["uia"]["element"];
      elements[static_cast<int64_t>(j["uia"]["event_id"].Num(-1))] =
          JObj().Str("name", el["name"].Str()).Str("type", el["control_type"].Str()).Str("automation_id", el["automation_id"].Str()).Done();
    } else if (type == "down") {
      ++totalClicks;
      if (static_cast<int>(clicks.size()) >= limit) continue;
      const JVal& w = j["window"];
      JObj c;
      c.Str("t", Fixed(j["t_us"].Num() / 1e6, 2))
          .Str("button", j["button"].Str())
          .Num("x", static_cast<int64_t>(j["mx"].Num()))
          .Num("y", static_cast<int64_t>(j["my"].Num()))
          .Bool("on_recorded_display", j["on_recorded_monitor"].Bool(true))
          .Str("window", w["title"].Str())
          .Str("process", w["process"].Str());
      std::string s = c.Done();
      s.pop_back();
      clicks.push_back({static_cast<int64_t>(j["id"].Num(-1)), s});
    }
  }
  const std::string snapLines = ReadAll(dir + L"\\snapshots.jsonl");
  for (size_t p = 0; p < snapLines.size();) {
    size_t e = snapLines.find('\n', p);
    if (e == std::string::npos) e = snapLines.size();
    JVal j;
    if (ParseJson(snapLines.substr(p, e - p), &j) && j["trigger"].Str().find("_down") != std::string::npos) {
      const std::string file = j["duplicate_of"].Str().empty() ? j["file"].Str() : j["duplicate_of"].Str();
      snaps.emplace(static_cast<int64_t>(j["event_id"].Num(-1)), file);
    }
    p = e + 1;
  }
  std::string arr = "[";
  for (const auto& c : clicks) {
    if (arr.size() > 1) arr += ',';
    arr += c.json;
    auto el = elements.find(c.id);
    if (el != elements.end()) arr += ",\"element\":" + el->second;
    auto sn = snaps.find(c.id);
    if (sn != snaps.end()) arr += ",\"snapshot\":" + JsonQuote(ToUtf8(dir) + "\\" + sn->second);
    arr += "}";
  }
  arr += "]";
  // the recorded display, the files
  std::string display = "null";
  const JVal& mons = meta["monitors"];
  for (size_t i = 0; i < mons.Size(); ++i)
    if (mons.At(i)["recorded"].Bool()) {
      const JVal& m = mons.At(i);
      display = JObj().Num("monitor", static_cast<int64_t>(m["display"].Num())).Num("width", static_cast<int64_t>(m["width"].Num()))
                    .Num("height", static_cast<int64_t>(m["height"].Num())).Done();
    }
  auto files = [&](const std::wstring& sub, const wchar_t* pattern) {
    std::string list = "[";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\" + sub + L"\\" + pattern).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (list.size() > 1) list += ',';
        list += JsonQuote(ToUtf8(sub + L"/" + fd.cFileName));
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
    return list + "]";
  };
  JObj o;
  o.Str("session", dir).Str("started", meta["start_local"].Str());
  if (!meta["end"].IsNull()) o.Str("seconds", Fixed(meta["end"]["video_seconds_x1000"].Num() / 1e6, 1));
  else o.Bool("unfinished", true);
  o.Raw("display", display)
      .Str("coordinates", "x, y: physical pixels on the recorded display (0,0 = its top left), as in the video")
      .Raw("videos", files(L"video", L"*.mp4"))
      .Raw("audio", files(L"audio", L"*.wav"))
      .Num("clicks", totalClicks)
      .Num("wheel_events", wheels)
      .Num("key_presses", keys);
  if (Exists(dir + L"\\polished.mp4")) o.Str("polished", dir + L"\\polished.mp4");
  JVal pj;
  if (ParseJson(ReadAll(dir + L"\\polish.json"), &pj)) o.Raw("polish", ReadAll(dir + L"\\polish.json"));
  o.Raw("click_list", arr);
  return TextResult(o.Done());
}

// ------------------------------------------------------------------ the protocol

void HandleCall(const std::string& id, const JVal& params, const Config& base) {
  const std::string name = params["name"].Str();
  const JVal& a = params["arguments"];
  const std::string token = params["_meta"]["progressToken"].IsNull() ? std::string() : RawJson(params["_meta"]["progressToken"]);
  std::string result;
  if (name == "screenshot") result = ToolScreenshot(a);
  else if (name == "list_monitors") result = ToolListMonitors();
  else if (name == "list_windows") result = ToolListWindows(a);
  else if (name == "start_recording") result = ToolStart(a, base);
  else if (name == "pause_recording") result = ToolPauseResume(true);
  else if (name == "resume_recording") result = ToolPauseResume(false);
  else if (name == "stop_recording") result = ToolStop();
  else if (name == "recording_status") result = g_host->rec ? TextResult(StatusJson(g_host->rec->Stats())) : TextResult(kNoRecorder, true);
  else if (name == "polish") result = ToolPolish(a, token);
  else if (name == "list_sessions") result = ToolListSessions(a);
  else if (name == "session_summary") result = ToolSessionSummary(a);
  else {
    ReplyError(id, -32602, "unknown tool: " + name);
    return;
  }
  Reply(id, result);
}

const char* kInstructions =
    "KairoCap takes screenshots of Windows displays and windows, and records the screen as a cursor-less video "
    "together with every click (with the UI element clicked and a lossless PNG), so that polish can make an edited "
    "video with zoom on the clicks. Coordinates are physical pixels. Ask the person before recording their screen; a "
    "small KairoCap panel is visible while it records, and they can stop it there.";

}  // namespace

void McpServe(const McpHost& host) {
  g_host = &host;
  g_out = GetStdHandle(STD_OUTPUT_HANDLE);
  HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
  const Config base = host.rec ? host.rec->config() : LoadConfig();
  std::vector<std::thread> calls;
  std::string buf;
  char chunk[65536];
  DWORD n = 0;
  bool open = in != INVALID_HANDLE_VALUE && in != nullptr;
  while (open) {
    if (!ReadFile(in, chunk, sizeof(chunk), &n, nullptr) || n == 0) break;
    buf.append(chunk, n);
    for (size_t nl; (nl = buf.find('\n')) != std::string::npos;) {
      std::string line = buf.substr(0, nl);
      buf.erase(0, nl + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.find_first_not_of(" \t") == std::string::npos) continue;
      JVal msg;
      if (!ParseJson(line, &msg) || msg.type != JVal::kObj) {
        ReplyError("null", -32700, "parse error");
        continue;
      }
      const std::string method = msg["method"].Str();
      const bool isRequest = !msg["id"].IsNull();
      const std::string id = RawJson(msg["id"]);
      if (method == "initialize") {
        static const char* versions[] = {"2025-06-18", "2025-03-26", "2024-11-05"};
        std::string v = versions[0];
        for (const char* x : versions)
          if (msg["params"]["protocolVersion"].Str() == x) v = x;
        Reply(id, JObj()
                      .Str("protocolVersion", v)
                      .Raw("capabilities", "{\"tools\":{\"listChanged\":false}}")
                      .Raw("serverInfo", "{\"name\":\"kairocap\",\"title\":\"KairoCap\",\"version\":\"0.2.0\"}")
                      .Str("instructions", kInstructions)
                      .Done());
      } else if (method == "tools/list") {
        std::string tools = kTools;  // one line: a message may not hold a line break
        tools.erase(std::remove(tools.begin(), tools.end(), '\n'), tools.end());
        Reply(id, "{\"tools\":" + tools + "}");
      } else if (method == "tools/call") {
        calls.emplace_back([id, params = msg["params"], &base] { HandleCall(id, params, base); });
      } else if (method == "ping") {
        Reply(id, "{}");
      } else if (isRequest) {
        ReplyError(id, -32601, "method not found: " + method);
      }  // notifications (initialized, cancelled ...) need no answer
    }
  }
  // stdin closed: the client is gone. Calls under way finish (a stop saves its files), then the window quits.
  for (auto& t : calls)
    if (t.joinable()) t.join();
  host.stopped();
}

}  // namespace sc
