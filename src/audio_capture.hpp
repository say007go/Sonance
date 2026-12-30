#pragma once
#include "core.hpp"

#include <audioclient.h>
#include <initguid.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>

#include <atomic>
#include <deque>
#include <thread>

namespace sonance {

// ── Simple Anti-Aliased Linear Resampler to 16 kHz Mono Float ───────────────
class Resampler16k {
public:
  void reset(uint32_t inRate) {
    inRate_ = inRate > 0 ? inRate : 48000;
    phase_ = 0.0;
    lastIn_ = 0.0f;
    // Fourth-order Butterworth low-pass before decimation.
    double omega = 2 * 3.141592653589793 * 6900 / std::max(inRate_, 16000u);
    for (int i = 0; i < 2; ++i) {
      double q = i ? 1.306562965 : 0.541196100;
      double alpha = std::sin(omega) / (2 * q);
      auto &p = sections_[i];
      p = {};
      p.b = (1 - std::cos(omega)) / (2 * (1 + alpha));
      p.a1 = -2 * std::cos(omega) / (1 + alpha);
      p.a2 = (1 - alpha) / (1 + alpha);
    }
  }

  void process(const float *in, size_t n, std::vector<float> &out) {
    if (n == 0)
      return;
    if (inRate_ == 16000) {
      out.insert(out.end(), in, in + n);
      return;
    }
    const double step = (double)inRate_ / 16000.0;
    filtered_.resize(n);
    for (size_t i = 0; i < n; ++i) {
      double x = in[i];
      if (inRate_ > 16000)
        for (auto &p : sections_) {
          double y = p.b * x + p.z1;
          p.z1 = 2 * p.b * x - p.a1 * y + p.z2;
          p.z2 = p.b * x - p.a2 * y;
          x = y;
        }
      filtered_[i] = float(x);
    }

    while (phase_ < (double)n) {
      int idx = (int)std::floor(phase_);
      double frac = phase_ - (double)idx;
      float s0 = (idx <= 0) ? lastIn_ : filtered_[(size_t)(idx - 1)];
      float s1 = filtered_[(size_t)std::min((size_t)idx, n - 1)];
      out.push_back((float)(s0 + (s1 - s0) * frac));
      phase_ += step;
    }
    phase_ -= (double)n;
    lastIn_ = filtered_[n - 1];
  }

private:
  uint32_t inRate_ = 48000;
  double phase_ = 0.0;
  float lastIn_ = 0.0f;
  struct Section {
    double b, a1, a2, z1, z2;
  } sections_[2]{};
  std::vector<float> filtered_;
};

// ── Lightweight Mic Denoiser (HPF + Adaptive Noise Gate/Suppression + AGC) ──
inline float mixSample(float sys, float mic) {
  float sum = sys + mic;
  if (std::abs(sum) <= 0.8f)
    return sum;
  return std::copysign(0.8f + 0.2f * std::tanh(5 * (std::abs(sum) - 0.8f)), sum);
}
class MicProcessor {
public:
  void reset() {
    hpX1_ = hpY1_ = 0.0f;
    noiseFloor_ = 0.004f;
    gateGain_ = 1.0f;
    agcGain_ = 1.2f;
  }

