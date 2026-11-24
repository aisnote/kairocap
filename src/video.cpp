#include "video.h"

#include <strmif.h>    // ICodecAPI
#include <initguid.h>  // define CODECAPI_* GUIDs in this translation unit
#include <codecapi.h>

#include <algorithm>
#include <cstring>

namespace sc {
namespace {

ULONG RefCount(IUnknown* p) {
  p->AddRef();
  return p->Release();
}

}  // namespace

std::shared_ptr<Image> ReadTexture(ID3D11DeviceContext* ctx, ID3D11Texture2D* src,
                                   ComPtr<ID3D11Texture2D>& staging, int rotation) {
  D3D11_TEXTURE2D_DESC d;
  src->GetDesc(&d);
  D3D11_TEXTURE2D_DESC sd = {};
  if (staging) staging->GetDesc(&sd);
  if (!staging || sd.Width != d.Width || sd.Height != d.Height || sd.Format != d.Format) {
    staging.Reset();
    ComPtr<ID3D11Device> dev;
    src->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC n = {};
    n.Width = d.Width;
    n.Height = d.Height;
    n.MipLevels = 1;
    n.ArraySize = 1;
    n.Format = d.Format;
    n.SampleDesc.Count = 1;
    n.Usage = D3D11_USAGE_STAGING;
    n.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&n, nullptr, &staging))) return nullptr;
  }
  ctx->CopyResource(staging.Get(), src);
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return nullptr;
  auto img = std::make_shared<Image>();
  img->width = static_cast<int>(d.Width);
  img->height = static_cast<int>(d.Height);
  img->stride = img->width * 4;
  img->rotation = rotation;
  img->pixels.resize(static_cast<size_t>(img->stride) * img->height);
  const uint8_t* p = static_cast<const uint8_t*>(m.pData);
  for (int y = 0; y < img->height; ++y)
    memcpy(img->pixels.data() + static_cast<size_t>(y) * img->stride,
           p + static_cast<size_t>(y) * m.RowPitch, img->stride);
  ctx->Unmap(staging.Get(), 0);
  return img;
}

bool VideoSurface::InUse() const {
  // Pool holds 1 ref on the sample; pool + sample hold 2 refs on the buffer.
  return RefCount(sample.Get()) > 1 || RefCount(buffer.Get()) > 2;
}

VideoWriter::VideoWriter(VideoWriterParams p, int segment) : p_(std::move(p)), segment_(segment) {
  thread_ = std::thread(&VideoWriter::Run, this);
}

VideoWriter::~VideoWriter() {
  Close();
  Join();
}

void VideoWriter::Push(VideoJob&& job) {
  {
    std::lock_guard<std::mutex> l(m_);
    q_.push_back(std::move(job));
  }
  cv_.notify_one();
}

void VideoWriter::Close() {
  {
    std::lock_guard<std::mutex> l(m_);
    closing_ = true;
  }
  cv_.notify_one();
}

void VideoWriter::Join() {
  if (thread_.joinable()) thread_.join();
}

bool VideoWriter::Open(std::string* why) {
  if (p_.width <= 0 || p_.height <= 0 || (p_.width & 1) || (p_.height & 1)) {
    *why = "odd frame size";
    return false;
  }
  std::string first;
  if (p_.hevc) {
    if (OpenCodec(true, &first)) return true;
    DeleteFileW(p_.path.c_str());
  }
  std::string second;
  if (OpenCodec(false, &second)) return true;
  *why = p_.hevc ? "hevc: " + first + "; h264: " + second : second;
  return false;
}

