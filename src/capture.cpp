#include "capture.h"

#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_5.h>
#include <shellscalingapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "video.h"

namespace sc {

class OutputDuplicator {
 public:
  OutputDuplicator(ComPtr<IDXGIAdapter1> adapter, ComPtr<IDXGIOutput> output, MonitorInfo info,
                   const FrameCallback* cb, const FailCallback* fail, int graceMs)
      : adapter_(std::move(adapter)),
        output_(std::move(output)),
        info_(std::move(info)),
        cb_(cb),
        fail_(fail),
        grace_(MsToQpc(graceMs)) {}
  ~OutputDuplicator() { Stop(); }

  // Test-only: generate frames instead of duplicating a monitor.
  void SetSynthetic(bool on) { synthetic_ = on; }

  bool Start(std::string* err) {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    auto create = [&](D3D_DRIVER_TYPE type, IDXGIAdapter* ad, UINT flags) {
      device_.Reset();
      ctx_.Reset();
      D3D_FEATURE_LEVEL got;
      return D3D11CreateDevice(ad, type, nullptr, flags, levels, ARRAYSIZE(levels),
                               D3D11_SDK_VERSION, &device_, &got, &ctx_);
    };
    const UINT base = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    const UINT video = base | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr;
    bool videoCapable = true;
    if (synthetic_) {  // real GPU if there is one (to exercise the hardware encoder), else WARP
      hr = create(D3D_DRIVER_TYPE_HARDWARE, nullptr, video);
      if (FAILED(hr)) hr = create(D3D_DRIVER_TYPE_WARP, nullptr, video);
      if (FAILED(hr)) videoCapable = false, hr = create(D3D_DRIVER_TYPE_WARP, nullptr, base);
    } else {
      hr = create(D3D_DRIVER_TYPE_UNKNOWN, adapter_.Get(), video);
      if (FAILED(hr)) videoCapable = false, hr = create(D3D_DRIVER_TYPE_UNKNOWN, adapter_.Get(), base);
    }
    if (FAILED(hr)) {
      *err = "D3D11CreateDevice failed " + HexStr(static_cast<uint32_t>(hr));
      return false;
    }
    // Media Foundation uses this device from its own threads.
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(ctx_.As(&mt))) mt->SetMultithreadProtected(TRUE);
    if (videoCapable) {
      UINT token = 0;
      if (SUCCEEDED(MFCreateDXGIDeviceManager(&token, &mgr_)) &&
          FAILED(mgr_->ResetDevice(device_.Get(), token)))
        mgr_.Reset();
    }
    stop_ = false;
    thread_ = std::thread(&OutputDuplicator::Run, this);
    return true;
  }