  // Operates in-place on 16 kHz mono float frames (typically 320 samples = 20ms)
  void process(float *pcm, size_t n, bool denoiseEnabled) {
    if (!pcm || n == 0)
      return;

    // 1) 80 Hz High-pass filter (removes AC hum, desk rumble, DC offset)
    // alpha = RC / (RC + dt), RC = 1/(2*pi*80), dt = 1/16000 => ~0.9695
    constexpr float hpAlpha = 0.9695f;
    float sumSq = 0.0f;
    for (size_t i = 0; i < n; ++i) {
      float x = pcm[i];
      float y = hpAlpha * (hpY1_ + x - hpX1_);
      hpX1_ = x;
      hpY1_ = y;
      pcm[i] = y;
      sumSq += y * y;
    }
    float rms = std::sqrt(sumSq / (float)n);

    // 2) Adaptive noise floor & smooth soft suppression
    float targetGate = 1.0f;
    if (denoiseEnabled) {
      if (rms < noiseFloor_ * 1.4f) {
        noiseFloor_ = noiseFloor_ * 0.95f + rms * 0.05f;
      } else {
        noiseFloor_ = noiseFloor_ * 0.9992f + rms * 0.0008f;
      }
      noiseFloor_ = std::clamp(noiseFloor_, 0.0008f, 0.025f);
      float snr = rms / (noiseFloor_ + 1e-6f);
      if (snr < 1.6f) {
        targetGate = 0.08f; // ~-22 dB background suppression
      } else if (snr < 3.0f) {
        float t = (snr - 1.6f) / 1.4f;
        targetGate = 0.08f + 0.92f * t * t;
      } else {
        targetGate = 1.0f;
      }
    }

    // 3) Gentle AGC so laptop mic matches system audio loudness
    if (rms > noiseFloor_ * 2.5f && rms > 0.006f) {
      float desired = std::clamp(0.11f / rms, 0.7f, 4.0f);
      float rate = (desired < agcGain_) ? 0.15f : 0.04f;
      agcGain_ += (desired - agcGain_) * rate;
    }

    for (size_t i = 0; i < n; ++i) {
      float gRate = (targetGate > gateGain_) ? 0.025f : 0.003f;
      gateGain_ += (targetGate - gateGain_) * gRate;
      pcm[i] = std::tanh(pcm[i] * gateGain_ * agcGain_);
    }
  }

private:
  float hpX1_ = 0.0f;
  float hpY1_ = 0.0f;
  float noiseFloor_ = 0.004f;
  float gateGain_ = 1.0f;
  float agcGain_ = 1.2f;
};

// ── Single WASAPI Capture Stream (Loopback or Mic) ──────────────────────────
// Place packets on the recording clock. Late samples never overwrite emitted audio.
inline void placePacket(std::deque<float> &q, uint64_t emitted, int64_t start, const std::vector<float> &packet) {
  int64_t gap = start - int64_t(emitted + q.size());
  if (std::abs(gap) <= 8)
    gap = 0;
  if (gap > 0)
    q.insert(q.end(), size_t(gap), 0.f);
  size_t skip = gap < 0 ? std::min(packet.size(), size_t(-gap)) : 0;
  q.insert(q.end(), packet.begin() + skip, packet.end());
}

class WasapiStream {
public:
  ~WasapiStream() { close(); }

  bool open(IMMDeviceEnumerator *enumerator, bool loopback, std::string &errOut) {
    close();
    loopback_ = loopback;
    if (!enumerator) {
      errOut = "Device enumerator missing";
      return false;
    }

    EDataFlow flow = loopback ? eRender : eCapture;
    HRESULT hr = enumerator->GetDefaultAudioEndpoint(flow, eConsole, &device_);
    if (FAILED(hr) || !device_) {
      errOut = loopback ? "未找到默认播放设备" : "未找到默认麦克风设备";
      return false;
    }

    hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)&client_);
    if (FAILED(hr) || !client_) {
      errOut = loopback ? "无法激活播放设备音频流" : "无法激活麦克风（请检查系统麦克风权限）";
      close();
      return false;
    }

    hr = client_->GetMixFormat(&wfex_);
    if (FAILED(hr) || !wfex_) {
      errOut = "无法读取设备混音格式";
      close();
      return false;
    }

    channels_ = wfex_->nChannels;
    sampleRate_ = wfex_->nSamplesPerSec;
    bitsPerSample_ = wfex_->wBitsPerSample;
    isFloat_ = false;
    if (wfex_->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
      isFloat_ = true;
    } else if (wfex_->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
      if (wfex_->cbSize < 22) {
        errOut = "设备格式不完整";
        close();
        return false;
      }
      static constexpr GUID kSubFormatFloat = {
          0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
      auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wfex_);
      if (IsEqualGUID(ext->SubFormat, kSubFormatFloat))
        isFloat_ = true;
    }

