// Still screenshots (see shot.h). GDI reads the screen (BitBlt with CAPTUREBLT,
// so layered windows are in it; the mouse pointer is not unless drawn on
// request); a window is asked to draw itself (PrintWindow), which also works
// when other windows cover it. WIC scales and encodes in memory.
#include "shot.h"

#include <dwmapi.h>
#include <dxgi1_2.h>
#include <shellscalingapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>

using Microsoft::WRL::ComPtr;

namespace sc {

namespace {

RECT FrameRect(HWND h) {
  RECT r{};
  if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) GetWindowRect(h, &r);
  return r;
}

std::wstring ProcessName(DWORD pid) {
  std::wstring name;
  HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!p) return name;
  wchar_t buf[MAX_PATH];
  DWORD n = MAX_PATH;
  if (QueryFullProcessImageNameW(p, 0, buf, &n)) {
    name.assign(buf, n);
    const size_t s = name.find_last_of(L"\\/");
    if (s != std::wstring::npos) name = name.substr(s + 1);
  }
  CloseHandle(p);
  return name;
}

// A 32-bit top-down DIB to draw into.
struct Canvas {
  HDC screen = nullptr, mem = nullptr;
  HBITMAP bmp = nullptr, old = nullptr;
  uint8_t* bits = nullptr;
  int w = 0, h = 0;
  bool Make(int width, int height) {
    w = width;
    h = height;
    screen = GetDC(nullptr);
    mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* p = nullptr;
    bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
    if (!bmp) return false;
    bits = static_cast<uint8_t*>(p);
    old = static_cast<HBITMAP>(SelectObject(mem, bmp));
    return true;
  }
  void Clear() { memset(bits, 0, static_cast<size_t>(w) * h * 4); }
  // Nothing but black (sampled): the screen or the window could not be read.
  bool Blank() const {
    const size_t n = static_cast<size_t>(w) * h;
    const size_t step = std::max<size_t>(1, n / 20000);
    for (size_t i = 0; i < n; i += step)
      if (bits[i * 4] | bits[i * 4 + 1] | bits[i * 4 + 2]) return false;
    return true;
  }
  ~Canvas() {
    if (mem && old) SelectObject(mem, old);
    if (bmp) DeleteObject(bmp);
    if (mem) DeleteDC(mem);
    if (screen) ReleaseDC(nullptr, screen);
  }
};

void DrawCursor(Canvas& c, POINT origin) {
  CURSORINFO ci{sizeof(ci)};
  if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;
  ICONINFO ii{};
  if (!GetIconInfo(ci.hCursor, &ii)) return;
  DrawIconEx(c.mem, ci.ptScreenPos.x - static_cast<int>(ii.xHotspot) - origin.x,
             ci.ptScreenPos.y - static_cast<int>(ii.yHotspot) - origin.y, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
  if (ii.hbmMask) DeleteObject(ii.hbmMask);
  if (ii.hbmColor) DeleteObject(ii.hbmColor);
}

bool Encode(const uint8_t* bgra, int w, int h, int stride, const ShotRequest& req, Shot* out, std::string* err) {
  ComPtr<IWICImagingFactory> f;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) {
    *err = "WIC is not available";
    return false;
  }
  ComPtr<IWICBitmap> bmp;
  if (FAILED(f->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGR, stride, static_cast<UINT>(stride) * h,
                                       const_cast<BYTE*>(bgra), &bmp))) {
    *err = "cannot make the bitmap";
    return false;
  }
  double scale = 1;
  if (req.maxSize > 0 && std::max(w, h) > req.maxSize) scale = static_cast<double>(req.maxSize) / std::max(w, h);
  const int ow = std::max(1, static_cast<int>(w * scale + 0.5)), oh = std::max(1, static_cast<int>(h * scale + 0.5));
  ComPtr<IWICBitmapSource> src = bmp;
  if (ow != w || oh != h) {
    ComPtr<IWICBitmapScaler> s;
    if (FAILED(f->CreateBitmapScaler(&s)) || FAILED(s->Initialize(bmp.Get(), ow, oh, WICBitmapInterpolationModeHighQualityCubic))) {
      *err = "cannot scale the image";
      return false;
    }
    src = s;
  }
  ComPtr<IWICFormatConverter> conv;
  if (FAILED(f->CreateFormatConverter(&conv)) ||
      FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0,
                              WICBitmapPaletteTypeCustom))) {
    *err = "cannot convert the image";
    return false;
  }
  ComPtr<IStream> stream;
  ComPtr<IWICBitmapEncoder> enc;
  ComPtr<IWICBitmapFrameEncode> frame;
  ComPtr<IPropertyBag2> props;
  if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) ||
      FAILED(f->CreateEncoder(req.jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, &enc)) ||
      FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) || FAILED(enc->CreateNewFrame(&frame, &props))) {
    *err = "cannot start the encoder";
    return false;
  }
  if (req.jpeg) {
    PROPBAG2 opt{};
    opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_R4;
    v.fltVal = std::clamp(req.quality, 1, 100) / 100.0f;
    props->Write(1, &opt, &v);
  }
  WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
  if (FAILED(frame->Initialize(props.Get())) || FAILED(frame->SetSize(ow, oh)) || FAILED(frame->SetPixelFormat(&pf)) ||
      FAILED(frame->WriteSource(conv.Get(), nullptr)) || FAILED(frame->Commit()) || FAILED(enc->Commit())) {
    *err = "cannot encode the image";
    return false;
  }
  STATSTG st{};
  HGLOBAL hg = nullptr;
  if (FAILED(stream->Stat(&st, STATFLAG_NONAME)) || FAILED(GetHGlobalFromStream(stream.Get(), &hg))) {
    *err = "cannot read the encoded image";
    return false;
  }
  const void* p = GlobalLock(hg);
  out->bytes.assign(static_cast<const char*>(p), static_cast<size_t>(st.cbSize.QuadPart));
  GlobalUnlock(hg);
  out->width = ow;
  out->height = oh;
  out->scale = scale;
  out->mime = req.jpeg ? "image/jpeg" : "image/png";
  return true;
}

}  // namespace

