#include "audio.h"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <wrl/client.h>

#include <initguid.h>  // define PKEY_Device_FriendlyName here
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace sc {
namespace {

enum class SampleType { F32, I16, I24, I32, Unsupported };

SampleType Classify(const WAVEFORMATEX* wf) {
  WORD tag = wf->wFormatTag;
  if (tag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
    // KSDATAFORMAT_SUBTYPE_PCM / _IEEE_FLOAT carry the plain format tag in Data1.
    tag = static_cast<WORD>(reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf)->SubFormat.Data1);
  }
  if (tag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) return SampleType::F32;
  if (tag == WAVE_FORMAT_PCM) {
    switch (wf->wBitsPerSample) {
      case 16: return SampleType::I16;
      case 24: return SampleType::I24;
      case 32: return SampleType::I32;
    }
  }
  return SampleType::Unsupported;
}

void ToInt16(const BYTE* src, size_t samples, SampleType t, std::vector<int16_t>& out) {
  out.resize(samples);
  switch (t) {
    case SampleType::F32: {
      const float* f = reinterpret_cast<const float*>(src);
      for (size_t i = 0; i < samples; ++i) {
        float v = std::clamp(f[i], -1.0f, 1.0f);
        out[i] = static_cast<int16_t>(v * 32767.0f);
      }
      break;
    }
    case SampleType::I16:
      memcpy(out.data(), src, samples * 2);
      break;
    case SampleType::I24:
      for (size_t i = 0; i < samples; ++i)
        out[i] = static_cast<int16_t>(src[i * 3 + 1] | (src[i * 3 + 2] << 8));
      break;
    case SampleType::I32: {
      const int32_t* s = reinterpret_cast<const int32_t*>(src);
      for (size_t i = 0; i < samples; ++i) out[i] = static_cast<int16_t>(s[i] >> 16);
      break;
    }
    default:
      std::fill(out.begin(), out.end(), static_cast<int16_t>(0));
  }
}

// 16-bit PCM WAV. Sizes in the header are patched every second, so the file
// stays playable even if the process dies.
class WavWriter {
 public:
  ~WavWriter() { Close(); }
  bool Open(const std::wstring& path, int rate, int channels, DWORD channelMask) {
    if (_wfopen_s(&f_, path.c_str(), L"wb") != 0 || !f_) return false;
    channels_ = channels;
    const bool ext = channels > 2;
    const uint16_t blockAlign = static_cast<uint16_t>(channels * 2);
    const uint32_t byteRate = static_cast<uint32_t>(rate) * blockAlign;
    auto u32 = [&](uint32_t v) { fwrite(&v, 4, 1, f_); };
    auto u16 = [&](uint16_t v) { fwrite(&v, 2, 1, f_); };
    fwrite("RIFF", 1, 4, f_);
    u32(0);
    fwrite("WAVEfmt ", 1, 8, f_);
    u32(ext ? 40 : 16);
    u16(ext ? WAVE_FORMAT_EXTENSIBLE : WAVE_FORMAT_PCM);
    u16(static_cast<uint16_t>(channels));
    u32(static_cast<uint32_t>(rate));
    u32(byteRate);
    u16(blockAlign);
    u16(16);
    if (ext) {
      u16(22);
      u16(16);
      u32(channelMask);
      GUID pcm = {WAVE_FORMAT_PCM, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
      fwrite(&pcm, sizeof(pcm), 1, f_);
    }
    fwrite("data", 1, 4, f_);
    dataSizeOffset_ = _ftelli64(f_);
    u32(0);
    return true;
  }
  void Write(const int16_t* s, size_t frames) {
    if (!f_ || !frames) return;
    fwrite(s, 2, frames * channels_, f_);
    dataBytes_ += frames * channels_ * 2;
  }
  void WriteSilence(uint64_t frames) {
    static const int16_t zeros[4096] = {};
    uint64_t samples = frames * channels_;
    while (samples) {
      size_t n = static_cast<size_t>(std::min<uint64_t>(samples, 4096));
      if (f_) fwrite(zeros, 2, n, f_);
      dataBytes_ += n * 2;
      samples -= n;
    }
  }
  void UpdateHeader() {
    if (!f_) return;
    const uint32_t data = static_cast<uint32_t>(std::min<uint64_t>(dataBytes_, 0xFFFFFFF0ull));
    const uint32_t riff = static_cast<uint32_t>(dataSizeOffset_ + 4 - 8) + data;
    _fseeki64(f_, 4, SEEK_SET);
    fwrite(&riff, 4, 1, f_);
    _fseeki64(f_, dataSizeOffset_, SEEK_SET);
    fwrite(&data, 4, 1, f_);
    _fseeki64(f_, 0, SEEK_END);
    fflush(f_);
  }
  void Close() {
    if (!f_) return;
    UpdateHeader();
    fclose(f_);
    f_ = nullptr;
  }

 private:
  FILE* f_ = nullptr;
  int channels_ = 2;
  uint64_t dataBytes_ = 0;
  int64_t dataSizeOffset_ = 0;
};

std::wstring FriendlyName(IMMDevice* dev) {
  std::wstring name;
  ComPtr<IPropertyStore> ps;
  if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &ps))) {
    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR) name = pv.pwszVal;
    PropVariantClear(&pv);
  }
  return name;
}