    bool pcm = wfex_->wFormatTag == WAVE_FORMAT_PCM;
    if (wfex_->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
      auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wfex_);
      constexpr GUID kPCM = {1, 0, 0x0010, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
      pcm = IsEqualGUID(ext->SubFormat, kPCM);
    }
    if ((!pcm && !isFloat_) || wfex_->nBlockAlign != channels_ * (bitsPerSample_ / 8) ||
        (bitsPerSample_ != 16 && bitsPerSample_ != 24 && bitsPerSample_ != 32) ||
        (isFloat_ && bitsPerSample_ != 32) || !channels_ || !sampleRate_) {
      errOut = "设备音频格式不支持，请选择标准 PCM 格式";
      close();
      return false;
    }
    DWORD flags = loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
    REFERENCE_TIME dur = 2000000; // 200ms buffer
    hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, dur, 0, wfex_, nullptr);
    if (FAILED(hr)) {
      errOut = loopback ? "初始化内录流失败" : "初始化麦克风采集失败（可能权限被拒绝）";
      close();
      return false;
    }

    hr = client_->GetService(__uuidof(IAudioCaptureClient), (void **)&capture_);
    if (FAILED(hr) || !capture_) {
      errOut = "无法获取音频采集客户端";
      close();
      return false;
    }

    hr = client_->Start();
    if (FAILED(hr)) {
      errOut = "启动音频流失败";
      close();
      return false;
    }

    resampler_.reset(sampleRate_);
    return true;
  }

  // Returns false if device was invalidated/disconnected and needs reconnect
  bool drain16k(std::vector<float> &out16k, const std::function<void(uint64_t)> &emit) {
    if (!capture_)
      return false;
    UINT32 packetFrames = 0;
    HRESULT hr = capture_->GetNextPacketSize(&packetFrames);
    if (FAILED(hr))
      return false;

    while (packetFrames > 0) {
      BYTE *data = nullptr;
      UINT32 numFrames = 0;
      DWORD flags = 0;
      UINT64 stamp = 0;
      hr = capture_->GetBuffer(&data, &numFrames, &flags, nullptr, &stamp);
      if (FAILED(hr))
        return false;

      if (numFrames > 0) {
        monoBuf_.resize(numFrames);
        if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
          std::fill(monoBuf_.begin(), monoBuf_.end(), 0.0f);
        } else {
          convertToMonoFloat(data, numFrames, monoBuf_.data());
        }
        out16k.clear();
        resampler_.process(monoBuf_.data(), numFrames, out16k);
        emit((flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) ? 0 : stamp);
      }

      capture_->ReleaseBuffer(numFrames);
      hr = capture_->GetNextPacketSize(&packetFrames);
      if (FAILED(hr))
        return false;
    }
    return true;
  }

  void close() {
    if (client_)
      client_->Stop();
    if (capture_) {
      capture_->Release();
      capture_ = nullptr;
    }
    if (wfex_) {
      CoTaskMemFree(wfex_);
      wfex_ = nullptr;
    }
    if (client_) {
      client_->Release();
      client_ = nullptr;
    }
    if (device_) {
      device_->Release();
      device_ = nullptr;
    }
  }

  bool isOpen() const { return capture_ != nullptr; }
  uint32_t sampleRate() const { return sampleRate_; }

private:
  void convertToMonoFloat(const BYTE *data, UINT32 frames, float *dst) const {
    const uint32_t ch = std::max<uint32_t>(1, channels_);
    const float invCh = 1.0f / (float)ch;
    if (isFloat_ && bitsPerSample_ == 32) {
      const float *fp = reinterpret_cast<const float *>(data);
      for (UINT32 i = 0; i < frames; ++i) {
        float sum = 0.0f;
        for (uint32_t c = 0; c < ch; ++c)
          sum += fp[i * ch + c];
        dst[i] = sum * invCh;
      }
    } else if (bitsPerSample_ == 16) {
      const int16_t *sp = reinterpret_cast<const int16_t *>(data);
      for (UINT32 i = 0; i < frames; ++i) {
        float sum = 0.0f;
        for (uint32_t c = 0; c < ch; ++c)
          sum += (float)sp[i * ch + c] / 32768.0f;
        dst[i] = sum * invCh;
      }
    } else if (bitsPerSample_ == 24) {
      for (UINT32 i = 0; i < frames; ++i) {
        float sum = 0;
        for (uint32_t c = 0; c < ch; ++c) {
          auto *p = data + 3 * (i * ch + c);
          int v = p[0] | (p[1] << 8) | (p[2] << 16);
          if (v & 0x800000)
            v -= 0x1000000;
          sum += float(v) / 8388608.f;
        }
        dst[i] = sum * invCh;
      }
    } else if (bitsPerSample_ == 32) {
      const int32_t *ip = reinterpret_cast<const int32_t *>(data);
      for (UINT32 i = 0; i < frames; ++i) {
        float sum = 0.0f;
        for (uint32_t c = 0; c < ch; ++c)
          sum += (float)ip[i * ch + c] / 2147483648.0f;
        dst[i] = sum * invCh;
      }
    } else {
      std::fill(dst, dst + frames, 0.0f);
    }
  }

  bool loopback_ = true;
  IMMDevice *device_ = nullptr;
  IAudioClient *client_ = nullptr;
  IAudioCaptureClient *capture_ = nullptr;
  WAVEFORMATEX *wfex_ = nullptr;
  uint32_t channels_ = 2;
  uint32_t sampleRate_ = 48000;
  uint16_t bitsPerSample_ = 32;
  bool isFloat_ = true;
  Resampler16k resampler_;
  std::vector<float> monoBuf_;
};