std::vector<MonitorDesc> ListMonitors() {
  // Numbered as the recorder numbers them (RecordMonitor=N): DXGI adapters, then their outputs.
  std::vector<MonitorDesc> out;
  std::vector<HMONITOR> seen;
  ComPtr<IDXGIFactory1> factory;
  if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
      ComPtr<IDXGIOutput> output;
      for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
        DXGI_OUTPUT_DESC d;
        if (FAILED(output->GetDesc(&d)) || !d.AttachedToDesktop) continue;
        if (std::find(seen.begin(), seen.end(), d.Monitor) != seen.end()) continue;
        seen.push_back(d.Monitor);
        MonitorDesc m;
        m.index = static_cast<int>(out.size()) + 1;
        m.rect = d.DesktopCoordinates;
        m.device = d.DeviceName;
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(d.Monitor, &mi)) m.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        UINT dx = 96, dy = 96;
        if (SUCCEEDED(GetDpiForMonitor(d.Monitor, MDT_EFFECTIVE_DPI, &dx, &dy))) m.dpi = dx;
        out.push_back(m);
      }
    }
  }
  if (out.empty()) {  // no DXGI output (e.g. a session without a display): what GDI knows
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR h, HDC, LPRECT, LPARAM lp) -> BOOL {
      auto* v = reinterpret_cast<std::vector<MonitorDesc>*>(lp);
      MONITORINFOEXW mi{};
      mi.cbSize = sizeof(mi);
      if (!GetMonitorInfoW(h, &mi)) return TRUE;
      MonitorDesc m;
      m.index = static_cast<int>(v->size()) + 1;
      m.rect = mi.rcMonitor;
      m.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
      m.device = mi.szDevice;
      UINT dx = 96, dy = 96;
      if (SUCCEEDED(GetDpiForMonitor(h, MDT_EFFECTIVE_DPI, &dx, &dy))) m.dpi = dx;
      v->push_back(m);
      return TRUE;
    }, reinterpret_cast<LPARAM>(&out));
  }
  return out;
}

int MonitorIndexAt(POINT p) {
  for (const auto& m : ListMonitors())
    if (PtInRect(&m.rect, p)) return m.index;
  return 0;
}

std::vector<WindowDesc> ListWindows() {
  struct Ctx {
    std::vector<WindowDesc> out;
    HWND fg;
    DWORD self;
    std::vector<MonitorDesc> mons;
  } ctx{{}, GetForegroundWindow(), GetCurrentProcessId(), ListMonitors()};
  EnumWindows([](HWND h, LPARAM lp) -> BOOL {
    auto* c = reinterpret_cast<Ctx*>(lp);
    if (!IsWindowVisible(h)) return TRUE;
    BOOL cloaked = FALSE;  // hidden store apps and windows of other virtual desktops
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
    wchar_t title[512];
    if (GetWindowTextW(h, title, ARRAYSIZE(title)) <= 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == c->self) return TRUE;
    WindowDesc w;
    w.hwnd = h;
    w.title = title;
    wchar_t cls[256];
    GetClassNameW(h, cls, ARRAYSIZE(cls));
    w.className = cls;
    w.pid = pid;
    w.process = ProcessName(pid);
    w.minimized = IsIconic(h) != FALSE;
    w.rect = FrameRect(h);
    w.foreground = h == c->fg;
    if (!w.minimized && (w.rect.right - w.rect.left < 2 || w.rect.bottom - w.rect.top < 2)) return TRUE;
    const POINT mid = {(w.rect.left + w.rect.right) / 2, (w.rect.top + w.rect.bottom) / 2};
    for (const auto& m : c->mons)
      if (PtInRect(&m.rect, mid)) w.monitor = m.index;
    c->out.push_back(std::move(w));
    return TRUE;
  }, reinterpret_cast<LPARAM>(&ctx));
  return ctx.out;
}

