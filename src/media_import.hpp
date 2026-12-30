#pragma once
#include "core.hpp"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>

#include <atomic>

namespace sonance {

// ── Windows Native Media Foundation Decoder -> 16 kHz Mono Float32 PCM ──────
class MediaFileDecoder {
public:
  ~MediaFileDecoder() { close(); }

  bool open(const std::wstring &filePath, std::string &errOut) {
    close();
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    comInited_ = SUCCEEDED(hr);

    hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) {
      errOut = "无法初始化 Windows Media Foundation";
      close();
      return false;
    }
    mfStarted_ = true;

    hr = MFCreateSourceReaderFromURL(filePath.c_str(), nullptr, &reader_);
    if (FAILED(hr) || !reader_) {
      errOut = "暂不支持该音视频格式（建议使用 .wav / .mp3 / .m4a / .flac / .mp4）";
      close();
      return false;
    }

    reader_->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    hr = reader_->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
    if (FAILED(hr)) {
      errOut = "文件中未检测到音频轨道";
      close();
      return false;
    }

    IMFMediaType *outType = nullptr;
    hr = MFCreateMediaType(&outType);
    if (SUCCEEDED(hr) && outType) {
      outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
      outType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
      outType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 1);
      outType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 16000);
      outType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
      outType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
      outType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 16000 * 4);
      hr = reader_->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, outType);
      outType->Release();
    }
    if (FAILED(hr)) {
      errOut = "无法将该文件音频解码为 16 kHz PCM";
      close();
      return false;
    }

    // Query duration if available
    PROPVARIANT var;
    PropVariantInit(&var);
    if (SUCCEEDED(reader_->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &var))) {
      if (var.vt == VT_UI8) durationSec_ = (double)var.uhVal.QuadPart / 10000000.0;
      else if (var.vt == VT_I8) durationSec_ = (double)var.hVal.QuadPart / 10000000.0;
    }
    PropVariantClear(&var);
    return true;
  }

  size_t readChunk(std::vector<float> &out, size_t targetSamples = 16000 * 2) {
    out.clear();
    if (!reader_ || eof_) return 0;

    while (out.size() < targetSamples) {
      DWORD streamIdx = 0, flags = 0;
      LONGLONG ts = 0;
      IMFSample *sample = nullptr;
      HRESULT hr = reader_->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0,
                                       &streamIdx, &flags, &ts, &sample);
      if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
        if (sample) sample->Release();
        eof_ = true;
        break;
      }
      if (!sample) continue;

      IMFMediaBuffer *buf = nullptr;
      if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
        BYTE *ptr = nullptr;
        DWORD curLen = 0;
        if (SUCCEEDED(buf->Lock(&ptr, nullptr, &curLen)) && ptr && curLen >= 4) {
          size_t count = curLen / sizeof(float);
          const float *fp = reinterpret_cast<const float *>(ptr);
          out.insert(out.end(), fp, fp + count);
          buf->Unlock();
        }
        buf->Release();
      }
      sample->Release();
    }
    return out.size();
  }

  double durationSeconds() const { return durationSec_; }

  void close() {
    if (reader_) { reader_->Release(); reader_ = nullptr; }
    if (mfStarted_) { MFShutdown(); mfStarted_ = false; }
    if (comInited_) { CoUninitialize(); comInited_ = false; }
    eof_ = false;
    durationSec_ = 0.0;
  }

private:
  IMFSourceReader *reader_ = nullptr;
  bool mfStarted_ = false;
  bool comInited_ = false;
  bool eof_ = false;
  double durationSec_ = 0.0;
};

} // namespace sonance