  void Stop() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    if (writer_) {
      writer_->Close();
      closing_.push_back(std::move(writer_));
    }
    for (auto& w : closing_) w->Join();  // finalizes the MP4 files
    closing_.clear();
    pool_.clear();
  }

  void SetVideo(const VideoSettings& v) {
    std::lock_guard<std::mutex> l(m_);
    video_ = v;
    videoBroken_ = false;
  }

  void Submit(CaptureRequest&& r) {
    std::lock_guard<std::mutex> l(m_);
    pending_.push_back(std::move(r));
    pendingCount_ = pending_.size();
  }

  size_t PendingCount() const { return pendingCount_.load(); }
  bool HasFrame() const { return hasFrame_.load(); }
  HRESULT LastError() const { return lastHr_.load(); }
  const MonitorInfo& Info() const { return info_; }

 private:
  static constexpr int kSlots = 4;          // ~66ms of history at 60Hz
  static constexpr size_t kPoolMax = 12;    // video frames in flight on the GPU
  struct Slot {
    ComPtr<ID3D11Texture2D> tex;
    int64_t present = 0;
    bool valid = false;
  };

  bool InitDup() {
    dup_.Reset();
    // Follow the input desktop (needed after lock screen / UAC switches).
    if (HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL)) {
      SetThreadDesktop(desk);
      CloseDesktop(desk);
    }
    HRESULT hr = E_FAIL;
    ComPtr<IDXGIOutput5> o5;
    if (SUCCEEDED(output_.As(&o5))) {
      const DXGI_FORMAT fmts[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
      hr = o5->DuplicateOutput1(device_.Get(), 0, ARRAYSIZE(fmts), fmts, &dup_);
    }
    if (FAILED(hr)) {
      ComPtr<IDXGIOutput1> o1;
      if (SUCCEEDED(output_.As(&o1))) hr = o1->DuplicateOutput(device_.Get(), &dup_);
    }
    lastHr_ = hr;
    if (FAILED(hr)) {
      dup_.Reset();
      return false;
    }
    DXGI_OUTDUPL_DESC dd;
    dup_->GetDesc(&dd);
    rotation_ = dd.Rotation;
    return true;
  }

  bool EnsureTextures(const D3D11_TEXTURE2D_DESC& src) {
    if (slots_[0].tex && src.Width == desc_.Width && src.Height == desc_.Height &&
        src.Format == desc_.Format)
      return true;
    for (auto& s : slots_) s = Slot{};
    newest_ = -1;
    pool_.clear();
    lastRead_.reset();
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = src.Width;
    d.Height = src.Height;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = src.Format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    for (auto& s : slots_)
      if (FAILED(device_->CreateTexture2D(&d, nullptr, &s.tex))) return false;
    desc_ = d;
    return true;
  }

  void StoreFrame(ID3D11Texture2D* tex, int64_t present) {
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    if (!EnsureTextures(d)) return;
    int slot = (newest_ + 1) % kSlots;
    ctx_->CopyResource(slots_[slot].tex.Get(), tex);
    slots_[slot].present = present;
    slots_[slot].valid = true;
    newest_ = slot;
    hasFrame_ = true;
  }

  // Newest image presented at or before `due` (falls back to the oldest kept).
  int PickAtOrBefore(int64_t due) const {
    int best = -1, oldest = -1;
    for (int i = 0; i < kSlots; ++i) {
      if (!slots_[i].valid) continue;
      if (oldest < 0 || slots_[i].present < slots_[oldest].present) oldest = i;
      if (slots_[i].present <= due && (best < 0 || slots_[i].present > slots_[best].present))
        best = i;
    }
    return best >= 0 ? best : oldest;
  }

  // Oldest image presented at or after `due`, -1 if none yet.
  int PickAtOrAfter(int64_t due) const {
    int best = -1;
    for (int i = 0; i < kSlots; ++i) {
      if (!slots_[i].valid || slots_[i].present < due) continue;
      if (best < 0 || slots_[i].present < slots_[best].present) best = i;
    }
    return best;
  }

  // ---- video ----

  bool VideoUsable(const VideoSettings& v) const {
    return v.enabled && mgr_ && !videoBroken_ && rotation_ <= 1 && !(desc_.Width & 1) &&
           !(desc_.Height & 1);
  }

  std::shared_ptr<VideoSurface> AcquireSurface() {
    for (auto& s : pool_)
      if (s.use_count() == 1 && !s->InUse()) return s;
    if (pool_.size() >= kPoolMax) return nullptr;
    auto s = std::make_shared<VideoSurface>();
    D3D11_TEXTURE2D_DESC d = desc_;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    d.CPUAccessFlags = 0;
    d.MiscFlags = 0;
    if (FAILED(device_->CreateTexture2D(&d, nullptr, &s->tex))) return nullptr;
    if (FAILED(MFCreateSample(&s->sample))) return nullptr;
    if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), s->tex.Get(), 0, FALSE,
                                         &s->buffer)))
      return nullptr;
    ComPtr<IMF2DBuffer> b2;
    DWORD len = 0;
    if (SUCCEEDED(s->buffer.As(&b2)) && SUCCEEDED(b2->GetContiguousLength(&len)))
      s->buffer->SetCurrentLength(len);
    s->sample->AddBuffer(s->buffer.Get());
    pool_.push_back(s);
    return s;
  }

  void CloseWriter() {
    if (!writer_) return;
    writer_->Close();
    closing_.push_back(std::move(writer_));
  }

  void PruneClosing() {
    for (auto it = closing_.begin(); it != closing_.end();) {
      if ((*it)->Finished()) {
        (*it)->Join();
        it = closing_.erase(it);
      } else {
        ++it;
      }
    }
  }

  void SendToVideo(CaptureRequest&& req, int slot, int64_t now, const VideoSettings& v) {
    auto surface = AcquireSurface();
    if (!surface) {  // encoder is too far behind: drop instead of growing memory
      CapturedFrame f;
      f.req = std::move(req);
      f.dropped = true;
      f.dropReason = "video_backlog";
      f.presentQpc = slots_[slot].present;
      f.captureQpc = now;
      f.monitorIndex = info_.index;
      (*cb_)(std::move(f));
      return;
    }
    ctx_->CopyResource(surface->tex.Get(), slots_[slot].tex.Get());
    if (!writer_ || writer_->Segment() != req.segmentId) {
      CloseWriter();
      wchar_t name[64];
      swprintf_s(name, L"rec_%04d.mp4", req.segmentId);
      VideoWriterParams p;
      p.path = v.dir + L"\\" + name;
      p.relPath = "video/" + ToUtf8(name);
      p.width = static_cast<int>(desc_.Width);
      p.height = static_cast<int>(desc_.Height);
      p.fps = v.fps;
      const double autoBps = static_cast<double>(p.width) * p.height * v.fps * v.bitsPerPixel;
      p.bitrate = v.bitrateMbps > 0 ? v.bitrateMbps * 1000000
                                    : static_cast<int>(std::clamp(autoBps, 2e6, 250e6));
      p.hevc = v.hevc;
      p.qualityMode = v.qualityMode;
      p.quality = v.quality;
      p.monitorIndex = info_.index;
      p.manager = mgr_;
      p.ctx = ctx_;
      p.cb = cb_;
      p.broken = &videoBroken_;
      writer_ = std::make_unique<VideoWriter>(std::move(p), req.segmentId);
    }
    VideoJob job;
    job.surface = std::move(surface);
    job.req = std::move(req);
    job.presentQpc = slots_[slot].present;
    job.captureQpc = now;
    writer_->Push(std::move(job));
  }

  // ---- request servicing ----

  void Service(int64_t now) {
    struct Ready {
      CaptureRequest req;
      int slot;
    };
    std::vector<Ready> ready;
    std::vector<CaptureRequest> failed;
    VideoSettings v;
    {
      std::lock_guard<std::mutex> l(m_);
      if (pending_.empty()) return;
      v = video_;
      for (auto it = pending_.begin(); it != pending_.end();) {
        int slot = -1;
        bool drop = false;
        if (it->endSegment) {
          if (now >= it->dueQpc) slot = 0;
        } else if (newest_ < 0) {
          drop = now > it->dueQpc + MsToQpc(3000);
        } else if (it->mode == FreshMode::Immediate) {
          if (now >= it->dueQpc) slot = PickAtOrBefore(it->dueQpc);
        } else {
          slot = PickAtOrAfter(it->dueQpc);
          if (slot < 0 && now >= it->dueQpc + grace_) slot = newest_;  // screen did not change
        }
        if (slot >= 0) {
          ready.push_back({std::move(*it), slot});
          it = pending_.erase(it);
        } else if (drop) {
          failed.push_back(std::move(*it));
          it = pending_.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (auto& r : failed) (*fail_)(r, "no_desktop_image", info_.index);
    for (auto& r : ready) {
      if (r.req.endSegment) {
        if (writer_ && writer_->Segment() == r.req.segmentId) CloseWriter();
        continue;
      }
      if (r.req.segmentId > 0 && VideoUsable(v)) {
        SendToVideo(std::move(r.req), r.slot, now, v);
        continue;
      }
      // PNG frame. An unchanged desktop image is read back only once.
      const Slot& s = slots_[r.slot];
      std::shared_ptr<const Image> img;
      if (lastRead_ && lastReadPresent_ == s.present) {
        img = lastRead_;
      } else {
        img = ReadTexture(ctx_.Get(), s.tex.Get(), staging_, rotation_);
        lastRead_ = img;
        lastReadPresent_ = s.present;
      }
      if (!img) {
        (*fail_)(r.req, "readback_failed", info_.index);
        continue;
      }
      CapturedFrame f;
      f.req = std::move(r.req);
      f.image = std::move(img);
      f.presentQpc = s.present;
      f.captureQpc = now;
      f.monitorIndex = info_.index;
      (*cb_)(std::move(f));
    }
    // Only now drop the count so Drain() does not return while a callback runs.
    std::lock_guard<std::mutex> l(m_);
    pendingCount_ = pending_.size();
  }

  void RunSynthetic() {
    const int w = info_.rect.right - info_.rect.left, h = info_.rect.bottom - info_.rect.top;
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    ComPtr<ID3D11Texture2D> src;
    if (FAILED(device_->CreateTexture2D(&d, nullptr, &src))) return;
    std::vector<uint32_t> px(static_cast<size_t>(w) * h);
    for (uint32_t n = 0; !stop_; ++n) {
      // Grey background whose level encodes the frame number + a moving bar.
      const uint32_t bg = 0xFF000000u | ((n & 0xFF) * 0x010101u);
      std::fill(px.begin(), px.end(), bg);
      const int bx = static_cast<int>((n * 8) % static_cast<uint32_t>(w));
      for (int y = 0; y < h; ++y)
        for (int x = bx; x < std::min(w, bx + 40); ++x) px[static_cast<size_t>(y) * w + x] = 0xFFFF4020u;
      ctx_->UpdateSubresource(src.Get(), 0, nullptr, px.data(), w * 4, 0);
      StoreFrame(src.Get(), QpcNow());
      int64_t until = QpcNow() + MsToQpc(16);
      while (!stop_ && QpcNow() < until) {
        Service(QpcNow());
        PruneClosing();
        Sleep(2);
      }
    }
  }

  void Run() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (synthetic_) {
      RunSynthetic();
    } else {
      RunDuplication();
    }
    if (SUCCEEDED(co)) CoUninitialize();
  }

  void RunDuplication() {
    int64_t lastInit = 0;
    while (!stop_) {
      PruneClosing();
      if (!dup_) {
        int64_t now = QpcNow();
        if (lastInit == 0 || now - lastInit > MsToQpc(250)) {
          lastInit = now;
          InitDup();
        }
        if (!dup_) {
          Service(QpcNow());
          Sleep(5);
          continue;
        }
      }
      DXGI_OUTDUPL_FRAME_INFO fi = {};
      ComPtr<IDXGIResource> res;
      HRESULT hr = dup_->AcquireNextFrame(5, &fi, &res);
      int64_t now = QpcNow();
      if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        Service(now);
        continue;
      }
      if (FAILED(hr)) {  // ACCESS_LOST (mode change, desktop switch, ...) -> recreate
        lastHr_ = hr;
        dup_.Reset();
        Service(now);
        continue;
      }
      // LastPresentTime == 0 means only the mouse moved; the image is unchanged.
      if (fi.LastPresentTime.QuadPart != 0 || newest_ < 0) {
        ComPtr<ID3D11Texture2D> tex;
        if (SUCCEEDED(res.As(&tex)))
          StoreFrame(tex.Get(), fi.LastPresentTime.QuadPart ? fi.LastPresentTime.QuadPart : now);
      }
      res.Reset();
      dup_->ReleaseFrame();
      Service(now);
    }
    dup_.Reset();
  }

  ComPtr<IDXGIAdapter1> adapter_;
  ComPtr<IDXGIOutput> output_;
  MonitorInfo info_;
  const FrameCallback* cb_;
  const FailCallback* fail_;
  int64_t grace_;
  bool synthetic_ = false;

  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> ctx_;
  ComPtr<IDXGIOutputDuplication> dup_;
  ComPtr<ID3D11Texture2D> staging_;
  D3D11_TEXTURE2D_DESC desc_ = {};
  Slot slots_[kSlots];
  int newest_ = -1;
  int rotation_ = 1;
  std::shared_ptr<const Image> lastRead_;
  int64_t lastReadPresent_ = 0;

  // video (duplicator thread only, except videoBroken_)
  ComPtr<IMFDXGIDeviceManager> mgr_;
  std::vector<std::shared_ptr<VideoSurface>> pool_;
  std::unique_ptr<VideoWriter> writer_;
  std::vector<std::unique_ptr<VideoWriter>> closing_;
  std::atomic<bool> videoBroken_{false};

  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> hasFrame_{false};
  std::atomic<HRESULT> lastHr_{S_OK};
  std::mutex m_;
  std::deque<CaptureRequest> pending_;
  VideoSettings video_;  // guarded by m_
  std::atomic<size_t> pendingCount_{0};
};