bool TakeShot(const ShotRequest& req, Shot* out, std::string* err) {
  const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  struct CoGuard {
    HRESULT hr;
    ~CoGuard() {
      if (SUCCEEDED(hr)) CoUninitialize();
    }
  } guard{co};

  RECT src{};
  Canvas c;
  if (req.window) {
    if (!IsWindow(req.window)) {
      *err = "the window is gone";
      return false;
    }
    if (IsIconic(req.window)) {
      *err = "the window is minimized";
      return false;
    }
    RECT whole{};
    GetWindowRect(req.window, &whole);
    src = FrameRect(req.window);
    if (!c.Make(whole.right - whole.left, whole.bottom - whole.top)) {
      *err = "cannot make a bitmap for the window";
      return false;
    }
    // The window draws itself (also where it is covered): with DirectX content, then the plain way.
    out->how = "window";
    bool ok = PrintWindow(req.window, c.mem, PW_RENDERFULLCONTENT) && !c.Blank();
    if (!ok) {
      c.Clear();
      ok = PrintWindow(req.window, c.mem, 0) && !c.Blank();
    }
    if (!ok) {  // what the screen shows where the window is
      c.Clear();
      out->how = "screen";
      BitBlt(c.mem, src.left - whole.left, src.top - whole.top, src.right - src.left, src.bottom - src.top, c.screen,
             src.left, src.top, SRCCOPY | CAPTUREBLT);
    }
    if (req.cursor) DrawCursor(c, POINT{whole.left, whole.top});
    GdiFlush();
    out->blank = c.Blank();
    out->source = src;
    const int ox = src.left - whole.left, oy = src.top - whole.top;
    const int w = std::min<int>(src.right - src.left, c.w - ox), h = std::min<int>(src.bottom - src.top, c.h - oy);
    if (w <= 0 || h <= 0) {
      *err = "the window has no visible area";
      return false;
    }
    return Encode(c.bits + (static_cast<size_t>(oy) * c.w + ox) * 4, w, h, c.w * 4, req, out, err);
  }

  if (req.hasRegion) {
    src = req.region;
  } else {
    const auto mons = ListMonitors();
    if (mons.empty()) {
      *err = "no display found";
      return false;
    }
    const MonitorDesc* m = nullptr;
    for (const auto& x : mons)
      if (x.index == req.monitor) m = &x;
    if (!m && req.monitor) {
      *err = "no display " + std::to_string(req.monitor) + " (there are " + std::to_string(mons.size()) + ")";
      return false;
    }
    if (!m) {  // the display of the foreground window
      HWND fg = GetForegroundWindow();
      RECT fr = fg ? FrameRect(fg) : RECT{};
      const POINT mid = {(fr.left + fr.right) / 2, (fr.top + fr.bottom) / 2};
      for (const auto& x : mons)
        if (!m && fg && PtInRect(&x.rect, mid)) m = &x;
      for (const auto& x : mons)
        if (!m && x.primary) m = &x;
      if (!m) m = &mons[0];
    }
    src = m->rect;
  }
  const int w = src.right - src.left, h = src.bottom - src.top;
  if (w <= 0 || h <= 0 || w > 32768 || h > 32768) {
    *err = "the area to capture is empty or too large";
    return false;
  }
  if (!c.Make(w, h)) {
    *err = "cannot make a bitmap";
    return false;
  }
  out->how = "screen";
  BitBlt(c.mem, 0, 0, w, h, c.screen, src.left, src.top, SRCCOPY | CAPTUREBLT);
  if (req.cursor) DrawCursor(c, POINT{src.left, src.top});
  GdiFlush();
  out->blank = c.Blank();
  out->source = src;
  return Encode(c.bits, w, h, w * 4, req, out, err);
}

std::string Base64(const std::string& in) {
  static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((in.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    const uint32_t v = (static_cast<uint8_t>(in[i]) << 16) | (static_cast<uint8_t>(in[i + 1]) << 8) | static_cast<uint8_t>(in[i + 2]);
    out += t[v >> 18];
    out += t[(v >> 12) & 63];
    out += t[(v >> 6) & 63];
    out += t[v & 63];
  }
  if (i < in.size()) {
    uint32_t v = static_cast<uint8_t>(in[i]) << 16;
    if (i + 1 < in.size()) v |= static_cast<uint8_t>(in[i + 1]) << 8;
    out += t[v >> 18];
    out += t[(v >> 12) & 63];
    out += i + 1 < in.size() ? t[(v >> 6) & 63] : '=';
    out += '=';
  }
  return out;
}

}  // namespace sc
