#pragma once
#include "core.hpp"
#include "onnxruntime_c_api.h"

#include <complex>
#include <numeric>

namespace sonance {

// ── Pure C++ 80-dim Kaldi-compatible Log-Mel Fbank (16 kHz, 25ms/10ms, CMN) ─
namespace fbank {

inline float hzToMel(float hz) { return 1127.0f * std::log(1.0f + hz / 700.0f); }
inline float melToHz(float mel) { return 700.0f * (std::exp(mel / 1127.0f) - 1.0f); }

inline void fft512(std::complex<float> *a) {
  constexpr int N = 512;
  for (int i = 1, j = 0; i < N; ++i) {
    int bit = N >> 1;
    for (; j & bit; bit >>= 1)
      j ^= bit;
    j ^= bit;
    if (i < j)
      std::swap(a[i], a[j]);
  }
  for (int len = 2; len <= N; len <<= 1) {
    float ang = -2.0f * 3.14159265358979323846f / (float)len;
    std::complex<float> wlen(std::cos(ang), std::sin(ang));
    for (int i = 0; i < N; i += len) {
      std::complex<float> w(1.0f, 0.0f);
      for (int j = 0; j < len / 2; ++j) {
        auto u = a[i + j];
        auto v = a[i + j + len / 2] * w;
        a[i + j] = u + v;
        a[i + j + len / 2] = u - v;
        w *= wlen;
      }
    }
  }
}

struct FilterBank80 {
  static constexpr int kNumBins = 80;
  static constexpr int kFftSize = 512;
  static constexpr int kSpecSize = kFftSize / 2 + 1;
  static constexpr int kFrameLen = 400; // 25ms @ 16kHz
  static constexpr int kFrameHop = 160; // 10ms @ 16kHz

  float window[kFrameLen]{};
  std::vector<std::pair<int, float>> melFilters[kNumBins];

  FilterBank80() {
    constexpr float pi = 3.14159265358979323846f;
    for (int i = 0; i < kFrameLen; ++i) {
      // Povey window = (0.5 - 0.5*cos(...))^0.85
      float hann = 0.5f - 0.5f * std::cos(2.0f * pi * (float)i / (float)(kFrameLen - 1));
      window[i] = std::pow(std::max(0.0f, hann), 0.85f);
    }
    float lowMel = hzToMel(20.0f);
    float highMel = hzToMel(7600.0f);
    float melStep = (highMel - lowMel) / (float)(kNumBins + 1);
    float binHz = 16000.0f / (float)kFftSize;

    for (int m = 0; m < kNumBins; ++m) {
      float left = melToHz(lowMel + (float)m * melStep);
      float center = melToHz(lowMel + (float)(m + 1) * melStep);
      float right = melToHz(lowMel + (float)(m + 2) * melStep);
      for (int k = 0; k < kSpecSize; ++k) {
        float hz = (float)k * binHz;
        float w = 0.0f;
        if (hz >= left && hz <= center && center > left)
          w = (hz - left) / (center - left);
        else if (hz > center && hz <= right && right > center)
          w = (right - hz) / (right - center);
        if (w > 1e-6f)
          melFilters[m].emplace_back(k, w);
      }
    }
  }