CaptureManager::CaptureManager() = default;
CaptureManager::~CaptureManager() { Stop(); }

bool CaptureManager::Start(FrameCallback onFrame, FailCallback onFail, int graceMs, int displayNumber,
                           HMONITOR preferred, std::string* err) {
  Stop();
  onFrame_ = std::move(onFrame);
  onFail_ = std::move(onFail);

  if (synthetic_) {
    MonitorInfo mi;
    mi.displayNumber = 1;
    mi.device = L"SYNTHETIC";
    mi.rect = {0, 0, 3840, 2160};
    mi.primary = true;
    mi.hmon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    auto dup = std::make_unique<OutputDuplicator>(nullptr, nullptr, mi, &onFrame_, &onFail_, graceMs);
    dup->SetSynthetic(true);
    if (!dup->Start(err)) return false;
    all_.push_back(mi);
    monitors_.push_back(mi);
    dups_.push_back(std::move(dup));
    for (int i = 0; i < 200 && !dups_[0]->HasFrame(); ++i) Sleep(10);
    return true;
  }

  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
    *err = "CreateDXGIFactory1 failed";
    return false;
  }
  // Enumerate every display, then duplicate only the chosen one.
  struct Candidate {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    MonitorInfo info;
  };
  std::vector<Candidate> cands;
  ComPtr<IDXGIAdapter1> adapter;
  for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
    ComPtr<IDXGIOutput> output;
    for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
      DXGI_OUTPUT_DESC d;
      if (FAILED(output->GetDesc(&d)) || !d.AttachedToDesktop) continue;
      bool seen = false;
      for (auto& c : cands) seen |= c.info.hmon == d.Monitor;
      if (seen) continue;
      MonitorInfo mi;
      mi.displayNumber = static_cast<int>(cands.size()) + 1;
      mi.hmon = d.Monitor;
      mi.device = d.DeviceName;
      mi.rect = d.DesktopCoordinates;
      mi.rotation = d.Rotation;
      MONITORINFO info = {sizeof(info)};
      if (GetMonitorInfoW(d.Monitor, &info)) mi.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
      UINT dx = 96, dy = 96;
      if (SUCCEEDED(GetDpiForMonitor(d.Monitor, MDT_EFFECTIVE_DPI, &dx, &dy))) mi.dpi = dx;
      cands.push_back({adapter, output, mi});
    }
  }
  if (cands.empty()) {
    *err = "没有可截取的显示器";
    return false;
  }
  for (auto& c : cands) all_.push_back(c.info);
  const Candidate* pick = nullptr;
  if (displayNumber > 0 && displayNumber <= static_cast<int>(cands.size())) pick = &cands[displayNumber - 1];
  for (auto& c : cands)
    if (!pick && c.info.hmon == preferred) pick = &c;
  for (auto& c : cands)
    if (!pick && c.info.primary) pick = &c;
  if (!pick) pick = &cands[0];

  MonitorInfo mi = pick->info;
  mi.index = 0;
  auto dup = std::make_unique<OutputDuplicator>(pick->adapter, pick->output, mi, &onFrame_, &onFail_, graceMs);
  std::string derr;
  if (!dup->Start(&derr)) {
    *err = derr;
    all_.clear();
    return false;
  }
  monitors_.push_back(mi);
  dups_.push_back(std::move(dup));
  for (int i = 0; i < 200; ++i) {
    if (dups_[0]->HasFrame()) return true;
    Sleep(10);
  }
  *err = "Desktop Duplication 无法启动, HRESULT=" +
         HexStr(static_cast<uint32_t>(dups_[0]->LastError()));
  Stop();
  return false;
}

