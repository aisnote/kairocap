#pragma once
#include "common.h"

#include <cstdio>
#include <mutex>

namespace sc {

// Append-only, thread-safe JSON-lines file.
class JsonlWriter {
 public:
  ~JsonlWriter() { Close(); }
  bool Open(const std::wstring& path);
  void Write(const std::string& line);
  void Flush();
  void Close();

 private:
  std::mutex m_;
  FILE* f_ = nullptr;
};

// One recording: a folder with session.json, frames/, cursors/ and the
// .jsonl logs. All timestamps are microseconds since startQpc.
class Session {
 public:
  static constexpr const char* kVideoIndexHeader =
      "t_us,segment,file,video_frame,pts_us,changed,present_t_us,dropped";
  bool Open(const std::wstring& baseDir, const std::string& configJson,
            const std::string& monitorsJson, std::wstring* err);
  void Close(const std::string& endJson);
  bool IsOpen() const { return open_; }

  int64_t RelUs(int64_t qpc) const { return QpcToUs(qpc - startQpc); }
  std::string Wall(int64_t qpc) const;  // local wall-clock time, ms precision
  const std::wstring& Dir() const { return dir_; }

  int64_t startQpc = 0;
  JsonlWriter events;      // events.jsonl     : every mouse / keyboard / control event
  JsonlWriter snapshots;   // snapshots.jsonl  : one record per click snapshot (clicks/*.png)
  JsonlWriter videoIndex;  // video_index.csv  : one line per video frame
  JsonlWriter cursors;     // cursors.jsonl    : cursor shapes (image + hotspot)

 private:
  void WriteMeta(const std::string& endJson);

  bool open_ = false;
  std::wstring dir_;
  FILETIME startFt_ = {};
  std::string configJson_, monitorsJson_;
};

}  // namespace sc
