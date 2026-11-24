#include "encoder.h"

#include <wincodec.h>
#include <wrl/client.h>

#include <cstring>

using Microsoft::WRL::ComPtr;

namespace sc {
namespace {

// Converts the source BGRA image into packed output rows (BGR or BGRA),
// applying the monitor rotation.
void Convert(const Image& im, std::vector<uint8_t>& out, int bpp) {
  const int w = im.width, h = im.height;
  const int ow = im.OutWidth(), oh = im.OutHeight();
  out.resize(static_cast<size_t>(ow) * oh * bpp);
  const uint8_t* src = im.pixels.data();
  for (int y = 0; y < oh; ++y) {
    uint8_t* d = out.data() + static_cast<size_t>(y) * ow * bpp;
    if (im.rotation <= 1) {  // identity / unspecified: straight row copy
      const uint8_t* s = src + static_cast<size_t>(y) * im.stride;
      if (bpp == 4) {
        memcpy(d, s, static_cast<size_t>(w) * 4);
      } else {
        for (int x = 0; x < w; ++x, s += 4, d += 3) {
          d[0] = s[0];
          d[1] = s[1];
          d[2] = s[2];
        }
      }
      continue;
    }
    for (int x = 0; x < ow; ++x, d += bpp) {
      int sx, sy;
      switch (im.rotation) {
        case 2:  // ROTATE90
          sx = y;
          sy = h - 1 - x;
          break;
        case 3:  // ROTATE180
          sx = w - 1 - x;
          sy = h - 1 - y;
          break;
        default:  // ROTATE270
          sx = w - 1 - y;
          sy = x;
          break;
      }
      const uint8_t* s = src + static_cast<size_t>(sy) * im.stride + static_cast<size_t>(sx) * 4;
      d[0] = s[0];
      d[1] = s[1];
      d[2] = s[2];
      if (bpp == 4) d[3] = s[3];
    }
  }
}

bool EncodePng(IWICImagingFactory* factory, const Image& im, const std::wstring& path) {
  const int bpp = im.keepAlpha ? 4 : 3;
  const UINT ow = im.OutWidth(), oh = im.OutHeight();
  std::vector<uint8_t> buf;
  Convert(im, buf, bpp);
  const UINT stride = ow * bpp;

  ComPtr<IWICStream> stream;
  ComPtr<IWICBitmapEncoder> enc;
  ComPtr<IWICBitmapFrameEncode> frame;
  ComPtr<IPropertyBag2> props;
  if (FAILED(factory->CreateStream(&stream))) return false;
  if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
  if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return false;
  if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;
  if (FAILED(enc->CreateNewFrame(&frame, &props))) return false;
  {
    // "Sub" filter: much faster than adaptive, still compresses screen content well.
    PROPBAG2 opt = {};
    opt.pstrName = const_cast<LPOLESTR>(L"FilterOption");
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_UI1;
    v.bVal = WICPngFilterSub;
    props->Write(1, &opt, &v);
  }
  if (FAILED(frame->Initialize(props.Get()))) return false;
  if (FAILED(frame->SetSize(ow, oh))) return false;
  WICPixelFormatGUID want = bpp == 4 ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
  WICPixelFormatGUID pf = want;
  if (FAILED(frame->SetPixelFormat(&pf)) || pf != want) return false;
  if (FAILED(frame->WritePixels(oh, stride, stride * oh, buf.data()))) return false;
  if (FAILED(frame->Commit())) return false;
  return SUCCEEDED(enc->Commit());
}

}  // namespace

void EncoderPool::Start(int threads) {
  if (!threads_.empty()) return;
  stop_ = false;
  for (int i = 0; i < threads; ++i) threads_.emplace_back(&EncoderPool::Worker, this);
}

namespace {
size_t JobBytes(const EncodeJob& j) { return j.image ? j.image->pixels.size() : 0; }
}  // namespace

void EncoderPool::Submit(EncodeJob job) {
  {
    std::lock_guard<std::mutex> l(m_);
    pendingBytes_ += JobBytes(job);
    q_.push_back(std::move(job));
    ++pending_;
  }
  cv_.notify_one();
}

bool EncoderPool::TrySubmit(EncodeJob job) {
  {
    std::lock_guard<std::mutex> l(m_);
    const size_t bytes = JobBytes(job);
    if (maxBytes_ && pending_ > 0 && pendingBytes_ + bytes > maxBytes_) return false;
    pendingBytes_ += bytes;
    q_.push_back(std::move(job));
    ++pending_;
  }
  cv_.notify_one();
  return true;
}

void EncoderPool::WaitIdle() {
  std::unique_lock<std::mutex> l(m_);
  idleCv_.wait(l, [&] { return pending_.load() == 0 || threads_.empty(); });
}

void EncoderPool::Stop() {
  if (threads_.empty()) return;
  WaitIdle();
  {
    std::lock_guard<std::mutex> l(m_);
    stop_ = true;
  }
  cv_.notify_all();
  for (auto& t : threads_) t.join();
  threads_.clear();
}

void EncoderPool::Worker() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  {
    ComPtr<IWICImagingFactory> factory;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                     IID_PPV_ARGS(&factory));
    for (;;) {
      EncodeJob job;
      {
        std::unique_lock<std::mutex> l(m_);
        cv_.wait(l, [&] { return stop_ || !q_.empty(); });
        if (q_.empty()) break;  // stop_ and drained
        job = std::move(q_.front());
        q_.pop_front();
      }
      bool ok = factory && job.image && EncodePng(factory.Get(), *job.image, job.path);
      if (!ok) ++failures_;
      const size_t bytes = JobBytes(job);
      job.image.reset();
      {
        std::lock_guard<std::mutex> l(m_);
        pendingBytes_ -= bytes;
        if (--pending_ == 0) idleCv_.notify_all();
      }
    }
  }
  if (SUCCEEDED(co)) CoUninitialize();
}

}  // namespace sc
