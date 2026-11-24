#pragma once
#include "capture.h"

#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace sc {

using Microsoft::WRL::ComPtr;

// GPU -> CPU copy of a BGRA texture (staging texture is created/reused).
std::shared_ptr<Image> ReadTexture(ID3D11DeviceContext* ctx, ID3D11Texture2D* src,
                                   ComPtr<ID3D11Texture2D>& staging, int rotation);

// A pooled GPU texture wrapped in a Media Foundation sample. It can be reused
// once neither a queued job nor Media Foundation still references it.
struct VideoSurface {
  ComPtr<ID3D11Texture2D> tex;
  ComPtr<IMFSample> sample;
  ComPtr<IMFMediaBuffer> buffer;
  bool InUse() const;
};

struct VideoJob {
  std::shared_ptr<VideoSurface> surface;
  CaptureRequest req;
  int64_t presentQpc = 0;
  int64_t captureQpc = 0;
};

struct VideoWriterParams {
  std::wstring path;
  std::string relPath;
  int width = 0, height = 0, fps = 30, bitrate = 0;
  bool hevc = false;         // try HEVC first, then H.264
  bool qualityMode = false;  // constant quality rate control
  std::string quality;
  int monitorIndex = 0;
  ComPtr<IMFDXGIDeviceManager> manager;
  ComPtr<ID3D11DeviceContext> ctx;
  const FrameCallback* cb = nullptr;
  std::atomic<bool>* broken = nullptr;  // set when the encoder cannot be used
};

// Hardware H.264/HEVC encoder (Media Foundation sink writer fed with D3D11
// textures, so frames never leave the GPU). One writer = one MP4 file =
// one continuous segment on one monitor. If the encoder fails, the frame is
// read back and delivered as a PNG frame instead, so nothing is lost.
class VideoWriter {
 public:
  VideoWriter(VideoWriterParams p, int segment);
  ~VideoWriter();
  int Segment() const { return segment_; }
  void Push(VideoJob&& job);
  void Close();  // finish queued frames, finalize the file (asynchronously)
  bool Finished() const { return finished_.load(); }
  void Join();

 private:
  void Run();
  bool Open(std::string* why);
  bool OpenCodec(bool hevc, std::string* why);
  bool usedHevc_ = false;
  std::string rateControl_;

  VideoWriterParams p_;
  int segment_;
  ComPtr<IMFSinkWriter> writer_;
  DWORD stream_ = 0;
  std::string encoderName_;
  bool hardware_ = false;
  ComPtr<ID3D11Texture2D> staging_;

  std::mutex m_;
  std::condition_variable cv_;
  std::deque<VideoJob> q_;
  bool closing_ = false;
  std::atomic<bool> finished_{false};
  std::thread thread_;
};

}  // namespace sc
