#include "common.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>

namespace sc {
namespace {

int64_t InitFreq() {
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  return f.QuadPart;
}
const int64_t g_freq = InitFreq();

HANDLE MakeTimer() {
  HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                    TIMER_ALL_ACCESS);
  if (!h) h = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
  return h;
}

}  // namespace

int64_t QpcNow() {
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return c.QuadPart;
}
int64_t QpcFreq() { return g_freq; }
int64_t QpcToUs(int64_t t) {
  int64_t s = t / g_freq, r = t % g_freq;
  return s * 1000000 + r * 1000000 / g_freq;
}
int64_t MsToQpc(int64_t ms) { return ms * g_freq / 1000; }

void SleepUntilQpc(int64_t target) {
  thread_local HANDLE timer = MakeTimer();
  for (;;) {
    int64_t remainUs = QpcToUs(target - QpcNow());
    if (remainUs <= 0) return;
    if (remainUs > 1500) {
      int64_t waitUs = remainUs - 1000;
      if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -waitUs * 10;  // 100ns units, relative
        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        WaitForSingleObject(timer, INFINITE);
      } else {
        Sleep(static_cast<DWORD>(waitUs / 1000));
      }
    } else if (remainUs > 200) {
      SwitchToThread();
    } else {
      YieldProcessor();
    }
  }
}

std::wstring ExeDir() {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(nullptr, buf, ARRAYSIZE(buf));
  std::wstring p(buf, n);
  size_t slash = p.find_last_of(L"\\/");
  return slash == std::wstring::npos ? L"." : p.substr(0, slash);
}

std::wstring IniPath() {
  const std::wstring ini = ExeDir() + L"\\kairocap.ini";
  // The settings of the program's earlier name (ScreenCap) carry over.
  if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) MoveFileW((ExeDir() + L"\\screencap.ini").c_str(), ini.c_str());
  return ini;
}

std::string ToUtf8(const std::wstring& w) {
  if (w.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
  return s;
}

std::wstring FromUtf8(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}

std::string JsonQuote(const std::string& s) {
  std::string o;
  o.reserve(s.size() + 2);
  o += '"';
  for (unsigned char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (c < 0x20) {
          char b[8];
          snprintf(b, sizeof(b), "\\u%04x", c);
          o += b;
        } else {
          o += static_cast<char>(c);
        }
    }
  }
  o += '"';
  return o;
}

std::string HexStr(uint64_t v) {
  char b[24];
  snprintf(b, sizeof(b), "0x%llx", static_cast<unsigned long long>(v));
  return b;
}

std::string RectJson(const RECT& r) {
  return "[" + std::to_string(r.left) + "," + std::to_string(r.top) + "," +
         std::to_string(r.right) + "," + std::to_string(r.bottom) + "]";
}