// ── IMMNotificationClient for Hot Device Switching ──────────────────────────
class DeviceNotifier final : public IMMNotificationClient {
public:
  std::atomic<bool> renderChanged{false};
  std::atomic<bool> captureChanged{false};

  ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG r = --ref_;
    if (r == 0)
      delete this;
    return r;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv)
      return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
      *ppv = static_cast<IMMNotificationClient *>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
    if (role == eConsole) {
      if (flow == eRender)
        renderChanged.store(true);
      else if (flow == eCapture)
        captureChanged.store(true);
    }
    return S_OK;
  }

private:
  std::atomic<ULONG> ref_{1};
};

// ── Capture Manager with QPC-Locked Timeline & Hot-Switch Auto-Reconnect ────
class AudioCaptureManager {
public:
  using PcmCallback = std::function<void(const float *pcm16k, size_t count)>;
  using EventCallback = std::function<void(const std::wstring &message)>;

  // Before acceptance the worker owns only its startup context and local COM objects.
  // A late device open can never access the cancelled recording or the window.
  struct Startup {
    AudioSource source;
    std::atomic<bool> done{false}, ok{false}, decided{false};
    AudioCaptureManager *owner = nullptr;
    std::string error;
#ifdef SONANCE_QA
    unsigned delayMs = 0;
    std::shared_ptr<std::atomic<int>> simulated;
#endif
  };
#ifdef SONANCE_QA
  unsigned delayMs = 0;
  std::shared_ptr<std::atomic<int>> simulated;
#endif
  ~AudioCaptureManager() { stop(); }

  bool start(AudioSource source, bool micDenoise, PcmCallback onPcm, EventCallback onEvent, std::string &errOut,
             const std::atomic<bool> &cancel, unsigned timeoutMs = 15000) {
    stop();
    source_ = source;
    micDenoise_.store(micDenoise);
    paused_.store(false);
    onPcm_ = std::move(onPcm);
    onEvent_ = std::move(onEvent);
    level_.store(0.0f);
    elapsedSec_.store(0.0);
    failed = false;
    missing = 0;
    running_.store(true);

    auto init = std::make_shared<Startup>();
    init->source = source;
#ifdef SONANCE_QA
    init->delayMs = delayMs;
    init->simulated = simulated;
#endif
    auto context = new std::shared_ptr<Startup>(init);
    worker_ = CreateThread(nullptr, 0, workerEntry, context, 0, nullptr);
    if (!worker_) {
      delete context;
      running_ = false;
      errOut = "无法启动音频线程";
      return false;
    }
    auto start = GetTickCount64();
    while (!init->done && !cancel && GetTickCount64() - start < timeoutMs)
      Sleep(5);
    if (cancel || !init->done || !init->ok) {
      bool ready = init->done.load();
      errOut = cancel ? "已取消录音准备" : ready ? init->error : "音频设备初始化超时";
      running_ = false;
      init->decided = true;
      CloseHandle(worker_);
      worker_ = nullptr;
      return false;
    }
    init->owner = this;
    init->decided = true;
    return true;
  }

  void stop() {
    running_.store(false);
    if (worker_) {
      WaitForSingleObject(worker_, INFINITE);
      CloseHandle(worker_);
      worker_ = nullptr;
    }
    level_.store(0.0f);
  }