void CaptureManager::SetVideo(const VideoSettings& v) {
  for (auto& d : dups_) d->SetVideo(v);
}

void CaptureManager::Submit(HMONITOR mon, CaptureRequest req) {
  if (dups_.empty()) return;
  OutputDuplicator* target = nullptr;
  for (auto& d : dups_)
    if (d->Info().hmon == mon) target = d.get();
  if (!target)
    for (auto& d : dups_)
      if (d->Info().primary) target = d.get();
  if (!target) target = dups_[0].get();
  target->Submit(std::move(req));
}

void CaptureManager::EndSegment(int segmentId) {
  for (auto& d : dups_) {
    CaptureRequest r;
    r.endSegment = true;
    r.segmentId = segmentId;
    r.dueQpc = QpcNow();
    d->Submit(std::move(r));
  }
}

bool CaptureManager::Drain(int timeoutMs) {
  int64_t until = QpcNow() + MsToQpc(timeoutMs);
  for (;;) {
    size_t n = 0;
    for (auto& d : dups_) n += d->PendingCount();
    if (n == 0) return true;
    if (QpcNow() > until) return false;
    Sleep(5);
  }
}

void CaptureManager::Stop() {
  for (auto& d : dups_) d->Stop();
  dups_.clear();
  monitors_.clear();
  all_.clear();
}

}  // namespace sc