  // Returns number of frames; outFeats has shape [frames * 80]
  int compute(const float *pcm, size_t n, std::vector<float> &outFeats) const {
    outFeats.clear();
    if (!pcm || n < kFrameLen)
      return 0;
    int numFrames = (int)((n - kFrameLen) / kFrameHop) + 1;
    outFeats.resize((size_t)numFrames * kNumBins);

    std::complex<float> fftBuf[kFftSize];
    float power[kSpecSize];
    double mean[kNumBins]{};

    for (int f = 0; f < numFrames; ++f) {
      size_t off = (size_t)f * kFrameHop;
      // Remove DC per frame + pre-emphasis 0.97 + window
      float dc = 0.0f;
      for (int i = 0; i < kFrameLen; ++i)
        dc += pcm[off + i];
      dc /= (float)kFrameLen;

      float prev = pcm[off] - dc;
      for (int i = 0; i < kFrameLen; ++i) {
        float cur = pcm[off + i] - dc;
        float pre = (i == 0) ? (cur - 0.97f * cur) : (cur - 0.97f * prev);
        prev = cur;
        fftBuf[i] = std::complex<float>(pre * window[i], 0.0f);
      }
      for (int i = kFrameLen; i < kFftSize; ++i)
        fftBuf[i] = {0.0f, 0.0f};
      fft512(fftBuf);

      for (int k = 0; k < kSpecSize; ++k) {
        float re = fftBuf[k].real(), im = fftBuf[k].imag();
        power[k] = re * re + im * im;
      }

      float *row = &outFeats[(size_t)f * kNumBins];
      for (int m = 0; m < kNumBins; ++m) {
        float e = 0.0f;
        for (const auto &kv : melFilters[m])
          e += power[kv.first] * kv.second;
        float logE = std::log(std::max(e, 1e-10f));
        row[m] = logE;
        mean[m] += (double)logE;
      }
    }

    // Utterance-level Cepstral Mean Normalization (CMN)
    for (int m = 0; m < kNumBins; ++m)
      mean[m] /= (double)numFrames;
    for (int f = 0; f < numFrames; ++f) {
      float *row = &outFeats[(size_t)f * kNumBins];
      for (int m = 0; m < kNumBins; ++m)
        row[m] -= (float)mean[m];
    }
    return numFrames;
  }
};

inline const FilterBank80 &sharedFilterBank() {
  static FilterBank80 fb;
  return fb;
}

} // namespace fbank

// ── Dynamic ONNX Runtime Voiceprint Engine (zero static ORT dependency) ─────
struct SpeakerStats {
  size_t total = 0, extracted = 0, labeled = 0, skippedShort = 0, errors = 0, speakers = 0, truncated = 0,
         limited = 0, changes = 0;
  double seconds = 0, covered = 0;
  int percent() const {
    if (!(seconds > 0))
      return 0;
    double ratio = covered / seconds;
    return ratio >= 1. - 1.e-10 ? 100 : std::clamp(int(100 * ratio + 1.e-8), 0, 99);
  }
  int eligiblePercent() const { return total > skippedShort ? int(100 * labeled / (total - skippedShort)) : -1; }
  bool complete() const { return total && !errors && labeled == total && percent() == 100; }
};
class VoiceprintEngine {
public:
  ~VoiceprintEngine() { unload(); }

  bool load(const std::wstring &modelPath, const std::wstring &ortDllPath, std::string &errOut) {
    unload();
    dll_ = LoadLibraryW(ortDllPath.c_str());
    if (!dll_) {
      errOut = "未找到 onnxruntime.dll（请将其与声纹 .onnx 一同放入 models\\）";
      return false;
    }

    using GetApiBaseFn = const OrtApiBase *(ORT_API_CALL *)();
    auto getBase = reinterpret_cast<GetApiBaseFn>(GetProcAddress(dll_, "OrtGetApiBase"));
    if (!getBase) {
      errOut = "onnxruntime.dll 无效（缺少 OrtGetApiBase）";
      unload();
      return false;
    }

    // Request API version 17 (compatible across ORT 1.17 - 1.22+)
    api_ = getBase()->GetApi(17);
    if (!api_)
      api_ = getBase()->GetApi(ORT_API_VERSION);
    if (!api_) {
      errOut = "onnxruntime.dll 版本不兼容";
      unload();
      return false;
    }

    auto check = [&](OrtStatus *st) -> bool {
      if (!st)
        return true;
      errOut = api_->GetErrorMessage(st);
      api_->ReleaseStatus(st);
      return false;
    };

    if (!check(api_->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "sonance_vp", &env_))) {
      unload();
      return false;
    }
    if (!check(api_->CreateSessionOptions(&opts_))) {
      unload();
      return false;
    }
    if (auto *st = api_->SetIntraOpNumThreads(opts_, 4))
      api_->ReleaseStatus(st);
    if (auto *st = api_->SetSessionGraphOptimizationLevel(opts_, ORT_ENABLE_EXTENDED))
      api_->ReleaseStatus(st);

    if (!check(api_->CreateSession(env_, modelPath.c_str(), opts_, &session_))) {
      unload();
      return false;
    }