Config LoadConfig() {
  Config c;
  std::wstring ini = IniPath();
  if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
    // Create as UTF-16 so the profile API keeps non-ASCII paths intact.
    HANDLE f = CreateFileW(ini.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
      const wchar_t bom = 0xFEFF;
      DWORD written;
      WriteFile(f, &bom, sizeof(bom), &written, nullptr);
      CloseHandle(f);
    }
  }
  // Keys of older versions that no longer apply.
  for (const wchar_t* old : {L"ContinuousFps", L"WheelIdleMs", L"VideoCodec"})
    WritePrivateProfileStringW(L"capture", old, nullptr, ini.c_str());
  // Add any key that is missing (new file, or an ini from an older version).
  static const wchar_t* const kDefaults[][2] = {
      {L"VideoFps", L"30"},           {L"VideoQuality", L"high"},  {L"VideoCodecForce", L""},
      {L"VideoBitrateMbps", L"0"},    {L"ChunkMinutes", L"5"},     {L"RecordMonitor", L"0"},
      {L"Snapshots", L"1"},           {L"DownDelayMs", L"0"},      {L"UpDelayMs", L"100"},
      {L"FreshFrameGraceMs", L"50"},  {L"EncoderThreads", L"0"},   {L"MaxEncodeQueueMB", L"2048"},
      {L"RecordMouseMove", L"1"},     {L"UiaElements", L"1"},      {L"KeyboardActivity", L"0"},
      {L"AudioSystem", L"1"},         {L"AudioMic", L"1"},         {L"AudioSystemDevice", L""},
      {L"AudioMicDevice", L""},       {L"OutputDir", L""}};
  for (const auto& kv : kDefaults) {
    wchar_t probe[8];
    GetPrivateProfileStringW(L"capture", kv[0], L"\x01", probe, ARRAYSIZE(probe), ini.c_str());
    if (probe[0] == L'\x01') WritePrivateProfileStringW(L"capture", kv[0], kv[1], ini.c_str());
  }
  auto g = [&](const wchar_t* k, int def, int lo, int hi) {
    int v = static_cast<int>(GetPrivateProfileIntW(L"capture", k, def, ini.c_str()));
    return std::clamp(v, lo, hi);
  };
  wchar_t buf[MAX_PATH * 2] = {};
  auto str = [&](const wchar_t* k) {
    GetPrivateProfileStringW(L"capture", k, L"", buf, ARRAYSIZE(buf), ini.c_str());
    return std::wstring(buf);
  };
  auto lower = [](std::wstring w) {
    for (auto& ch : w) ch = static_cast<wchar_t>(towlower(ch));
    return w;
  };
  c.videoFps = g(L"VideoFps", 30, 1, 120);
  const std::wstring q = lower(str(L"VideoQuality"));
  c.videoQuality = q == L"standard" ? "standard" : q == L"lossless" ? "lossless" : "high";
  const std::wstring fc = lower(str(L"VideoCodecForce"));
  c.videoCodecForce = (fc == L"hevc" || fc == L"h265") ? "hevc" : (fc == L"h264" || fc == L"avc") ? "h264" : "";
  c.videoBitrateMbps = g(L"VideoBitrateMbps", 0, 0, 400);
  c.chunkSeconds = g(L"ChunkMinutes", 5, 1, 240) * 60;
  c.recordMonitor = g(L"RecordMonitor", 0, 0, 16);
  c.snapshots = g(L"Snapshots", 1, 0, 1) != 0;
  c.downDelayMs = g(L"DownDelayMs", c.downDelayMs, 0, 5000);
  c.upDelayMs = g(L"UpDelayMs", c.upDelayMs, 0, 5000);
  c.freshGraceMs = g(L"FreshFrameGraceMs", c.freshGraceMs, 0, 2000);
  c.encoderThreads = g(L"EncoderThreads", c.encoderThreads, 0, 32);
  c.maxEncodeQueueMB = g(L"MaxEncodeQueueMB", 2048, 128, 65536);
  c.recordMoves = g(L"RecordMouseMove", 1, 0, 1) != 0;
  c.uiaElements = g(L"UiaElements", 1, 0, 1) != 0;
  c.keyboardActivity = g(L"KeyboardActivity", 0, 0, 1) != 0;
  c.audioSystem = g(L"AudioSystem", 1, 0, 1) != 0;
  c.audioMic = g(L"AudioMic", 1, 0, 1) != 0;
  c.audioSystemDevice = str(L"AudioSystemDevice");
  c.audioMicDevice = str(L"AudioMicDevice");
  c.outputDir = str(L"OutputDir");
  if (c.outputDir.empty()) c.outputDir = ExeDir() + L"\\captures";
  return c;
}

std::string ConfigToJson(const Config& c) {
  return JObj()
      .Num("video_fps", c.videoFps)
      .Str("video_quality", c.videoQuality)
      .Str("video_codec_force", c.videoCodecForce)
      .Num("video_bitrate_mbps", c.videoBitrateMbps)
      .Num("chunk_seconds", c.chunkSeconds)
      .Num("record_monitor", c.recordMonitor)
      .Bool("snapshots", c.snapshots)
      .Num("down_delay_ms", c.downDelayMs)
      .Num("up_delay_ms", c.upDelayMs)
      .Num("fresh_frame_grace_ms", c.freshGraceMs)
      .Num("encoder_threads", c.encoderThreads)
      .Num("max_encode_queue_mb", c.maxEncodeQueueMB)
      .Bool("record_mouse_move", c.recordMoves)
      .Bool("uia_elements", c.uiaElements)
      .Bool("keyboard_activity", c.keyboardActivity)
      .Bool("audio_system", c.audioSystem)
      .Bool("audio_mic", c.audioMic)
      .Str("audio_system_device", c.audioSystemDevice)
      .Str("audio_mic_device", c.audioMicDevice)
      .Str("output_dir", c.outputDir)
      .Done();
}

}  // namespace sc
