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
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) std::swap(a[i], a[j]);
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
        if (hz >= left && hz <= center && center > left) w = (hz - left) / (center - left);
        else if (hz > center && hz <= right && right > center) w = (right - hz) / (right - center);
        if (w > 1e-6f) melFilters[m].emplace_back(k, w);
      }
    }
  }

  // Returns number of frames; outFeats has shape [frames * 80]
  int compute(const float *pcm, size_t n, std::vector<float> &outFeats) const {
    outFeats.clear();
    if (!pcm || n < kFrameLen) return 0;
    int numFrames = (int)((n - kFrameLen) / kFrameHop) + 1;
    outFeats.resize((size_t)numFrames * kNumBins);

    std::complex<float> fftBuf[kFftSize];
    float power[kSpecSize];
    double mean[kNumBins]{};

    for (int f = 0; f < numFrames; ++f) {
      size_t off = (size_t)f * kFrameHop;
      // Remove DC per frame + pre-emphasis 0.97 + window
      float dc = 0.0f;
      for (int i = 0; i < kFrameLen; ++i) dc += pcm[off + i];
      dc /= (float)kFrameLen;

      float prev = pcm[off] - dc;
      for (int i = 0; i < kFrameLen; ++i) {
        float cur = pcm[off + i] - dc;
        float pre = (i == 0) ? (cur - 0.97f * cur) : (cur - 0.97f * prev);
        prev = cur;
        fftBuf[i] = std::complex<float>(pre * window[i], 0.0f);
      }
      for (int i = kFrameLen; i < kFftSize; ++i) fftBuf[i] = {0.0f, 0.0f};
      fft512(fftBuf);

      for (int k = 0; k < kSpecSize; ++k) {
        float re = fftBuf[k].real(), im = fftBuf[k].imag();
        power[k] = re * re + im * im;
      }

      float *row = &outFeats[(size_t)f * kNumBins];
      for (int m = 0; m < kNumBins; ++m) {
        float e = 0.0f;
        for (const auto &kv : melFilters[m]) e += power[kv.first] * kv.second;
        float logE = std::log(std::max(e, 1e-10f));
        row[m] = logE;
        mean[m] += (double)logE;
      }
    }

    // Utterance-level Cepstral Mean Normalization (CMN)
    for (int m = 0; m < kNumBins; ++m) mean[m] /= (double)numFrames;
    for (int f = 0; f < numFrames; ++f) {
      float *row = &outFeats[(size_t)f * kNumBins];
      for (int m = 0; m < kNumBins; ++m) row[m] -= (float)mean[m];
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
    if (!api_) api_ = getBase()->GetApi(ORT_API_VERSION);
    if (!api_) {
      errOut = "onnxruntime.dll 版本不兼容";
      unload();
      return false;
    }

    auto check = [&](OrtStatus *st) -> bool {
      if (!st) return true;
      errOut = api_->GetErrorMessage(st);
      api_->ReleaseStatus(st);
      return false;
    };

    if (!check(api_->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "sonance_vp", &env_))) { unload(); return false; }
    if (!check(api_->CreateSessionOptions(&opts_))) { unload(); return false; }
    (void)api_->SetIntraOpNumThreads(opts_, 4);
    (void)api_->SetSessionGraphOptimizationLevel(opts_, ORT_ENABLE_EXTENDED);

    if (!check(api_->CreateSession(env_, modelPath.c_str(), opts_, &session_))) {
      unload();
      return false;
    }

    if (!check(api_->GetAllocatorWithDefaultOptions(&alloc_))) { unload(); return false; }
    if (!check(api_->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &memInfo_))) {
      unload();
      return false;
    }

    char *inName = nullptr;
    char *outName = nullptr;
    if (!check(api_->SessionGetInputName(session_, 0, alloc_, &inName)) ||
        !check(api_->SessionGetOutputName(session_, 0, alloc_, &outName))) {
      if (inName) (void)api_->AllocatorFree(alloc_, inName);
      if (outName) (void)api_->AllocatorFree(alloc_, outName);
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
      if (memInfo_) { api_->ReleaseMemoryInfo(memInfo_); memInfo_ = nullptr; }
      if (session_) { api_->ReleaseSession(session_); session_ = nullptr; }
      if (opts_) { api_->ReleaseSessionOptions(opts_); opts_ = nullptr; }
      if (env_) { api_->ReleaseEnv(env_); env_ = nullptr; }
    }
    api_ = nullptr;
    alloc_ = nullptr;
    if (dll_) { FreeLibrary(dll_); dll_ = nullptr; }
    loadedModel_.clear();
  }

  bool isLoaded() const { return session_ != nullptr; }
  const std::wstring &loadedModel() const { return loadedModel_; }

  bool extractEmbedding(const float *pcm16k, size_t n, std::vector<float> &embOut) const {
    embOut.clear();
    if (!session_ || !api_ || !pcm16k || n < 6400) return false; // >= 0.4s

    std::vector<float> feats;
    int frames = fbank::sharedFilterBank().compute(pcm16k, n, feats);
    if (frames < 20) return false;

    int64_t shape[3] = {1, (int64_t)frames, 80};
    OrtValue *inTensor = nullptr;
    OrtStatus *st = api_->CreateTensorWithDataAsOrtValue(
        memInfo_, feats.data(), feats.size() * sizeof(float), shape, 3,
        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &inTensor);
    if (st || !inTensor) {
      if (st) api_->ReleaseStatus(st);
      return false;
    }

    const char *inNames[1] = {inputName_.c_str()};
    const char *outNames[1] = {outputName_.c_str()};
    OrtValue *outTensor = nullptr;
    st = api_->Run(session_, nullptr, inNames, &inTensor, 1, outNames, 1, &outTensor);
    api_->ReleaseValue(inTensor);
    if (st || !outTensor) {
      if (st) api_->ReleaseStatus(st);
      return false;
    }

    OrtTensorTypeAndShapeInfo *info = nullptr;
    size_t elemCount = 0;
    float *outData = nullptr;
    if (!api_->GetTensorTypeAndShape(outTensor, &info) && info) {
      (void)api_->GetTensorShapeElementCount(info, &elemCount);
      api_->ReleaseTensorTypeAndShapeInfo(info);
    }
    if (elemCount > 0 && !api_->GetTensorMutableData(outTensor, (void **)&outData) && outData) {
      embOut.assign(outData, outData + elemCount);
      // L2 normalize
      double norm = 0.0;
      for (float v : embOut) norm += (double)v * (double)v;
      norm = std::sqrt(norm);
      if (norm > 1e-8) {
        for (float &v : embOut) v = (float)((double)v / norm);
      }
    }
    api_->ReleaseValue(outTensor);
    return !embOut.empty();
  }

  // Read 16 kHz mono 16-bit PCM WAV file into float vector
  static bool readWav16k(const std::wstring &wavPath, std::vector<float> &out) {
    out.clear();
    FILE *f = _wfopen(wavPath.c_str(), L"rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 44) { fclose(f); return false; }
    fseek(f, 44, SEEK_SET);
    size_t samples = (size_t)(sz - 44) / sizeof(int16_t);
    std::vector<int16_t> raw(samples);
    size_t rd = fread(raw.data(), sizeof(int16_t), samples, f);
    fclose(f);
    out.resize(rd);
    for (size_t i = 0; i < rd; ++i) out[i] = (float)raw[i] / 32768.0f;
    return !out.empty();
  }

  // Segment words into natural sentences, extract embeddings, and cluster speakers (AHC)
  int assignSpeakers(std::vector<TimedWord> &words, const std::vector<float> &pcm16k,
                     float simThreshold = 0.52f) const {
    if (!isLoaded() || words.empty() || pcm16k.size() < 8000) return 0;

    struct Seg {
      size_t startIdx = 0;
      size_t endIdx = 0; // exclusive
      double t0 = 0.0;
      double t1 = 0.0;
      std::vector<float> emb;
      int cluster = -1;
    };

    std::vector<Seg> segs;
    size_t curStart = 0;
    bool inSeg = false;
    double segT0 = 0.0, segT1 = 0.0;

    auto isSentenceEnd = [](const std::string &t) {
      if (t == "\n" || t == "\n\n") return true;
      if (t.find("。") != std::string::npos || t.find("！") != std::string::npos ||
          t.find("？") != std::string::npos) return true;
      if (!t.empty() && (t.back() == '.' || t.back() == '!' || t.back() == '?')) return true;
      return false;
    };

    for (size_t i = 0; i < words.size(); ++i) {
      const auto &w = words[i];
      if (w.text == "\n" || w.text == "\n\n") {
        if (inSeg) {
          segs.push_back({curStart, i, segT0, segT1, {}, -1});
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
        if (w.start - segT1 > 1.1 && (segT1 - segT0) >= 0.8) {
          segs.push_back({curStart, i, segT0, segT1, {}, -1});
          curStart = i;
          segT0 = w.start;
        }
        segT1 = std::max(segT1, w.end);
      }
      if (isSentenceEnd(w.text) && (segT1 - segT0) >= 0.9) {
        segs.push_back({curStart, i + 1, segT0, segT1, {}, -1});
        inSeg = false;
      }
    }
    if (inSeg) segs.push_back({curStart, words.size(), segT0, segT1, {}, -1});
    if (segs.empty()) return 0;

    // Extract voiceprint embeddings for each valid segment
    std::vector<size_t> validIdx;
    for (size_t si = 0; si < segs.size(); ++si) {
      size_t s0 = (size_t)std::max(0.0, std::floor(segs[si].t0 * 16000.0));
      size_t s1 = (size_t)std::min((double)pcm16k.size(), std::ceil(segs[si].t1 * 16000.0));
      if (s1 > s0 && (s1 - s0) >= 6400) { // >= 0.4s
        if (extractEmbedding(pcm16k.data() + s0, s1 - s0, segs[si].emb)) {
          validIdx.push_back(si);
        }
      }
    }
    if (validIdx.empty()) return 0;

    // Cosine similarity helper
    auto cosSim = [](const std::vector<float> &a, const std::vector<float> &b) -> float {
      if (a.size() != b.size() || a.empty()) return -1.0f;
      double d = 0.0;
      for (size_t i = 0; i < a.size(); ++i) d += (double)a[i] * (double)b[i];
      return (float)d;
    };

    // Average-linkage Agglomerative Hierarchical Clustering (AHC)
    std::vector<std::vector<size_t>> clusters;
    for (size_t vi : validIdx) clusters.push_back({vi});

    while (clusters.size() > 1) {
      float bestSim = -2.0f;
      size_t bestA = 0, bestB = 0;
      for (size_t a = 0; a < clusters.size(); ++a) {
        for (size_t b = a + 1; b < clusters.size(); ++b) {
          double sum = 0.0;
          size_t cnt = 0;
          for (size_t ia : clusters[a]) {
            for (size_t ib : clusters[b]) {
              sum += cosSim(segs[ia].emb, segs[ib].emb);
              ++cnt;
            }
          }
          float avg = (cnt > 0) ? (float)(sum / (double)cnt) : -1.0f;
          if (avg > bestSim) { bestSim = avg; bestA = a; bestB = b; }
        }
      }
      if (bestSim < simThreshold) break;
      clusters[bestA].insert(clusters[bestA].end(), clusters[bestB].begin(), clusters[bestB].end());
      clusters.erase(clusters.begin() + (ptrdiff_t)bestB);
    }

    // Order clusters by earliest appearance so first speaker is always 说话人 1
    std::sort(clusters.begin(), clusters.end(), [](const auto &a, const auto &b) {
      size_t ma = *std::min_element(a.begin(), a.end());
      size_t mb = *std::min_element(b.begin(), b.end());
      return ma < mb;
    });

    for (size_t ci = 0; ci < clusters.size(); ++ci) {
      for (size_t si : clusters[ci]) segs[si].cluster = (int)(ci + 1);
    }

    // Propagate speaker label to very short segments from nearest labeled neighbor
    for (size_t si = 0; si < segs.size(); ++si) {
      if (segs[si].cluster > 0) continue;
      int bestSpk = 1;
      double bestDist = 1e9;
      for (size_t sj = 0; sj < segs.size(); ++sj) {
        if (segs[sj].cluster <= 0) continue;
        double d = std::fabs(segs[si].t0 - segs[sj].t0);
        if (d < bestDist) { bestDist = d; bestSpk = segs[sj].cluster; }
      }
      segs[si].cluster = bestSpk;
    }

    // Write back speakerId to TimedWords
    for (const auto &seg : segs) {
      for (size_t i = seg.startIdx; i < seg.endIdx; ++i) {
        words[i].speakerId = seg.cluster;
      }
    }
    return (int)clusters.size();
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