bool VideoWriter::OpenCodec(bool hevc, std::string* why) {
  auto fail = [&](const char* what, HRESULT hr) {
    *why = std::string(what) + " " + HexStr(static_cast<uint32_t>(hr));
    writer_.Reset();
    return false;
  };
  ComPtr<IMFAttributes> attr;
  HRESULT hr = MFCreateAttributes(&attr, 4);
  if (FAILED(hr)) return fail("MFCreateAttributes", hr);
  attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
  attr->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, p_.manager.Get());
  attr->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
  hr = MFCreateSinkWriterFromURL(p_.path.c_str(), nullptr, attr.Get(), &writer_);
  if (FAILED(hr)) return fail("MFCreateSinkWriterFromURL", hr);

  ComPtr<IMFMediaType> out;
  MFCreateMediaType(&out);
  out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  out->SetGUID(MF_MT_SUBTYPE, hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264);
  out->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(p_.bitrate));
  out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  MFSetAttributeSize(out.Get(), MF_MT_FRAME_SIZE, p_.width, p_.height);
  MFSetAttributeRatio(out.Get(), MF_MT_FRAME_RATE, p_.fps, 1);
  MFSetAttributeRatio(out.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
  if (!hevc) out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
  hr = writer_->AddStream(out.Get(), &stream_);
  if (FAILED(hr)) return fail("AddStream", hr);

  ComPtr<IMFMediaType> in;
  MFCreateMediaType(&in);
  in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_ARGB32);  // == DXGI_FORMAT_B8G8R8A8_UNORM
  in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, p_.width, p_.height);
  MFSetAttributeRatio(in.Get(), MF_MT_FRAME_RATE, p_.fps, 1);
  MFSetAttributeRatio(in.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
  hr = writer_->SetInputMediaType(stream_, in.Get(), nullptr);
  if (FAILED(hr)) return fail("SetInputMediaType", hr);

  rateControl_ = "default";
  ComPtr<ICodecAPI> codec;
  if (SUCCEEDED(writer_->GetServiceForStream(stream_, GUID_NULL, IID_PPV_ARGS(&codec)))) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = static_cast<ULONG>(p_.fps);  // one keyframe per second: cheap frame-accurate seeking
    codec->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
    if (p_.qualityMode) {
      // Constant quality: the encoder spends whatever bits the content needs.
      v.ulVal = eAVEncCommonRateControlMode_Quality;
      if (SUCCEEDED(codec->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v))) {
        v.ulVal = 95;
        rateControl_ = SUCCEEDED(codec->SetValue(&CODECAPI_AVEncCommonQuality, &v)) ? "quality_95" : "quality";
      } else {
        rateControl_ = "bitrate (quality mode unsupported)";
      }
    }
  }
  hr = writer_->BeginWriting();
  if (FAILED(hr)) return fail("BeginWriting", hr);
  usedHevc_ = hevc;

  // Record which encoder Media Foundation picked (hardware or software).
  encoderName_ = "unknown";
  hardware_ = false;
  ComPtr<IMFSinkWriterEx> ex;
  if (SUCCEEDED(writer_.As(&ex))) {
    GUID cat;
    ComPtr<IMFTransform> mft;
    for (DWORD i = 0; SUCCEEDED(ex->GetTransformForStream(stream_, i, &cat, &mft)); ++i, mft.Reset()) {
      if (cat != MFT_CATEGORY_VIDEO_ENCODER) continue;
      ComPtr<IMFAttributes> a;
      if (SUCCEEDED(mft->GetAttributes(&a)) && a) {
        WCHAR* name = nullptr;
        UINT32 len = 0;
        if (SUCCEEDED(a->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &len))) {
          encoderName_ = ToUtf8(name);
          CoTaskMemFree(name);
        }
        UINT32 hwLen = 0;
        hardware_ = SUCCEEDED(a->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute, &hwLen));
      }
      break;
    }
  }
  return true;
}

void VideoWriter::Run() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  bool tried = false, ok = false;
  std::string note;
  int64_t firstDue = 0, n = 0;
  LONGLONG lastTime = -1;
  const LONGLONG duration = 10000000LL / p_.fps;
  for (;;) {
    VideoJob job;
    {
      std::unique_lock<std::mutex> l(m_);
      cv_.wait(l, [&] { return closing_ || !q_.empty(); });
      if (q_.empty()) break;  // closing and drained
      job = std::move(q_.front());
      q_.pop_front();
    }
    if (!tried) {
      tried = true;
      std::string why;
      ok = Open(&why);
      if (!ok) {
        if (p_.broken) *p_.broken = true;
        note = "video encoder unavailable, using PNG: " + why;
      }
    }
    CapturedFrame f;
    f.presentQpc = job.presentQpc;
    f.captureQpc = job.captureQpc;
    f.monitorIndex = p_.monitorIndex;
    bool written = false;
    if (ok) {
      if (n == 0) firstDue = job.req.dueQpc;
      LONGLONG t = QpcToUs(job.req.dueQpc - firstDue) * 10;
      if (t <= lastTime) t = lastTime + 1;
      IMFSample* s = job.surface->sample.Get();
      s->SetSampleTime(t);
      s->SetSampleDuration(duration);
      HRESULT hr = writer_->WriteSample(stream_, s);
      if (SUCCEEDED(hr)) {
        written = true;
        lastTime = t;
        if (n == 0)
          f.videoInfo = JObj()
                            .Str("file", p_.relPath)
                            .Str("codec", usedHevc_ ? "hevc" : "h264")
                            .Str("quality", p_.quality)
                            .Str("rate_control", rateControl_)
                            .Str("encoder", encoderName_)
                            .Bool("hardware", hardware_)
                            .Num("bitrate", p_.bitrate)
                            .Num("width", p_.width)
                            .Num("height", p_.height)
                            .Num("fps", p_.fps)
                            .Done();
        f.videoFile = p_.relPath;
        f.videoFrame = n++;
        f.videoPtsUs = t / 10;
      } else {
        ok = false;
        if (p_.broken) *p_.broken = true;
        note = "video WriteSample failed " + HexStr(static_cast<uint32_t>(hr)) + ", using PNG";
      }
    }
    if (!written) {  // fall back: read the frame back and save it as PNG
      f.image = ReadTexture(p_.ctx.Get(), job.surface->tex.Get(), staging_, 1);
      if (!f.image) {
        f.dropped = true;
        f.dropReason = "readback_failed";
      }
      f.note = std::move(note);
      note.clear();
    }
    f.req = std::move(job.req);
    job.surface.reset();
    (*p_.cb)(std::move(f));
  }
  if (writer_) {
    if (n > 0) writer_->Finalize();
    writer_.Reset();
  }
  if (n == 0) DeleteFileW(p_.path.c_str());  // never got a frame into it
  staging_.Reset();
  if (SUCCEEDED(co)) CoUninitialize();
  finished_ = true;
}

}  // namespace sc