  void setMicDenoise(bool v) { micDenoise_.store(v); }
  void setPaused(bool v) {
    paused_.store(v);
    if (v)
      level_.store(0.0f);
  }
  bool isPaused() const { return paused_.load(); }
  std::atomic<bool> failed{false};
  std::atomic<unsigned> missing{0};
  float currentLevel() const { return level_.load(); }
  double elapsedSeconds() const { return elapsedSec_.load(); }
  uint32_t activeSampleRate() const { return activeSampleRate_.load(); }

private:
  static DWORD WINAPI workerEntry(void *context) {
    std::unique_ptr<std::shared_ptr<Startup>> ref(static_cast<std::shared_ptr<Startup> *>(context));
    try {
      initialize(**ref);
    } catch (...) {
      if (!(*ref)->done) {
        (*ref)->ok = false;
        (*ref)->done = true;
      }
    }
    return 0;
  }
  static void initialize(Startup &init) {
    auto &initErr = init.error;
    auto &initOk = init.ok;
    auto &initDone = init.done;
    const auto source_ = init.source;
#ifdef SONANCE_QA
    if (init.simulated) {
      Sleep(init.delayMs);
      initOk = true;
      initDone = true;
      while (!init.decided)
        Sleep(1);
      *init.simulated = init.owner ? 1 : -1;
      return;
    }
#endif
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                  (void **)&enumerator);
    if (FAILED(hr) || !enumerator) {
      initErr = "无法初始化 Windows 音频设备枚举器";
      initOk.store(false);
      initDone.store(true);
      if (SUCCEEDED(comHr))
        CoUninitialize();
      return;
    }

    auto *notifier = new DeviceNotifier();
    enumerator->RegisterEndpointNotificationCallback(notifier);

    WasapiStream sysStream;
    WasapiStream micStream;
    MicProcessor micProc;
    micProc.reset();

    bool needSys = (source_ == AudioSource::SystemOnly || source_ == AudioSource::SystemAndMic);
    bool needMic = (source_ == AudioSource::MicOnly || source_ == AudioSource::SystemAndMic);

    std::string e1, e2;
    bool okSys = !needSys || sysStream.open(enumerator, true, e1);
    bool okMic = !needMic || micStream.open(enumerator, false, e2);

    if (!okSys || !okMic) {
      initErr = !okSys ? e1 : e2;
      sysStream.close();
      micStream.close();
      enumerator->UnregisterEndpointNotificationCallback(notifier);
      notifier->Release();
      enumerator->Release();
      initOk.store(false);
      initDone.store(true);
      if (SUCCEEDED(comHr))
        CoUninitialize();
      return;
    }

