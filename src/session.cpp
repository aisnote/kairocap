#include "session.h"

#include <shlobj.h>

namespace sc {
namespace {

SYSTEMTIME ToLocal(const FILETIME& utc) {
  SYSTEMTIME st, lt;
  FileTimeToSystemTime(&utc, &st);
  if (!SystemTimeToTzSpecificLocalTime(nullptr, &st, &lt)) lt = st;
  return lt;
}

std::string Iso(const SYSTEMTIME& t) {
  char b[40];
  snprintf(b, sizeof(b), "%04u-%02u-%02uT%02u:%02u:%02u.%03u", t.wYear, t.wMonth, t.wDay,
           t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
  return b;
}

bool WriteFileUtf8(const std::wstring& path, const std::string& data) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  DWORD w = 0;
  BOOL ok = WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &w, nullptr);
  CloseHandle(f);
  return ok && w == data.size();
}

}  // namespace

bool JsonlWriter::Open(const std::wstring& path) {
  std::lock_guard<std::mutex> l(m_);
  if (f_) fclose(f_);
  f_ = nullptr;
  if (_wfopen_s(&f_, path.c_str(), L"wb") != 0) f_ = nullptr;
  if (f_) setvbuf(f_, nullptr, _IOFBF, 1 << 20);
  return f_ != nullptr;
}

void JsonlWriter::Write(const std::string& line) {
  std::lock_guard<std::mutex> l(m_);
  if (!f_) return;
  fwrite(line.data(), 1, line.size(), f_);
  fputc('\n', f_);
}

void JsonlWriter::Flush() {
  std::lock_guard<std::mutex> l(m_);
  if (f_) fflush(f_);
}

void JsonlWriter::Close() {
  std::lock_guard<std::mutex> l(m_);
  if (f_) fclose(f_);
  f_ = nullptr;
}

bool Session::Open(const std::wstring& baseDir, const std::string& configJson,
                   const std::string& monitorsJson, std::wstring* err) {
  wchar_t full[MAX_PATH * 2];
  if (!GetFullPathNameW(baseDir.c_str(), ARRAYSIZE(full), full, nullptr)) {
    *err = L"输出目录无效: " + baseDir;
    return false;
  }
  int rc = SHCreateDirectoryExW(nullptr, full, nullptr);
  if (rc != ERROR_SUCCESS && rc != ERROR_ALREADY_EXISTS && rc != ERROR_FILE_EXISTS) {
    *err = std::wstring(L"无法创建输出目录: ") + full;
    return false;
  }

  GetSystemTimePreciseAsFileTime(&startFt_);
  startQpc = QpcNow();
  SYSTEMTIME lt = ToLocal(startFt_);
  wchar_t name[64];
  swprintf_s(name, L"session_%04u%02u%02u_%02u%02u%02u", lt.wYear, lt.wMonth, lt.wDay, lt.wHour,
             lt.wMinute, lt.wSecond);
  dir_ = std::wstring(full) + L"\\" + name;
  for (int i = 2; GetFileAttributesW(dir_.c_str()) != INVALID_FILE_ATTRIBUTES; ++i)
    dir_ = std::wstring(full) + L"\\" + name + L"_" + std::to_wstring(i);

  if (!CreateDirectoryW(dir_.c_str(), nullptr) ||
      !CreateDirectoryW((dir_ + L"\\clicks").c_str(), nullptr) ||
      !CreateDirectoryW((dir_ + L"\\cursors").c_str(), nullptr) ||
      !CreateDirectoryW((dir_ + L"\\video").c_str(), nullptr) ||
      !CreateDirectoryW((dir_ + L"\\audio").c_str(), nullptr)) {
    *err = L"无法创建会话目录: " + dir_;
    return false;
  }
  if (!events.Open(dir_ + L"\\events.jsonl") || !snapshots.Open(dir_ + L"\\snapshots.jsonl") ||
      !videoIndex.Open(dir_ + L"\\video_index.csv") || !cursors.Open(dir_ + L"\\cursors.jsonl")) {
    *err = L"无法创建日志文件: " + dir_;
    return false;
  }
  videoIndex.Write(kVideoIndexHeader);
  configJson_ = configJson;
  monitorsJson_ = monitorsJson;
  WriteMeta("");
  open_ = true;
  return true;
}

void Session::Close(const std::string& endJson) {
  if (!open_) return;
  events.Close();
  snapshots.Close();
  videoIndex.Close();
  cursors.Close();
  WriteMeta(endJson);
  open_ = false;
}

std::string Session::Wall(int64_t qpc) const {
  ULARGE_INTEGER u;
  u.LowPart = startFt_.dwLowDateTime;
  u.HighPart = startFt_.dwHighDateTime;
  u.QuadPart += RelUs(qpc) * 10;
  FILETIME ft;
  ft.dwLowDateTime = u.LowPart;
  ft.dwHighDateTime = u.HighPart;
  return Iso(ToLocal(ft));
}

void Session::WriteMeta(const std::string& endJson) {
  ULARGE_INTEGER u;
  u.LowPart = startFt_.dwLowDateTime;
  u.HighPart = startFt_.dwHighDateTime;
  const int64_t unixMs = (static_cast<int64_t>(u.QuadPart) - 116444736000000000LL) / 10000;

  JObj o;
  o.Str("format", "screencap-session")
      .Num("version", 1)
      .Str("start_local", Iso(ToLocal(startFt_)))
      .Num("start_unix_ms", unixMs)
      .Num("qpc_frequency", QpcFreq())
      .Str("time_base", "t_us fields = microseconds since session start (QueryPerformanceCounter)")
      .Str("coordinates", "physical screen pixels (per-monitor DPI aware); mx/my = relative to the frame's monitor")
      .Raw("config", configJson_)
      .Raw("monitors", monitorsJson_)
      .Raw("files", R"({"videos":"video/","video_index":"video_index.csv","snapshots":"snapshots.jsonl","snapshot_images":"clicks/","events":"events.jsonl","cursors":"cursors.jsonl","cursor_images":"cursors/","audio":"audio/"})");
  if (!endJson.empty()) o.Raw("end", endJson);
  std::string json = o.Done() + "\n";

  std::wstring tmp = dir_ + L"\\session.json.tmp", fin = dir_ + L"\\session.json";
  if (WriteFileUtf8(tmp, json)) MoveFileExW(tmp.c_str(), fin.c_str(), MOVEFILE_REPLACE_EXISTING);
}

}  // namespace sc
