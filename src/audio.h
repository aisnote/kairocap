#pragma once
#include "common.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace sc {

// type = audio_start | audio_stop | audio_error; qpc = the moment the event
// refers to (for audio_start: the time of the file's first sample).
using AudioLogFn = std::function<void(const char* type, int64_t qpc, const std::string& json)>;

struct AudioSourceConfig {
  std::string kind;          // "system" (loopback of the output device) or "mic"
  bool loopback = false;
  std::wstring deviceMatch;  // part of the device name; empty = Windows default device
  std::wstring dir;          // absolute path of <session>\audio
  int segment = 0;
  int64_t startQpc = 0;      // sample 0 of the first file is aligned to this time
};

// Records one WASAPI endpoint into 16-bit PCM WAV files, aligned to the QPC
// timeline: gaps (e.g. silence on the loopback device, where Windows sends no
// packets) are filled with silence using each packet's QPC timestamp, so
// sample n of a file is at audio_start.t_us + n / sample_rate.
class AudioSource {
 public:
  AudioSource(AudioSourceConfig cfg, AudioLogFn log);
  ~AudioSource();
  void Start();
  void Stop();  // finishes and closes the current file
  bool Recording() const { return recording_.load(); }
  std::string LastError() const;
  const std::string& Kind() const { return cfg_.kind; }

 private:
  void Run();
  void SetError(const std::string& e);

  AudioSourceConfig cfg_;
  AudioLogFn log_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> recording_{false};
  mutable std::mutex m_;
  std::string lastError_;
};

}  // namespace sc