    if (!check(api_->GetAllocatorWithDefaultOptions(&alloc_))) {
      unload();
      return false;
    }
    if (!check(api_->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &memInfo_))) {
      unload();
      return false;
    }

    char *inName = nullptr;
    char *outName = nullptr;
    if (!check(api_->SessionGetInputName(session_, 0, alloc_, &inName)) ||
        !check(api_->SessionGetOutputName(session_, 0, alloc_, &outName))) {
      if (inName)
        (void)api_->AllocatorFree(alloc_, inName);
      if (outName)
        (void)api_->AllocatorFree(alloc_, outName);
      unload();
      return false;
    }
    inputName_ = inName;
    outputName_ = outName;
    (void)api_->AllocatorFree(alloc_, inName);
    (void)api_->AllocatorFree(alloc_, outName);
    loadedModel_ = modelPath;
    return true;
  }

  void unload() {
    if (api_) {
      if (memInfo_) {
        api_->ReleaseMemoryInfo(memInfo_);
        memInfo_ = nullptr;
      }
      if (session_) {
        api_->ReleaseSession(session_);
        session_ = nullptr;
      }
      if (opts_) {
        api_->ReleaseSessionOptions(opts_);
        opts_ = nullptr;
      }
      if (env_) {
        api_->ReleaseEnv(env_);
        env_ = nullptr;
      }
    }
    api_ = nullptr;
    alloc_ = nullptr;
    if (dll_) {
      FreeLibrary(dll_);
      dll_ = nullptr;
    }
    loadedModel_.clear();
  }

  bool isLoaded() const { return session_ != nullptr; }
  const std::wstring &loadedModel() const { return loadedModel_; }

  bool extractEmbedding(const float *pcm16k, size_t n, std::vector<float> &embOut) const {
    embOut.clear();
    if (!session_ || !api_ || !pcm16k || n < 6400)
      return false; // >= 0.4s

    std::vector<float> feats;
    int frames = fbank::sharedFilterBank().compute(pcm16k, n, feats);
    if (frames < 20)
      return false;

    int64_t shape[3] = {1, (int64_t)frames, 80};
    OrtValue *inTensor = nullptr;
    OrtStatus *st = api_->CreateTensorWithDataAsOrtValue(memInfo_, feats.data(), feats.size() * sizeof(float), shape,
                                                         3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &inTensor);
    if (st || !inTensor) {
      if (st)
        api_->ReleaseStatus(st);
      return false;
    }

    const char *inNames[1] = {inputName_.c_str()};
    const char *outNames[1] = {outputName_.c_str()};
    OrtValue *outTensor = nullptr;
    st = api_->Run(session_, nullptr, inNames, &inTensor, 1, outNames, 1, &outTensor);
    api_->ReleaseValue(inTensor);
    if (st || !outTensor) {
      if (st)
        api_->ReleaseStatus(st);
      return false;
    }

    OrtTensorTypeAndShapeInfo *info = nullptr;
    size_t elemCount = 0;
    ONNXTensorElementDataType type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    float *outData = nullptr;
    if (!api_->GetTensorTypeAndShape(outTensor, &info) && info) {
      if (auto e = api_->GetTensorElementType(info, &type))
        api_->ReleaseStatus(e);
      if (auto e = api_->GetTensorShapeElementCount(info, &elemCount))
        api_->ReleaseStatus(e);
      api_->ReleaseTensorTypeAndShapeInfo(info);
    }
    if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT && elemCount > 0 && elemCount <= 8192 &&
        !api_->GetTensorMutableData(outTensor, (void **)&outData) && outData) {
      embOut.assign(outData, outData + elemCount);
      // L2 normalize
      double norm = 0.0;
      for (float v : embOut)
        norm += (double)v * (double)v;
      norm = std::sqrt(norm);
      if (!std::isfinite(norm) || norm <= 1e-8)
        embOut.clear();
      else {
        for (float &v : embOut)
          v = (float)((double)v / norm);
      }
    }
    api_->ReleaseValue(outTensor);
    return !embOut.empty();
  }

  // Bounded audio windows and online cosine clustering in first-appearance order.
  int assignSpeakers(std::vector<TimedWord> &words,
                     const std::function<bool(size_t, size_t, std::vector<float> &)> &read,
                     const std::atomic<bool> &cancel, SpeakerStats &stats, std::atomic<float> &progress) const {
    stats = {};
    progress = 0;
    constexpr double simThreshold = 0.57, mergeThreshold = 0.52;

    if (!isLoaded() || words.empty())
      return 0;

    struct Seg {
      size_t startIdx = 0;
      size_t endIdx = 0; // exclusive
      double t0 = 0.0;
      double t1 = 0.0;
      int cluster = -1;
      double actual = 0;
    };

    std::vector<Seg> segs;
    size_t curStart = 0;
    bool inSeg = false;
    double segT0 = 0.0, segT1 = 0.0;

    auto isSentenceEnd = [](const std::string &t) {
      if (t == "\n" || t == "\n\n")
        return true;
      if (t.find("。") != std::string::npos || t.find("！") != std::string::npos || t.find("？") != std::string::npos)
        return true;
      if (!t.empty() && (t.back() == '.' || t.back() == '!' || t.back() == '?'))
        return true;
      return false;
    };

    for (auto &word : words)
      word.speakerId = 0;
    for (size_t i = 0; i < words.size(); ++i) {
      const auto &w = words[i];
      if (w.text == "\n" || w.text == "\n\n") {
        if (inSeg) {
          segs.push_back({curStart, i, segT0, segT1, -1});
          inSeg = false;
        }
        continue;
      }
      if (!inSeg) {
        curStart = i;
        segT0 = w.start;
        segT1 = w.end;
        inSeg = true;
      } else {
        // Also split if there is a long silence gap (> 1.1s) between words
        if (w.start - segT1 > 1.1 || w.end - segT0 > 6.0) {
          segs.push_back({curStart, i, segT0, segT1, -1});
          curStart = i;
          segT0 = w.start;
        }
        segT1 = std::max(segT1, w.end);
      }
      if (isSentenceEnd(w.text) && (segT1 - segT0) >= 0.9) {
        segs.push_back({curStart, i + 1, segT0, segT1, -1});
        inSeg = false;
      }
    }
    if (inSeg)
      segs.push_back({curStart, words.size(), segT0, segT1, -1});
    if (segs.empty())
      return 0;

    struct Cluster {
      std::vector<double> sum;
      double norm;
    };
    std::vector<Cluster> clusters;
    std::vector<float> pcm, emb;
    stats.total = segs.size();
    size_t done = 0;
    // At most one segment per word. No reallocation during a split.
    segs.reserve(words.size());
    while (done < segs.size()) {
      auto &seg = segs[done++];
      progress = 0.95f * float(seg.startIdx) / words.size();
      stats.seconds += std::max(0., seg.t1 - seg.t0);
      if (cancel)
        return 0;
      size_t begin = size_t(std::max(0., std::floor(seg.t0 * 16000)));
      size_t end = size_t(std::max(0., std::ceil(seg.t1 * 16000)));
      if (end <= begin || end - begin < 6400) {
        ++stats.skippedShort;
        continue;
      }
      if (end - begin > 192000 || !read(begin, end, pcm) || !usableVoiceWindow(end - begin, pcm.size()) ||
          !extractEmbedding(pcm.data(), pcm.size(), emb)) {
        ++stats.errors;
        continue;
      }
      seg.actual = std::min(std::max(0., seg.t1 - seg.t0), double(pcm.size()) / 16000.);
      bool shorter = pcm.size() < end - begin;
      // Probe two independent portions, then split at a word boundary only when dissimilar.
      if (!shorter && pcm.size() >= 48000 && seg.endIdx > seg.startIdx + 1 && !cancel) {
        size_t at = seg.startIdx + 1;
        double middle = seg.t0 + seg.actual * 0.5;
        for (size_t j = at + 1; j < seg.endIdx; ++j)
          if (std::abs(words[j].start - middle) < std::abs(words[at].start - middle))
            at = j;
        double boundary = words[at].start;
        auto n = std::llround((boundary - seg.t0) * 16000);
        if (n >= 20000 && n + 20000 <= int64_t(pcm.size())) {
          std::vector<float> left, right;
          if (extractEmbedding(pcm.data(), size_t(n), left) && !cancel &&
              extractEmbedding(pcm.data() + n, pcm.size() - n, right) && left.size() == right.size()) {
            double sim = 0;
            for (size_t j = 0; j < left.size(); ++j)
              sim += left[j] * right[j];
            if (sim < 0.42) {
              Seg tail{at, seg.endIdx, boundary, seg.t1, -1};
              seg.endIdx = at;
              seg.t1 = boundary;
              seg.actual = std::max(0., boundary - seg.t0);
              shorter = false;
              emb = std::move(left);
              segs.insert(segs.begin() + done, tail);
              ++stats.total;
              ++stats.changes;
              stats.seconds -= std::max(0., tail.t1 - tail.t0);
              // The right window is still cached for the next iteration.
            }
          }
        }
      }
      if (shorter)
        ++stats.truncated;
      ++stats.extracted;
      double best = simThreshold;
      size_t id = clusters.size();
      for (size_t k = 0; k < clusters.size(); ++k) {
        auto &c = clusters[k];
        if (c.sum.size() != emb.size() || c.norm <= 0)
          continue;
        double dot = 0;
        for (size_t j = 0; j < emb.size(); ++j)
          dot += c.sum[j] * emb[j];
        if (dot / c.norm > best) {
          best = dot / c.norm;
          id = k;
        }
      }
      if (id == clusters.size()) {
        if (seg.actual < 0.8) {
          ++stats.skippedShort;
          continue; // brief interjections cannot seed a new identity
        }
        if (clusters.size() >= 64) {
          ++stats.limited;
          continue;
        }
        clusters.push_back({std::vector<double>(emb.size()), 0});
      }
      auto &c = clusters[id];
      double sq = 0;
      for (size_t j = 0; j < emb.size(); ++j) {
        c.sum[j] += emb[j];
        sq += c.sum[j] * c.sum[j];
      }
      c.norm = std::sqrt(sq);
      seg.cluster = int(id + 1);
    }

    // Merge close centers once, preserving order of first appearance.
    std::vector<int> labels(clusters.size());
    int count = 0;
    for (size_t i = 0; i < clusters.size(); ++i) {
      if (cancel)
        return 0;
      auto &a = clusters[i];
      double best = mergeThreshold;
      size_t target = i;
      for (size_t j = 0; j < i; ++j) {
        auto &b = clusters[j];
        if (!b.norm || a.sum.size() != b.sum.size())
          continue;
        double dot = 0;
        for (size_t k = 0; k < a.sum.size(); ++k)
          dot += a.sum[k] * b.sum[k];
        double score = dot / (a.norm * b.norm);
        if (score > best) {
          best = score;
          target = j;
        }
      }
      if (target == i)
        labels[i] = ++count;
      else {
        labels[i] = labels[target];
        auto &b = clusters[target];
        double sq = 0;
        for (size_t k = 0; k < a.sum.size(); ++k) {
          b.sum[k] += a.sum[k];
          sq += b.sum[k] * b.sum[k];
        }
        b.norm = std::sqrt(sq);
        a.norm = 0;
      }
    }
    stats.speakers = count;
    progress = 0.99f;
    for (auto &seg : segs)
      if (seg.cluster > 0) {
        seg.cluster = labels[seg.cluster - 1];
        stats.covered += seg.actual;
        ++stats.labeled;
      }
    // Write back speakerId to TimedWords
    for (const auto &seg : segs) {
      for (size_t i = seg.startIdx; i < seg.endIdx; ++i) {
        words[i].speakerId = std::max(0, seg.cluster);
      }
    }
    return count;
  }

private:
  HMODULE dll_ = nullptr;
  const OrtApi *api_ = nullptr;
  OrtEnv *env_ = nullptr;
  OrtSessionOptions *opts_ = nullptr;
  OrtSession *session_ = nullptr;
  OrtAllocator *alloc_ = nullptr;
  OrtMemoryInfo *memInfo_ = nullptr;
  std::string inputName_;
  std::string outputName_;
  std::wstring loadedModel_;
};

} // namespace sonance
