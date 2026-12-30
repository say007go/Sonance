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
      if (var.vt == VT_UI8)
        durationSec_ = (double)var.uhVal.QuadPart / 10000000.0;
      else if (var.vt == VT_I8)
        durationSec_ = (double)var.hVal.QuadPart / 10000000.0;
    }
    PropVariantClear(&var);
    return true;
  }

  size_t readChunk(std::vector<float> &out, size_t targetSamples = 16000 * 2,
                   const std::atomic<bool> *cancel = nullptr) {
    out.clear();
    if (!reader_ || eof_ || failed_)
      return 0;

    while (out.size() < targetSamples) {
      if (cancel && *cancel)
        return 0;
      DWORD streamIdx = 0, flags = 0;
      LONGLONG ts = 0;
      IMFSample *sample = nullptr;
      HRESULT hr =
          reader_->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &streamIdx, &flags, &ts, &sample);
      if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED))) {
        failed_ = true;
        if (sample)
          sample->Release();
        break;
      }
      if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
        if (sample)
          sample->Release();
        eof_ = true;
        break;
      }
      if (!sample)
        continue;

      IMFMediaBuffer *buf = nullptr;
      if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
        BYTE *ptr = nullptr;
        DWORD curLen = 0;
        if (SUCCEEDED(buf->Lock(&ptr, nullptr, &curLen))) {
          if (!ptr || curLen % 4)
            failed_ = true;
          else if (curLen) {
            size_t count = curLen / sizeof(float);
            const float *fp = reinterpret_cast<const float *>(ptr);
            out.insert(out.end(), fp, fp + count);
          }
          buf->Unlock();
        } else
          failed_ = true;
        buf->Release();
      } else
        failed_ = true;
      sample->Release();
      if (failed_)
        break;
    }
    return out.size();
  }

  bool failed() const { return failed_; }
  double durationSeconds() const { return durationSec_; }

  void close() {
    if (reader_) {
      reader_->Release();
      reader_ = nullptr;
    }
    if (mfStarted_) {
      MFShutdown();
      mfStarted_ = false;
    }
    if (comInited_) {
      CoUninitialize();
      comInited_ = false;
    }
    failed_ = eof_ = false;
    durationSec_ = 0.0;
  }

private:
  IMFSourceReader *reader_ = nullptr;
  bool mfStarted_ = false;
  bool comInited_ = false;
  bool failed_ = false;
  bool eof_ = false;
  double durationSec_ = 0.0;
};

inline std::vector<std::wstring> recordingParts(const std::wstring &first) {
  std::vector<std::wstring> files{first};
  auto contents = readTextFileW(first + L".sonance.parts");
  if (contents.empty())
    return files;
  auto sep = first.find_last_of(L"\\/");
  auto dir = sep == std::wstring::npos ? std::wstring{} : first.substr(0, sep + 1);
  if (first.size() < dir.size() + 4)
    return {};
  auto base = first.substr(dir.size(), first.size() - dir.size() - 4);
  std::istringstream lines(contents);
  std::string line;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (line.empty())
      continue;
    auto name = utf8ToWide(line);
    if (name.find_first_of(L"\\/:") != std::wstring::npos ||
        name.find(base + L".part" + std::to_wstring(files.size() + 1)) != 0 || name.size() < 4 ||
        name.substr(name.size() - 4) != L".wav")
      return {};
    files.push_back(dir + name);
  }
  return files;
}

class RecordingWriter {
  WavWriter writer;
  std::vector<std::wstring> paths;
  uint32_t limit;

public:
  explicit RecordingWriter(uint32_t bytes = 2000000000u) : limit(bytes) {}
  bool open(const std::wstring &path, uint32_t rate) {
    paths.clear();
    if (rate != 16000 || !writer.open(path, rate))
      return false;
    paths.push_back(path);
    return true;
  }
  bool writeFloat(const float *pcm, size_t n) {
    if (paths.empty() || n > limit / 2)
      return false;
    if (writer.dataBytes() > limit - 2 * n) {
      if (!writer.close())
        return false;
      auto base = paths.front().substr(0, paths.front().size() - 4);
      auto path = availableStem(base + L".part" + std::to_wstring(paths.size() + 1)) + L".wav";
      if (!writer.open(path))
        return false;
      paths.push_back(path);
      std::string manifest;
      for (size_t i = 1; i < paths.size(); ++i)
        manifest += wideToUtf8(paths[i].substr(paths[i].find_last_of(L"\\/") + 1)) + "\n";
      if (!writeTextFileAtomicW(paths.front() + L".sonance.parts", manifest))
        return false;
    }
    return writer.writeFloat(pcm, n);
  }
  bool close() { return writer.close(); }
  const auto &parts() const { return paths; }
};

// Sequential reader for WAV files written by Sonance. The decoder handles other formats.
class RecordingReader {
  std::unique_ptr<FILE, decltype(&fclose)> f{nullptr, fclose};
  std::vector<int16_t> raw;
  uint64_t remaining = 0;
  std::vector<std::wstring> parts;
  size_t index = 0;
  bool advance() {
    const auto &path = parts[index++];
    auto bytes = getFileSizeW(path);
    if (bytes < 44 || bytes % 2)
      return false;
    remaining = (bytes - 44) / 2;
    f.reset(_wfopen(path.c_str(), L"rb"));
    return f && !_fseeki64(f.get(), 44, SEEK_SET);
  }

public:
  double duration = 0;
  bool failed = false;
  bool open(const std::wstring &path, const std::vector<std::wstring> &session = {}) {
    parts = session;
    if (parts.empty() || parts.front() != path)
      parts = {path};
    duration = 0;
    index = 0;
    failed = false;
    for (auto &part : parts) {
      auto bytes = getFileSizeW(part);
      if (bytes < 44 || bytes % 2)
        return false;
      duration += double(bytes - 44) / 32000;
    }
    return advance();
  }
  size_t read(std::vector<float> &out) {
    while (!remaining && index < parts.size()) {
      if (!advance()) {
        failed = true;
        return 0;
      }
    }
    raw.resize(std::min<uint64_t>(48000, remaining));
    if (raw.empty() || failed)
      return 0;
    auto n = fread(raw.data(), 2, raw.size(), f.get());
    if (n != raw.size()) {
      failed = true;
      return 0;
    }
    remaining -= n;
    out.resize(n);
    for (size_t i = 0; i < n; ++i)
      out[i] = raw[i] / 32768.f;
    return n;
  }
};

// Segments arrive in timestamp order. Keep only the current window plus decoder lookahead.
class SpeakerWindow {
  std::vector<float> samples, chunk;
  size_t base = 0;

public:
  template <class Next>
  bool get(size_t start, size_t end, std::vector<float> &out, Next next, const std::atomic<bool> &cancel) {
    if (start < base || end <= start || end - start > 16000 * 12)
      return false;
    while (base + samples.size() < end) {
      if (cancel)
        return false;
      size_t discard = std::min(start - base, samples.size());
      samples.erase(samples.begin(), samples.begin() + discard);
      base += discard;
      if (!next(chunk))
        break;
      samples.insert(samples.end(), chunk.begin(), chunk.end());
    }
    size_t avail = base + samples.size();
    if (avail < end) {
      if (avail <= start || !usableVoiceWindow(end - start, avail - start))
        return false;
      end = avail;
    }
    out.assign(samples.begin() + (start - base), samples.begin() + (end - base));
    return true;
  }
};

} // namespace sonance
