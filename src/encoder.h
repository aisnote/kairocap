#pragma once
#include "common.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

namespace sc {

// A CPU copy of a captured surface. Pixels are BGRA, top-down, in the
// orientation of the source texture; `rotation` (DXGI_MODE_ROTATION) says how
// to turn it into the on-screen orientation. Rotation is applied at encode
// time so the capture thread only does a memcpy.
struct Image {
  int width = 0;
  int height = 0;
  int stride = 0;
  int rotation = 1;        // DXGI_MODE_ROTATION_IDENTITY
  bool keepAlpha = false;  // false: alpha ignored, saved as 24-bit PNG
  std::vector<uint8_t> pixels;

  bool Swapped() const { return rotation == 2 || rotation == 4; }
  int OutWidth() const { return Swapped() ? height : width; }
  int OutHeight() const { return Swapped() ? width : height; }
};

struct EncodeJob {
  std::shared_ptr<const Image> image;
  std::wstring path;
};

// Thread pool that writes PNG files with WIC, so capture never waits on disk.
class EncoderPool {
 public:
  ~EncoderPool() { Stop(); }
  void Start(int threads);
  void SetMaxQueueBytes(size_t bytes) { maxBytes_ = bytes; }
  void Submit(EncodeJob job);     // always queued (small images such as cursors)
  bool TrySubmit(EncodeJob job);  // false if the queue already holds too much memory
  size_t Pending() const { return pending_.load(); }
  uint64_t Failures() const { return failures_.load(); }
  void WaitIdle();
  void Stop();

 private:
  void Worker();

  std::mutex m_;
  std::condition_variable cv_;
  std::condition_variable idleCv_;
  std::deque<EncodeJob> q_;
  std::vector<std::thread> threads_;
  bool stop_ = false;
  size_t maxBytes_ = 0;      // 0 = unlimited
  size_t pendingBytes_ = 0;  // guarded by m_
  std::atomic<size_t> pending_{0};
  std::atomic<uint64_t> failures_{0};
};

}  // namespace sc
