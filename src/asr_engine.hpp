#pragma once
#include "core.hpp"
#include "tinyasr.h"

#include <atomic>
#include <functional>

namespace sonance {

struct AsrModelEntry {
  std::wstring filePath;
  std::wstring fileName;
  std::string langCode;     // e.g. "zh", "en"
  std::wstring displayName; // e.g. L"简体中文 (zh)"
  uint64_t sizeBytes = 0;
};

struct VoiceprintEntry {
  std::wstring filePath;
  std::wstring displayName;
  bool runtimeReady = false; // onnxruntime.dll present alongside
};

struct ScannedModels {
  std::wstring modelsDir;
  std::wstring vadPath;
  std::wstring paraPath;
  std::vector<AsrModelEntry> asrModels;
  std::vector<VoiceprintEntry> voiceprintModels;

  bool hasRunnableAsr() const { return !vadPath.empty() && !asrModels.empty(); }
};

inline std::wstring friendlyLangName(const std::string &code) {
  if (code == "zh" || code == "zh-Hans")
    return L"简体中文 (" + utf8ToWide(code) + L")";
  if (code == "zh-Hant")
    return L"繁體中文 (" + utf8ToWide(code) + L")";
  if (code == "en")
    return L"English (en)";
  if (code == "ja")
    return L"日本語 (ja)";
  if (code == "ko")
    return L"한국어 (ko)";
  if (code == "yue")
    return L"粤语 (yue)";
  if (code == "ru")
    return L"Русский (ru)";
  if (code == "de")
    return L"Deutsch (de)";
  if (code == "fr")
    return L"Français (fr)";
  if (code == "es")
    return L"Español (es)";
  return utf8ToWide(code);
}

inline std::string inferLangFromFileName(const std::wstring &fname) {
  std::string s = wideToUtf8(fname);
  size_t dot = s.rfind('.');
  if (dot != std::string::npos)
    s = s.substr(0, dot);
  // strip common prefixes if any
  if (s.rfind("tinyasr_", 0) == 0)
    s = s.substr(8);
  if (s.rfind("tinyasr-", 0) == 0)
    s = s.substr(8);
  if (s.empty())
    return "zh";
  return s;
}

inline ScannedModels scanModelsDir(const std::wstring &modelsDir) {
  ScannedModels res;
  res.modelsDir = modelsDir;
  if (!dirExistsW(modelsDir))
    return res;

  bool hasOrtDll = fileExistsW(modelsDir + L"\\onnxruntime.dll") || fileExistsW(getExeDir() + L"\\onnxruntime.dll");

  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW((modelsDir + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE)
    return res;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
      continue;
    std::wstring name = fd.cFileName;
    std::wstring lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
    std::wstring full = modelsDir + L"\\" + name;
    uint64_t sz = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;

    if (lower.size() > 4 && lower.substr(lower.size() - 4) == L".tzf") {
      AsrModelEntry e;
      e.filePath = full;
      e.fileName = name;
      e.langCode = inferLangFromFileName(name);
      e.displayName = friendlyLangName(e.langCode);
      e.sizeBytes = sz;
      res.asrModels.push_back(std::move(e));
    } else if (lower.size() > 5 && lower.substr(lower.size() - 5) == L".tpar") {
      if (res.paraPath.empty())
        res.paraPath = full;
    } else if (lower.size() > 5 && lower.substr(lower.size() - 5) == L".onnx") {
      if (lower.find(L"vad") != std::wstring::npos) {
        if (res.vadPath.empty())
          res.vadPath = full;
      } else {
        VoiceprintEntry vp;
        vp.filePath = full;
        vp.displayName = name.substr(0, name.size() - 5);
        vp.runtimeReady = hasOrtDll;
        res.voiceprintModels.push_back(std::move(vp));
      }
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);

  // Put Chinese first if present
  std::sort(res.asrModels.begin(), res.asrModels.end(), [](const AsrModelEntry &a, const AsrModelEntry &b) {
    if (a.langCode == "zh" && b.langCode != "zh")
      return true;
    if (b.langCode == "zh" && a.langCode != "zh")
      return false;
    return a.langCode < b.langCode;
  });
  return res;
}

// ── Thin Engine Abstraction (future-proof for multi-engine v2) ──────────────
struct StreamCallbacks {
  std::function<void(const std::vector<TimedWord> &)> onCommit;
  std::function<void(const std::vector<TimedWord> &openWords, const std::string &tailText)> onPartial;
  std::function<void(const std::vector<TimedWord> &)> onReplace;
};

class TinyAsrEngine {
public:
  ~TinyAsrEngine() { unload(); }

  static uint32_t libraryVersion() { return tinyasr_version(); }

  bool load(const std::wstring &tzfPath, const std::wstring &vadPath, const std::wstring &paraPath, uint32_t threads,
            std::string &errOut) {
    unload();
    char err[512]{};
    std::string tzfU8 = wideToUtf8(tzfPath);
    std::string vadU8 = wideToUtf8(vadPath);
    models_ = tinyasr_load_file(tzfU8.c_str(), vadU8.c_str(), err, sizeof(err));
    if (!models_) {
      errOut = err[0] ? err : "tinyasr_load_file failed";
      return false;
    }
    if (!paraPath.empty() && fileExistsW(paraPath)) {
      char perr[512]{};
      std::string paraU8 = wideToUtf8(paraPath);
      if (!tinyasr_set_para_file(models_, paraU8.c_str(), perr, sizeof(perr))) {
        errOut = std::string("分段模型无效，请更换或移出：") + perr;
        unload();
        return false;
      }
    }
    tinyasr_set_threads(models_, threads > 0 ? threads : 4);
    loadedTzf_ = tzfPath;

    // Query declared languages from model
    langs_.clear();
    uint32_t n = tinyasr_lang_count(models_);
    for (uint32_t i = 0; i < n; ++i) {
      const char *lc = tinyasr_lang(models_, i);
      if (lc && lc[0])
        langs_.emplace_back(lc);
    }
    return true;
  }

  void unload() {
    endSession();
    if (models_) {
      tinyasr_free(models_);
      models_ = nullptr;
    }
    loadedTzf_.clear();
    langs_.clear();
  }

  bool isLoaded() const { return models_ != nullptr; }
  const std::wstring &loadedTzf() const { return loadedTzf_; }
  const std::vector<std::string> &declaredLangs() const { return langs_; }

  std::string pickLanguage(const std::string &preferred) const {
    for (const auto &l : langs_) {
      if (_stricmp(l.c_str(), preferred.c_str()) == 0)
        return l;
    }
    return langs_.empty() ? preferred : langs_.front();
  }

  bool startSession(const std::string &lang, std::string &errOut) {
    endSession();
    if (!models_) {
      errOut = "模型尚未加载";
      return false;
    }
    char err[512]{};
    std::string chosen = pickLanguage(lang);
    session_ = tinyasr_session_new(models_, chosen.c_str(), nullptr, 0, 0, err, sizeof(err));
    if (!session_) {
      errOut = err[0] ? err : "tinyasr_session_new failed";
      return false;
    }
    return true;
  }

  void pushSessionPcm(const float *pcm, size_t count, const StreamCallbacks &cb) {
    if (!session_ || !pcm || count == 0)
      return;
    const char *json = tinyasr_session_push(session_, pcm, count);
    if (json && json[0])
      dispatchEvents(json, cb);
  }

  void finishSession(const StreamCallbacks &cb) {
    if (!session_)
      return;
    const char *json = tinyasr_session_finish(session_);
    if (json && json[0])
      dispatchEvents(json, cb);
    endSession();
  }

  void endSession() {
    if (session_) {
      tinyasr_session_free(session_);
      session_ = nullptr;
    }
  }

  // Offline file transcription (chunked streaming into tinyasr_file)
  bool transcribePcmStream(
      const std::string &lang, const std::function<size_t(std::vector<float> &buf)> &readNextChunk,
      const std::function<void(float progress, const std::vector<TimedWord> &partialWords)> &onProgress,
      const std::atomic<bool> &cancelFlag, std::vector<TimedWord> &outWords, std::string &errOut,
      double duration = 0) {
    if (!models_) {
      errOut = "模型尚未加载";
      return false;
    }
    char err[512]{};
    std::string chosen = pickLanguage(lang);
    tinyasr_file *f = tinyasr_file_new(models_, chosen.c_str(), 0, err, sizeof(err));
    if (!f) {
      errOut = err[0] ? err : "tinyasr_file_new failed";
      return false;
    }

    std::unique_ptr<tinyasr_file, decltype(&tinyasr_file_free)> owner(f, tinyasr_file_free);
    auto drain = [&]() {
      while (!cancelFlag.load()) {
        const char *js = tinyasr_file_next(f);
        if (!js)
          break;
        parseWordArray(js, outWords);
      }
    };

    std::vector<float> chunk;
    while (!cancelFlag.load()) {
      size_t got = readNextChunk(chunk);
      if (got == 0)
        break;
      tinyasr_file_push(f, chunk.data(), got);
      drain();
      if (onProgress)
        onProgress(duration > 0 ? std::clamp(float(tinyasr_file_position(f) / duration), 0.f, 0.99f) : -1.f,
                   outWords);
    }

    if (!cancelFlag.load()) {
      tinyasr_file_finish(f);
      drain();
      if (onProgress && !cancelFlag && duration > 0)
        onProgress(0.99f, outWords);
    }

    return !cancelFlag.load();
  }

private:
  static void extractWords(const Json &arr, std::vector<TimedWord> &out) {
    if (arr.type != Json::Array)
      return;
    for (const auto &item : arr.arr) {
      if (item.type != Json::Object)
        continue;
      TimedWord w;
      w.text = item.getStr("text");
      w.start = item.getNum("start", 0.0);
      w.end = item.getNum("end", w.start);
      w.join = item.getBool("join", false);
      if (!w.text.empty())
        out.push_back(std::move(w));
    }
  }

  static void parseWordArray(const char *jsonText, std::vector<TimedWord> &out) {
    Json root;
    if (!parseJson(jsonText, root))
      return;
    if (root.type == Json::Array)
      extractWords(root, out);
  }

  static void dispatchEvents(const char *jsonText, const StreamCallbacks &cb) {
    Json root;
    if (!parseJson(jsonText, root) || root.type != Json::Array)
      return;
    for (const auto &ev : root.arr) {
      if (ev.type != Json::Object)
        continue;
      std::string type = ev.getStr("type");
      if (type == "commit") {
        std::vector<TimedWord> words;
        if (const Json *w = ev.get("words"))
          extractWords(*w, words);
        if (!words.empty() && cb.onCommit)
          cb.onCommit(words);
      } else if (type == "replace") {
        std::vector<TimedWord> words;
        if (const Json *w = ev.get("words"))
          extractWords(*w, words);
        if (!words.empty() && cb.onReplace)
          cb.onReplace(words);
      } else if (type == "partial") {
        std::vector<TimedWord> openWords;
        std::vector<TimedWord> tailWords;
        if (const Json *o = ev.get("open"))
          extractWords(*o, openWords);
        if (const Json *t = ev.get("tail"))
          extractWords(*t, tailWords);
        std::string tailText = wordsToPlainText(tailWords);
        if (tailText.empty() && !openWords.empty()) {
          tailText = wordsToPlainText(openWords);
        }
        if (cb.onPartial)
          cb.onPartial(openWords, tailText);
      }
    }
  }

  tinyasr_models *models_ = nullptr;
  tinyasr_session *session_ = nullptr;
  std::wstring loadedTzf_;
  std::vector<std::string> langs_;
};

} // namespace sonance