    initOk = true;
    initDone = true;
    while (!init.decided)
      Sleep(1);
    if (init.owner) {
      try {
        init.owner->captureLoop(sysStream, micStream, micProc, enumerator, notifier, needSys, needMic);
      } catch (...) {
        init.owner->failed = true;
      }
    }
    sysStream.close();
    micStream.close();
    enumerator->UnregisterEndpointNotificationCallback(notifier);
    notifier->Release();
    enumerator->Release();
    if (SUCCEEDED(comHr))
      CoUninitialize();
  }

  void captureLoop(WasapiStream &sysStream, WasapiStream &micStream, MicProcessor &micProc,
                   IMMDeviceEnumerator *enumerator, DeviceNotifier *notifier, bool needSys, bool needMic) {
    activeSampleRate_.store(needSys ? sysStream.sampleRate() : micStream.sampleRate());
    LARGE_INTEGER freq{}, tPrev{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&tPrev);

    double activeElapsed = 0.0;
    uint64_t totalPushed = 0;
    std::deque<float> sysQ, micQ;
    std::vector<float> tmpSys, tmpMic, mixed, micFrame(320);
    ULONGLONG sysRetry = 0, micRetry = 0;
    unsigned sysDelay = 0, micDelay = 0;
    ULONGLONG previousActive = 0;
    QueryUnbiasedInterruptTime(&previousActive);
    double clockSeconds = 0;
    auto collect = [&](WasapiStream &stream, bool system, bool changed, std::vector<float> &tmp,
                       std::deque<float> &queue, ULONGLONG &retry, unsigned &delay) {
      auto tick = GetTickCount64();
      if (changed) {
        stream.close();
        retry = 0;
        queue.clear();
      }
      tmp.clear();
      unsigned bit = system ? 1u : 2u;
      if (stream.isOpen() && stream.drain16k(tmp, [&](uint64_t stamp) {
            if (paused_)
              return;
            double age = clockSeconds - double(stamp) / 1.e7;
            int64_t pos = stamp && age >= -0.05 && age <= 31 ? std::llround((activeElapsed - age) * 16000)
                                                             : int64_t(totalPushed + queue.size());
            placePacket(queue, totalPushed, pos, tmp);
          }))
        return;
      missing.fetch_or(bit);
      if (tick < retry)
        return;
      std::string err;
      if (stream.open(enumerator, system, err)) {
        if (system || !needSys)
          activeSampleRate_ = stream.sampleRate();
        missing.fetch_and(~bit);
        retry = delay = 0;
        if (!system)
          micProc.reset();
        if (onEvent_)
          onEvent_(system ? L"播放设备已重新连接" : L"麦克风已重新连接");
      } else {
        delay = std::min(5000u, delay ? delay * 2 : 250u);
        retry = tick + delay;
        if (onEvent_ && (delay == 250 || delay == 5000))
          onEvent_(system ? L"播放设备不可用，系统声缺失，正在重连" : L"麦克风不可用，麦克风声音缺失，正在重连");
      }
    };

    for (;;) {
      if (running_)
        Sleep(10);
      bool finalPass = !running_;

      LARGE_INTEGER now{};
      QueryPerformanceCounter(&now);
      double dt = (double)(now.QuadPart - tPrev.QuadPart) / (double)freq.QuadPart;
      tPrev = now;
      if (dt < 0)
        dt = 0;
      ULONGLONG unbiased = 0;
      QueryUnbiasedInterruptTime(&unbiased);
      double awake = unbiased >= previousActive ? (unbiased - previousActive) / 1.e7 : dt;
      previousActive = unbiased;
      if (dt - awake > 0.5) {
        dt = awake;
        if (onEvent_)
          onEvent_(L"已排除系统休眠时长");
      }
      if (dt > 0.5 && !paused_ && onEvent_)
        onEvent_(L"音频采集延迟，缺失部分将补静音");
      clockSeconds = double(now.QuadPart) / freq.QuadPart;
      if (!paused_)
        activeElapsed += dt;
      if (needSys)
        collect(sysStream, true, notifier->renderChanged.exchange(false), tmpSys, sysQ, sysRetry, sysDelay);
      if (needMic)
        collect(micStream, false, notifier->captureChanged.exchange(false), tmpMic, micQ, micRetry, micDelay);

      // While paused: discard incoming packets, freeze timeline, zero level meter
      bool paused = paused_.load();
      if (paused)
        level_.store(0.f);

      // Advance QPC monotonic active timeline (zero drift on silence or pause/resume!)

      elapsedSec_.store(activeElapsed);
      uint64_t expected = (uint64_t)std::floor(activeElapsed * 16000.0);

      // Allow the device 40 ms to deliver its last packets. Drain on normal stop.
      if (!paused && !finalPass)
        expected = expected > 640 ? expected - 640 : 0;
      while (expected > totalPushed + 319) {
        constexpr size_t frameN = 320; // 20ms @ 16kHz
        mixed.assign(frameN, 0.0f);

        if (needSys) {
          size_t avail = std::min(frameN, sysQ.size());
          for (size_t i = 0; i < avail; ++i) {
            mixed[i] = sysQ.front();
            sysQ.pop_front();
          }
        }

        if (needMic) {
          micFrame.assign(frameN, 0.0f);
          size_t avail = std::min(frameN, micQ.size());
          for (size_t i = 0; i < avail; ++i) {
            micFrame[i] = micQ.front();
            micQ.pop_front();
          }
          micProc.process(micFrame.data(), frameN, micDenoise_.load());
          if (needSys) {
            for (size_t i = 0; i < frameN; ++i) {
              mixed[i] = mixSample(mixed[i], micFrame[i]);
            }
          } else {
            mixed.swap(micFrame);
          }
        }

        // Level meter RMS
        float sq = 0.0f;
        for (float v : mixed)
          sq += v * v;
        float rms = std::sqrt(sq / (float)frameN);
        float norm = std::clamp(rms * 4.5f, 0.0f, 1.0f);
        float prev = level_.load();
        level_.store(norm > prev ? norm : prev * 0.82f + norm * 0.18f);

        if (onPcm_)
          onPcm_(mixed.data(), frameN);
        totalPushed += frameN;
      }
      if (paused) {
        sysQ.clear();
        micQ.clear();
        level_.store(0);
      }
      if (finalPass)
        break;
    }
  }

  AudioSource source_ = AudioSource::SystemOnly;
  std::atomic<bool> micDenoise_{true};
  std::atomic<bool> paused_{false};
  std::atomic<bool> running_{false};
  std::atomic<float> level_{0.0f};
  std::atomic<double> elapsedSec_{0.0};
  std::atomic<uint32_t> activeSampleRate_{48000};
  PcmCallback onPcm_;
  EventCallback onEvent_;
  HANDLE worker_ = nullptr;
};

} // namespace sonance