std::wstring Lower(std::wstring s) {
  for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
  return s;
}

ComPtr<IMMDevice> FindDevice(EDataFlow flow, const std::wstring& match, std::wstring* name,
                             std::string* why) {
  ComPtr<IMMDeviceEnumerator> en;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
    *why = "MMDeviceEnumerator unavailable";
    return nullptr;
  }
  ComPtr<IMMDevice> dev;
  if (match.empty()) {
    if (FAILED(en->GetDefaultAudioEndpoint(flow, eConsole, &dev))) {
      *why = flow == eCapture ? "no microphone (default recording device)" : "no default playback device";
      return nullptr;
    }
  } else {
    ComPtr<IMMDeviceCollection> col;
    UINT n = 0;
    if (SUCCEEDED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col))) col->GetCount(&n);
    const std::wstring want = Lower(match);
    for (UINT i = 0; i < n && !dev; ++i) {
      ComPtr<IMMDevice> d;
      if (SUCCEEDED(col->Item(i, &d)) && Lower(FriendlyName(d.Get())).find(want) != std::wstring::npos)
        dev = d;
    }
    if (!dev) {
      *why = "no active device matching \"" + ToUtf8(match) + "\"";
      return nullptr;
    }
  }
  *name = FriendlyName(dev.Get());
  return dev;
}

// IAudioCaptureClient reports QPC positions in 100ns units.
int64_t Hns100ToQpc(UINT64 v) {
  const int64_t f = QpcFreq();
  return static_cast<int64_t>(v / 10000000ull) * f + static_cast<int64_t>(v % 10000000ull) * f / 10000000;
}

}  // namespace

AudioSource::AudioSource(AudioSourceConfig cfg, AudioLogFn log)
    : cfg_(std::move(cfg)), log_(std::move(log)) {}

AudioSource::~AudioSource() { Stop(); }

void AudioSource::Start() {
  stop_ = false;
  thread_ = std::thread(&AudioSource::Run, this);
}

void AudioSource::Stop() {
  stop_ = true;
  if (thread_.joinable()) thread_.join();
}

std::string AudioSource::LastError() const {
  std::lock_guard<std::mutex> l(m_);
  return lastError_;
}

void AudioSource::SetError(const std::string& e) {
  std::lock_guard<std::mutex> l(m_);
  lastError_ = e;
}

void AudioSource::Run() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  int part = 0;
  int64_t partStart = cfg_.startQpc;
  std::string reported;  // last error already logged (avoid repeating it every retry)
  auto waitMs = [&](int ms) {
    for (int i = 0; i < ms / 20 && !stop_; ++i) Sleep(20);
  };

  while (!stop_) {
    // ---- open the endpoint ----
    std::string why;
    std::wstring devName;
    ComPtr<IMMDevice> dev = FindDevice(cfg_.loopback ? eRender : eCapture, cfg_.deviceMatch, &devName, &why);
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> cap;
    WAVEFORMATEX* wf = nullptr;
    HRESULT hr = E_FAIL;
    if (dev) {
      hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client);
      if (SUCCEEDED(hr)) hr = client->GetMixFormat(&wf);
      if (SUCCEEDED(hr) && Classify(wf) == SampleType::Unsupported) hr = AUDCLNT_E_UNSUPPORTED_FORMAT;
      if (SUCCEEDED(hr))
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, cfg_.loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0,
                                2000000 /* 200ms buffer */, 0, wf, nullptr);
      if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&cap));
      if (FAILED(hr)) why = "audio device init failed " + HexStr(static_cast<uint32_t>(hr));
    }
    if (!dev || FAILED(hr)) {
      if (wf) CoTaskMemFree(wf);
      SetError(why);
      if (why != reported) {
        log_("audio_error", QpcNow(),
             JObj().Str("source", cfg_.kind).Num("segment", cfg_.segment).Str("reason", why).Done());
        reported = why;
      }
      waitMs(1000);
      partStart = QpcNow();
      continue;
    }
    reported.clear();
    SetError("");

    const int rate = static_cast<int>(wf->nSamplesPerSec);
    const int ch = wf->nChannels;
    const SampleType st = Classify(wf);
    const int inFrameBytes = wf->nBlockAlign;
    DWORD mask = 0;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
      mask = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf)->dwChannelMask;

    ++part;
    wchar_t name[64];
    swprintf_s(name, L"%S_s%04d_p%d.wav", cfg_.kind.c_str(), cfg_.segment, part);
    const std::string rel = "audio/" + ToUtf8(name);
    WavWriter wav;
    if (!wav.Open(cfg_.dir + L"\\" + name, rate, ch, mask)) {
      CoTaskMemFree(wf);
      SetError("cannot create " + rel);
      log_("audio_error", QpcNow(), JObj().Str("source", cfg_.kind).Str("reason", "cannot create " + rel).Done());
      break;
    }
    log_("audio_start", partStart,
         JObj()
             .Str("source", cfg_.kind)
             .Num("segment", cfg_.segment)
             .Num("part", part)
             .Str("file", rel)
             .Str("device", devName)
             .Num("sample_rate", rate)
             .Num("channels", ch)
             .Num("bits", 16)
             .Done());
    client->Start();
    recording_ = true;

    // ---- capture loop ----
    uint64_t written = 0, silence = 0, dropped = 0;
    std::vector<int16_t> conv;
    int64_t lastHeader = QpcNow();
    bool lost = false;
    auto drain = [&]() {
      UINT32 pkt = 0;
      while (SUCCEEDED(hr = cap->GetNextPacketSize(&pkt)) && pkt > 0) {
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        UINT64 devPos = 0, qpcPos = 0;
        hr = cap->GetBuffer(&data, &frames, &flags, &devPos, &qpcPos);
        if (FAILED(hr)) return;
        uint64_t skip = 0;
        if (!(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) && qpcPos) {
          // Where this packet belongs on the timeline, in sample frames.
          const int64_t expect = QpcToUs(Hns100ToQpc(qpcPos) - partStart) * rate / 1000000;
          if (expect > static_cast<int64_t>(written) + rate / 50) {  // >20ms gap: fill silence
            wav.WriteSilence(expect - written);
            silence += expect - written;
            written = expect;
          } else if (static_cast<int64_t>(written) > expect + rate / 20) {  // >50ms ahead: drop
            skip = std::min<uint64_t>(frames, written - expect);
          }
        }
        if (frames > skip) {
          const uint64_t keep = frames - skip;
          if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
            wav.WriteSilence(keep);
          } else {
            ToInt16(data + skip * inFrameBytes, static_cast<size_t>(keep) * ch, st, conv);
            wav.Write(conv.data(), static_cast<size_t>(keep));
          }
          written += keep;
        }
        dropped += skip;
        cap->ReleaseBuffer(frames);
      }
    };
    while (!stop_ && !lost) {
      Sleep(10);
      drain();
      if (FAILED(hr)) lost = true;  // AUDCLNT_E_DEVICE_INVALIDATED etc. (unplugged, format change)
      const int64_t now = QpcNow();
      if (now - lastHeader > MsToQpc(1000)) {
        wav.UpdateHeader();
        lastHeader = now;
      }
    }
    if (!lost) drain();
    const int64_t endQpc = QpcNow();
    client->Stop();
    // Pad to the end so the file spans the whole recording period.
    const int64_t endFrames = QpcToUs(endQpc - partStart) * rate / 1000000;
    if (endFrames > static_cast<int64_t>(written)) {
      wav.WriteSilence(endFrames - written);
      silence += endFrames - written;
      written = endFrames;
    }
    wav.Close();
    recording_ = false;
    CoTaskMemFree(wf);
    log_("audio_stop", endQpc,
         JObj()
             .Str("source", cfg_.kind)
             .Num("segment", cfg_.segment)
             .Num("part", part)
             .Str("file", rel)
             .Num("frames", static_cast<int64_t>(written))
             .Num("duration_us", static_cast<int64_t>(written) * 1000000 / rate)
             .Num("silence_filled_ms", static_cast<int64_t>(silence) * 1000 / rate)
             .Num("dropped_ms", static_cast<int64_t>(dropped) * 1000 / rate)
             .Str("reason", lost ? "device_lost" : "stopped")
             .Done());
    if (lost) {
      const std::string e = "device lost " + HexStr(static_cast<uint32_t>(hr)) + ", reconnecting";
      SetError(e);
      log_("audio_error", endQpc, JObj().Str("source", cfg_.kind).Num("segment", cfg_.segment).Str("reason", e).Done());
      waitMs(500);
      partStart = QpcNow();  // the next part starts a new file at this time
    }
  }
  if (SUCCEEDED(co)) CoUninitialize();
}

}  // namespace sc
