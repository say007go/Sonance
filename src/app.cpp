#include "asr_engine.hpp"
#include "audio_capture.hpp"
#include "core.hpp"
#include "d2d.hpp"
#include "media_import.hpp"
#include "voiceprint.hpp"

#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>

#include <condition_variable>
#include <queue>
#include <array>
#include <thread>

using namespace sonance;

namespace {

constexpr UINT WM_APP_UPDATE_UI = WM_APP + 101;
constexpr UINT WM_APP_TOAST = WM_APP + 102;
constexpr UINT WM_APP_FINISH_DONE = WM_APP + 103;
constexpr UINT WM_APP_IMPORT_DONE = WM_APP + 105;
constexpr UINT WM_APP_ERROR = WM_APP + 106;

constexpr UINT WM_APP_DISK_ERROR = WM_APP + 107;
constexpr UINT WM_APP_PREPARED = WM_APP + 108;

constexpr int HOTKEY_ID = 0x534E; // 'SN'
constexpr UINT_PTR TIMER_UI_TICK = 1;
constexpr UINT_PTR TIMER_TOAST_HIDE = 2;

enum class AppState { Idle, Recording, Paused, Refining, Importing, Done };

struct App {
  HWND hwnd = nullptr;
  HWND editHwnd = nullptr;
  HFONT editFont = nullptr;
  HBRUSH editBgBrush = nullptr;

  std::wstring exeDir;
  std::wstring configPath;
  std::wstring modelsDir;

  AppConfig cfg;
  ScannedModels scanned;
  TinyAsrEngine engine;
  VoiceprintEngine vpEngine;
  AudioCaptureManager capture;
  RecordingWriter wavWriter;

  ui::D2DRenderer d2d;
  ui::Theme theme;
  float dpiScale = 1.0f;
  int width = 560;
  int height = 620;

  AppState state = AppState::Idle;
  bool settingsOpen = false;
  float drawerScroll = 0, drawerMax = 0;
  bool preparing = false;
  bool checkingModel = false;
  std::thread modelThread;
  struct ModelJob {
    std::wstring path, ext, name, dst, tmp;
    bool replace = false;
  };
  std::deque<ModelJob> jobs;
  std::wstring deferredAudio;
  bool modelError = false;
  static constexpr UINT modelDone = WM_APP + 111;
  static constexpr UINT recoveryDone = WM_APP + 112;
  std::thread recoveryThread;
  std::atomic<bool> stopRecovery{false};
  std::vector<std::pair<std::wstring, std::wstring>> recoveredDrafts;
  bool recoveredAudio = false, recoveryError = false;
  bool documentChanged = false;
  FILETIME recoveryCutoff{};
#ifdef SONANCE_QA
  bool injectRestartFailure = false, injectImportException = false;
#endif
  void cancelPreparedFiles() {
    capture.stop();
    wavWriter.close();
    for (auto &part : wavWriter.parts()) {
      if (DeleteFileW(part.c_str()))
        DeleteFileW((part + L".sonance.pending").c_str());
    }
    if (!preparingStem.empty())
      DeleteFileW((preparingStem + L".wav.sonance.parts").c_str());
    engine.endSession();
  }
  void failLive() {
    std::lock_guard<std::mutex> guard(pcmMtx);
    liveFailed = true;
    missedLive = true;
    liveOverrun = false;
    while (!pcmQueue.empty())
      pcmQueue.pop();
    PostMessageW(hwnd, WM_APP_UPDATE_UI, 0, 0);
  }
  template <class Work, class Failure> void launch(std::thread &thread, Work task, Failure fail) {
    try {
      thread = std::thread([task = std::move(task), fail]() mutable {
        try {
          task();
        } catch (...) {
          fail();
        }
      });
    } catch (...) {
      fail();
    }
  }

  std::atomic<bool> abortPrepare{false};
  std::wstring preparingStem;
  bool saveOnClose = false;
  std::vector<TimedWord> imported;
  std::atomic<bool> missedLive{false};
  uint64_t framesWritten = 0;
  bool resetStream = false;
  void enqueueFrame(const float *pcm);
  bool beginCapture(std::string &err);
  bool closeRecording(int answer) {
    if (answer != IDYES && answer != IDNO)
      return false;
    saveOnClose = answer == IDYES;
    closePending = true;
    stopRecording();
    if (!saveOnClose)
      refineCancel = true;
    return true;
  }
  std::thread prepareThread;
  std::string prepareError;
  int activeHotkey = HOTKEY_ID;

  bool persist(const AppConfig &old) {
    if (cfg.save(configPath))
      return true;
    // An unrelated preference must not rewrite strings still read by a worker.
    auto restore = [](auto &value, const auto &previous) {
      if (value != previous)
        value = previous;
    };
    restore(cfg.theme, old.theme);
    restore(cfg.source, old.source);
    restore(cfg.micDenoise, old.micDenoise);
    restore(cfg.hotkeyMod, old.hotkeyMod);
    restore(cfg.hotkeyVk, old.hotkeyVk);
    restore(cfg.lang, old.lang);
    restore(cfg.modelFile, old.modelFile);
    restore(cfg.voiceFile, old.voiceFile);
    restore(cfg.voiceprintEnabled, old.voiceprintEnabled);
    restore(cfg.saveDir, old.saveDir);
    showToast(L"设置未写入磁盘，已恢复原设置");
    return false;
  }

  void changeHotkey(UINT mod, UINT vk) {
    capturingHotkey = false;
    if (vk == VK_F12 || (vk >= 160 && vk <= 165)) {
      showToast(L"该按键不可用，请换一个组合键");
      return;
    }
    if (cfg.hotkeyMod == mod && cfg.hotkeyVk == vk) {
      registerGlobalHotkey();
      return;
    }
    int next = activeHotkey == HOTKEY_ID ? HOTKEY_ID + 1 : HOTKEY_ID;
    if (!RegisterHotKey(hwnd, next, mod | MOD_NOREPEAT, vk)) {
      showToast(L"组合键被占用，已保留原快捷键");
      return;
    }
    auto old = cfg;
    cfg.hotkeyMod = mod;
    cfg.hotkeyVk = vk;
    if (!persist(old)) {
      UnregisterHotKey(hwnd, next);
      return;
    }
    UnregisterHotKey(hwnd, activeHotkey);
    activeHotkey = next;
    showToast(L"已更新快捷键：" + formatHotkey(mod, vk));
  }
  bool capturingHotkey = false;
  bool autoScroll = true;

  std::vector<ui::HitItem> hits;
  std::string hoverId;

  // Transcript data (guarded by dataMtx)
  std::mutex dataMtx;
  std::vector<TimedWord> committedWords;
  std::vector<TimedWord> liveOpenWords;
  std::string livePartialUtf8;
  size_t frozenWords = 0;
  size_t frozenChars = 0;
  uint64_t wordRevision = 0, drawnRevision = 0;
  std::atomic<bool> textPosted{false};
  void scheduleTranscript() {
    if (!textPosted.exchange(true) && !PostMessageW(hwnd, WM_APP_UPDATE_UI, 1, 0))
      textPosted = false;
  }
  std::wstring rendered;

  std::wstring toastText;
  bool toastVisible = false;

  // Current session / import tracking
  std::wstring currentWavPath;
  std::wstring importFileName;
  std::atomic<float> importProgress{0.0f};
  std::atomic<bool> importCancel{false};
  std::atomic<float> refineProgress{0.0f};
  std::atomic<bool> refineCancel{false};
  std::thread importThread, refineThread;
  bool importStarted = false;
  AppState stateBeforeImport = AppState::Idle;
  std::wstring pendingStem;
  std::wstring stem, savedPath, draftPath;
  bool draftChanged = false;
  bool dirty = false, prompting = false, closePending = false;
  std::atomic<bool> diskError{false};

  void stopConsumer() {
    {
      std::lock_guard<std::mutex> lock(pcmMtx);
      asrRunning.store(false);
    }
    pcmCv.notify_all();
    if (asrThread.joinable())
      asrThread.join();
  }

  void trackFolder(const std::wstring &dir) {
    auto index = exeDir + L"\\sonance.recovery";
    auto contents = readTextFileW(index);
    auto line = wideToUtf8(dir) + "\n";
    if (("\n" + contents).find("\n" + line) == std::string::npos && !writeTextFileAtomicW(index, contents + line))
      showToast(L"恢复目录索引不可写，请保留原保存目录");
  }

  void draft() {
    if (!dirty || !draftChanged)
      return;
    if (draftPath.empty()) {
      auto dir = cfg.resolvedSaveDir(exeDir);
      ensureDirW(dir);
      stem = availableStem(dir + L"\\" + makeTimestampSlug());
      draftPath = stem + L".sonance.draft";
    }
    auto text = readEditTextW();
    if (text.empty())
      return;
    trackFolder(draftPath.substr(0, draftPath.find_last_of(L"\\/")));
    if (writeTextFileAtomicW(draftPath, wideToUtf8(text)))
      draftChanged = false;
    else
      showToast(L"草稿写入失败，请及时另存文稿");
  }

  bool confirmChange() {
    if (prompting)
      return false;
    if (!dirty)
      return true;
    prompting = true;
    int answer = MessageBoxW(hwnd, L"当前文稿尚未保存，是否保存？\n选择“否”将放弃修改。", L"声映",
                             MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON3);
    prompting = false;
    if (answer == IDYES)
      return saveTranscriptMd();
    if (answer != IDNO)
      return false;
    return true;
  }

  void newDocument(const std::wstring &path) {
    if (!draftPath.empty())
      DeleteFileW(draftPath.c_str());
    speakerSummary.clear();
    speakerDetail.clear();
    documentChanged = true;
    stem = path;
    savedPath.clear();
    draftPath = path + L".sonance.draft";
    frozenWords = frozenChars = 0;
    rendered.clear();
    autoScroll = true;
    SetWindowTextW(editHwnd, L"");
    dirty = false;
    updateEditScrollbar();
  }

  bool manualRecovery = false;
  void readRecovery(const std::wstring &current) {
    std::istringstream index(readTextFileW(exeDir + L"\\sonance.recovery"));
    std::vector<std::wstring> dirs{current};
    std::string line;
    while (std::getline(index, line)) {
      if (!line.empty() && line.back() == '\r')
        line.pop_back();
      auto path = utf8ToWide(line);
      if (!manualRecovery && !path.empty() && std::find(dirs.begin(), dirs.end(), path) == dirs.end())
        dirs.push_back(path);
    }
    for (auto folder : dirs) {
      if (stopRecovery)
        break;
      if (!manualRecovery &&
          (folder.size() < 3 || folder[1] != L':' || GetDriveTypeW(folder.substr(0, 3).c_str()) != DRIVE_FIXED))
        continue;
      folder += L"\\";
      for (bool audio : {true, false}) {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((folder + (audio ? L"*.wav.sonance.pending" : L"*.sonance.draft")).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE)
          continue;
        struct Guard {
          HANDLE h;
          ~Guard() { FindClose(h); }
        } guard{h};
        do {
          if (stopRecovery)
            return;
          if (CompareFileTime(&fd.ftCreationTime, &recoveryCutoff) >= 0)
            continue;
          if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
            continue;
          auto path = folder + fd.cFileName;
          if (audio) {
            path.resize(path.size() - wcslen(L".sonance.pending"));
            if (!recoverRecording(path))
              recoveryError = true;
            else
              recoveredAudio = true;
          } else {
            auto text = utf8ToWide(readTextFileW(path));
            if (!text.empty())
              recoveredDrafts.emplace_back(path, std::move(text));
          }
        } while (FindNextFileW(h, &fd));
      }
    }
  }
  void acceptRecovery(bool automatic) {
    if (recoveryError)
      showToast(L"部分文件无法恢复，请检查原目录");
    else if (recoveredAudio)
      showToast(L"已修复中断录音，可重新导入");
    if (manualRecovery && !recoveredAudio && !recoveryError && recoveredDrafts.empty())
      showToast(L"当前目录未发现可恢复的文稿或录音");
    if (!dirty && !documentChanged && state == AppState::Idle && !preparing && !closePending && !prompting) {
      prompting = true;
      for (auto &item : recoveredDrafts) {
        auto &path = item.first;
        if (automatic || MessageBoxW(hwnd, (L"恢复未保存文稿？\n" + path).c_str(), L"声映", MB_YESNO) == IDYES) {
          stem = path.substr(0, path.size() - wcslen(L".sonance.draft"));
          draftPath = path;
          SetWindowTextW(editHwnd, item.second.c_str());
          dirty = true;
          draftChanged = false;
          break;
        }
      }
      prompting = false;
    }
    recoveredDrafts.clear();
    manualRecovery = false;
  }
  void recoverDraft(bool automatic = false, bool manual = false) {
    if (recoveryThread.joinable()) {
      showToast(L"正在检查恢复目录");
      return;
    }
    manualRecovery = manual;
    recoveredAudio = recoveryError = false;
    auto dir = cfg.resolvedSaveDir(exeDir);
    GetSystemTimePreciseAsFileTime(&recoveryCutoff);
    if (automatic) {
      readRecovery(dir);
      acceptRecovery(true);
      return;
    }
    launch(
        recoveryThread,
        [this, dir] {
          readRecovery(dir);
          PostMessageW(hwnd, recoveryDone, 0, 0);
        },
        [this] {
          recoveryError = true;
          PostMessageW(hwnd, recoveryDone, 0, 0);
        });
  }

  std::mutex pcmMtx;
  std::condition_variable pcmCv;
  std::queue<std::array<float, 320>> pcmQueue;
  std::atomic<bool> liveOverrun{false}, liveFailed{false}, analyzing{false};
  std::atomic<bool> asrRunning{false};
  std::thread asrThread;

  bool resolveDarkTheme() const {
    if (cfg.theme == "dark")
      return true;
    if (cfg.theme == "light")
      return false;
    return ui::isSystemDarkTheme();
  }

  void applyTheme() {
    bool dark = resolveDarkTheme();
    theme = ui::makeTheme(dark);
    if (hwnd) {
      BOOL useDark = dark ? TRUE : FALSE;
      DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &useDark, sizeof(useDark));
      DWORD backdropNone = 1; // DWMSBT_NONE: disable translucent Mica on caption so caption matches solid surface
      DwmSetWindowAttribute(hwnd, 38 /* DWMWA_SYSTEMBACKDROP_TYPE */, &backdropNone, sizeof(backdropNone));
      COLORREF capColor = dark ? RGB(32, 32, 32) : RGB(243, 243, 243);
      DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &capColor, sizeof(capColor));
      COLORREF txtColor = dark ? RGB(245, 245, 245) : RGB(28, 28, 28);
      DwmSetWindowAttribute(hwnd, 36 /* DWMWA_TEXT_COLOR */, &txtColor, sizeof(txtColor));
    }
    if (editBgBrush) {
      DeleteObject(editBgBrush);
      editBgBrush = nullptr;
    }
    editBgBrush = CreateSolidBrush(dark ? RGB(38, 38, 38) : RGB(255, 255, 255));
    if (editHwnd) {
      SetWindowTheme(editHwnd, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
      InvalidateRect(editHwnd, nullptr, TRUE);
    }
    if (hwnd)
      InvalidateRect(hwnd, nullptr, FALSE);
  }

  void rebuildEditFont() {
    if (editFont) {
      DeleteObject(editFont);
      editFont = nullptr;
    }
    int px = (int)std::lround(14.5f * dpiScale);
    editFont = CreateFontW(-px, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    if (editHwnd && editFont)
      SendMessageW(editHwnd, WM_SETFONT, (WPARAM)editFont, TRUE);
  }

  void showToast(const std::wstring &msg) {
    {
      std::lock_guard<std::mutex> lk(dataMtx);
      toastText = msg;
      toastVisible = true;
    }
    if (hwnd) {
      KillTimer(hwnd, TIMER_TOAST_HIDE);
      SetTimer(hwnd, TIMER_TOAST_HIDE, 2600, nullptr);
      InvalidateRect(hwnd, nullptr, FALSE);
    }
  }

  void postToast(const std::wstring &msg) {
    auto *p = new std::wstring(msg);
    if (!hwnd || !PostMessageW(hwnd, WM_APP_TOAST, 0, (LPARAM)p))
      delete p;
  }

  void postError(const std::wstring &msg) {
    auto *p = new std::wstring(msg);
    if (!hwnd || !PostMessageW(hwnd, WM_APP_ERROR, 0, (LPARAM)p))
      delete p;
  }

  void registerGlobalHotkey() {
    if (!hwnd)
      return;
    UnregisterHotKey(hwnd, activeHotkey);
    if (!RegisterHotKey(hwnd, activeHotkey, cfg.hotkeyMod | MOD_NOREPEAT, cfg.hotkeyVk)) {
      showToast(L"全局快捷键 " + formatHotkey(cfg.hotkeyMod, cfg.hotkeyVk) + L" 被占用，可在设置中修改");
    }
  }

  void rescanModels() {
    engine.unload();
    vpEngine.unload();
    scanned = scanModelsDir(modelsDir);
    std::sort(scanned.voiceprintModels.begin(), scanned.voiceprintModels.end(),
              [](const auto &a, const auto &b) { return a.filePath < b.filePath; });
    if (!scanned.asrModels.empty()) {
      bool found = false;
      for (const auto &m : scanned.asrModels) {
        if (m.langCode == cfg.lang) {
          found = true;
          break;
        }
      }
      if (!found)
        cfg.lang = scanned.asrModels.front().langCode;
      auto m = findSelectedModel();
      cfg.modelFile = wideToUtf8(m->fileName);
      cfg.lang = m->langCode;
    }
    updateEditVisibility();
    if (hwnd)
      InvalidateRect(hwnd, nullptr, FALSE);
  }

  const AsrModelEntry *findSelectedModel() const {
    if (!cfg.modelFile.empty()) {
      for (const auto &m : scanned.asrModels)
        if (wideToUtf8(m.fileName) == cfg.modelFile)
          return &m;
    }
    for (const auto &m : scanned.asrModels) {
      if (m.langCode == cfg.lang)
        return &m;
    }
    return scanned.asrModels.empty() ? nullptr : &scanned.asrModels.front();
  }

  size_t voiceIndex() const {
    for (size_t i = 0; i < scanned.voiceprintModels.size(); ++i)
      if (wideToUtf8(scanned.voiceprintModels[i].displayName) == cfg.voiceFile)
        return i;
    return 0;
  }

  bool ensureVoiceprintLoaded(std::string &errOut) {
    if (scanned.voiceprintModels.empty() || !scanned.voiceprintModels[voiceIndex()].runtimeReady) {
      errOut = "未检测到声纹模型或 onnxruntime.dll";
      return false;
    }
    const auto &vp = scanned.voiceprintModels[voiceIndex()];
    if (vpEngine.isLoaded() && vpEngine.loadedModel() == vp.filePath)
      return true;
    std::wstring dllPath = modelsDir + L"\\onnxruntime.dll";
    if (!fileExistsW(dllPath))
      dllPath = exeDir + L"\\onnxruntime.dll";
    return vpEngine.load(vp.filePath, dllPath, errOut);
  }

  SpeakerStats speakerStats;
  std::atomic<float> speakerProgress{0};
  std::wstring speakerSummary;
  std::wstring speakerDetail;
  void updateSpeakerSummary(bool success) {
    speakerSummary.clear();
    speakerDetail.clear();
    if (!cfg.voiceprintEnabled)
      return;
    auto &s = speakerStats;
    speakerSummary = (success ? L"" : std::wstring(L"部分 · ")) + std::to_wstring(s.speakers) + L"人 · " +
                     std::to_wstring(s.percent()) + L"%";
    auto eligible = s.eligiblePercent();
    speakerDetail =
        L"说话人：" + std::to_wstring(s.speakers) + L"\n语音时长覆盖率：" + std::to_wstring(s.percent()) +
        L"%\n有效片段标注率：" + (eligible < 0 ? std::wstring(L"无有效片段") : std::to_wstring(eligible) + L"%") +
        L"\n总片段：" + std::to_wstring(s.total) + L"  已标注：" + std::to_wstring(s.labeled) + L"\n短片段跳过：" +
        std::to_wstring(s.skippedShort) + L"  末尾不足：" + std::to_wstring(s.truncated) + L"\n读取或推理失败：" +
        std::to_wstring(s.errors) + L"  超出分类上限：" + std::to_wstring(s.limited) + L"\n声纹变化分段：" +
        std::to_wstring(s.changes) + L"\n覆盖率不代表身份识别准确率。";
    if (!s.total) {
      speakerSummary = L"声纹不可用";
      speakerDetail = L"模型不可用或无有效语音";
    }
  }
  std::vector<std::wstring> importParts;
  bool runVoiceprintOnWords(std::vector<TimedWord> &words, const std::wstring &path, bool recording,
                            const std::atomic<bool> &cancel) {
    speakerStats = {};
    speakerProgress = 0;
    if (!cfg.voiceprintEnabled)
      return true;
    if (scanned.voiceprintModels.empty())
      return false;
    analyzing = true;
    PostMessageW(hwnd, WM_APP_UPDATE_UI, 0, 0);
    std::string err;
    RecordingReader wav;
    MediaFileDecoder media;
    SpeakerWindow window;
    auto read = [&](size_t start, size_t end, std::vector<float> &out) {
      return window.get(
          start, end, out,
          [&](std::vector<float> &chunk) {
            return recording ? wav.read(chunk) : media.readChunk(chunk, 32000, &cancel);
          },
          cancel);
    };
    bool ownRecording = recording;
    recording = recording || importParts.size() > 1;
    bool ok = !cancel && ensureVoiceprintLoaded(err) &&
              (recording ? wav.open(path, ownRecording ? wavWriter.parts() : importParts) : media.open(path, err)) &&
              vpEngine.assignSpeakers(words, read, cancel, speakerStats, speakerProgress) > 0 &&
              speakerStats.complete() && !wav.failed && !media.failed();
    analyzing = false;
    return ok;
  }

  bool ensureModelLoaded(std::string &errOut) {
    const AsrModelEntry *m = findSelectedModel();
    if (!m || scanned.vadPath.empty()) {
      errOut = "未在 models 目录找到必需的语音识别模型（.tzf 与 silero_vad.onnx）";
      return false;
    }
    if (engine.isLoaded() && engine.loadedTzf() == m->filePath)
      return true;
    return engine.load(m->filePath, scanned.vadPath, scanned.paraPath, 4, errOut);
  }

  void updateEditScrollbar();
  void syncEditTextFromWords(bool scrollToEnd);
  std::wstring readEditTextW() const;

  void startRecording();

  void togglePauseRecording();
  void stopRecording();
  void asrStreamLoop();
  void startImportFile(const std::wstring &filePath);

  // ── Save & Clipboard ────────────────────────────────────────────────────
  void copyText(const std::wstring &text, const wchar_t *success) {
    if (text.empty()) {
      showToast(L"当前暂无可复制的文稿");
      return;
    }
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    auto h = GlobalAlloc(GMEM_MOVEABLE, bytes);
    auto data = h ? GlobalLock(h) : nullptr;
    bool ok = false;
    if (data) {
      std::memcpy(data, text.c_str(), bytes);
      GlobalUnlock(h);
      if (OpenClipboard(hwnd)) {
        ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, h);
        CloseClipboard();
      }
    }
    if (!ok && h)
      GlobalFree(h);
    showToast(ok ? success : L"无法写入剪贴板，请重试");
  }
  void copyTranscript() { copyText(readEditTextW(), L"已复制全文到剪贴板"); }
  void copyWechat() { copyText(L"say007go", L"已复制微信号：say007go"); }

  bool saveSnapshot() {
    if ((state != AppState::Recording && state != AppState::Paused) || stem.empty())
      return false;
    auto text = readEditTextW();
    if (text.empty()) {
      showToast(L"尚无可导出的文字");
      return false;
    }
    text.erase(std::remove(text.begin(), text.end(), L'\r'), text.end());
    auto path = availableStem(stem + L"_实时快照") + L".md";
    bool ok = writeTextFileAtomicW(path, wideToUtf8(text), false);
    showToast(ok ? L"已另存实时快照，正式稿仍需停录后保存" : L"快照写入失败，请检查目录");
    return ok;
  }

  bool saveTranscriptMd() {
    if ((state != AppState::Idle && state != AppState::Done) || preparing)
      return false;
    auto text = readEditTextW();
    if (text.empty()) {
      showToast(L"当前暂无可保存的文稿");
      return false;
    }
    text.erase(std::remove(text.begin(), text.end(), L'\r'), text.end());
    auto dir = cfg.resolvedSaveDir(exeDir);
    ensureDirW(dir);
    if (stem.empty())
      stem = availableStem(dir + L"\\" + makeTimestampSlug());
    if (draftPath.empty())
      draftPath = stem + L".sonance.draft";
    auto path = savedPath.empty() ? stem + L".md" : savedPath;
    if (savedPath.empty() && fileExistsW(path))
      path = availableStem(stem) + L".md";
    if (!writeTextFileAtomicW(path, wideToUtf8(text), !savedPath.empty())) {
      showToast(L"保存失败，请检查目录权限或磁盘空间");
      return false;
    }
    savedPath = path;
    dirty = false;
    if (!draftPath.empty())
      DeleteFileW(draftPath.c_str());
    showToast(L"已保存 " + path.substr(path.find_last_of(L"\\/") + 1));
    return true;
  }

  void acceptImport() {
    if (importStarted)
      return;
    importStarted = true;
    currentWavPath.clear();
    newDocument(pendingStem);
  }

  void pickImportFileDialog() {
    wchar_t buf[MAX_PATH * 4]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter =
        L"音视频文件 (*.wav;*.mp3;*.m4a;*.flac;*.wma;*.mp4)\0*.wav;*.mp3;*.m4a;*.flac;*.wma;*.mp4\0所有文件 "
        L"(*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = (DWORD)(sizeof(buf) / sizeof(buf[0]));
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
      startImportFile(buf);
    }
  }

  void pickSaveDirDialog() {
    BROWSEINFOW bi{};
    bi.hwndOwner = hwnd;
    bi.lpszTitle = L"选择文稿与录音保存目录";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (pidl) {
      wchar_t path[MAX_PATH * 2]{};
      if (SHGetPathFromIDListW(pidl, path)) {
        auto old = cfg;
        cfg.saveDir = wideToUtf8(path);
        if (persist(old))
          showToast(L"已更新保存目录（新任务生效）");
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      CoTaskMemFree(pidl);
    }
  }

  bool validateModel(const std::wstring &tmp, const std::wstring &ext, std::wstring name) {
    std::transform(name.begin(), name.end(), name.begin(), ::towlower);
    std::string error;
    if (ext == L".onnx" && name.find(L"vad") == std::wstring::npos) {
      VoiceprintEngine trial;
      auto dll = modelsDir + L"\\onnxruntime.dll";
      if (!fileExistsW(dll))
        dll = exeDir + L"\\onnxruntime.dll";
      std::vector<float> pcm(16000, 0.01f), emb;
      return trial.load(tmp, dll, error) && trial.extractEmbedding(pcm.data(), pcm.size(), emb);
    }
    auto model = findSelectedModel();
    auto tzf = ext == L".tzf" ? tmp : model ? model->filePath : L"";
    auto vad = ext == L".onnx" ? tmp : scanned.vadPath;
    auto para = ext == L".tpar" ? tmp : scanned.paraPath;
    // A first install can supply the VAD and recognition model in the same drop.
    for (const auto &pending : jobs) {
      if (tzf.empty() && pending.ext == L".tzf")
        tzf = pending.path;
      if (vad.empty() && pending.ext == L".onnx") {
        auto lower = pending.name;
        std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
        if (lower.find(L"vad") != std::wstring::npos)
          vad = pending.path;
      }
    }
    TinyAsrEngine trial;
    return !tzf.empty() && !vad.empty() && trial.load(tzf, vad, para, 2, error) &&
           trial.startSession(cfg.lang, error);
  }

  void nextModel() {
    if (jobs.empty()) {
      checkingModel = false;
      rescanModels();
      showToast(modelError ? L"部分模型未通过验证，原文件保留" : L"模型导入完成");
      auto audio = std::move(deferredAudio);
      deferredAudio.clear();
      if (!audio.empty())
        startImportFile(audio);
      return;
    }
    checkingModel = true;
    auto job = jobs.front();
    showToast(L"正在后台检查模型…");
    launch(
        modelThread,
        [this, job] {
          bool copied = getFileSizeW(job.path) > 0 && CopyFileW(job.path.c_str(), job.tmp.c_str(), TRUE);
          bool valid = false;
          if (copied) {
            try {
              valid = validateModel(job.tmp, job.ext, job.name);
            } catch (...) {
              valid = false;
            }
          }
          PostMessageW(hwnd, modelDone, valid, copied);
        },
        [this] { PostMessageW(hwnd, modelDone, 0, 0); });
  }
  void finishModel(bool valid, bool copied) {
    if (modelThread.joinable())
      modelThread.join();
    if (jobs.empty())
      return;
    auto job = jobs.front();
    jobs.pop_front();
    bool installed = false;
    if (valid && !closePending) {
      engine.unload();
      vpEngine.unload();
      installed = MoveFileExW(job.tmp.c_str(), job.dst.c_str(), job.replace ? MOVEFILE_REPLACE_EXISTING : 0);
    }
    if (!installed) {
      if (copied)
        DeleteFileW(job.tmp.c_str());
      modelError = true;
    }
    if (closePending) {
      jobs.clear();
      deferredAudio.clear();
      checkingModel = false;
      PostMessageW(hwnd, WM_CLOSE, 0, 0);
      return;
    }
    if (installed && !jobs.empty())
      rescanModels();
    nextModel();
  }

  void handleDropFiles(HDROP hDrop) {
    if (prompting || closePending || checkingModel) {
      DragFinish(hDrop);
      return;
    }
    UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
    bool isBusy = preparing || (state == AppState::Recording || state == AppState::Paused ||
                                state == AppState::Refining || state == AppState::Importing);
    modelError = false;
    bool skippedModelBusy = false;
    std::wstring audioToImport;
    unsigned audioCount = 0;

    for (UINT i = 0; i < count; ++i) {
      wchar_t buf[MAX_PATH * 4]{};
      if (!DragQueryFileW(hDrop, i, buf, (UINT)(sizeof(buf) / sizeof(buf[0]))))
        continue;
      std::wstring path = buf;
      size_t dot = path.rfind(L'.');
      std::wstring ext = (dot == std::wstring::npos) ? L"" : path.substr(dot);
      std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);

      if (ext == L".tzf" || ext == L".tpar" || ext == L".onnx") {
        if (isBusy) {
          skippedModelBusy = true;
          continue;
        }
        ensureDirW(modelsDir);
        size_t sl = path.find_last_of(L"\\/");
        std::wstring fname = (sl == std::wstring::npos) ? path : path.substr(sl + 1);
        auto dst = modelsDir + L"\\" + fname;
        if (!_wcsicmp(dst.c_str(), path.c_str()))
          continue;
        bool replacing = fileExistsW(dst);
        if (replacing) {
          prompting = true;
          int answer = MessageBoxW(hwnd, (L"覆盖现有模型？\n" + fname).c_str(), L"声映", MB_YESNO | MB_DEFBUTTON2);
          prompting = false;
          if (answer != IDYES)
            continue;
        }
        auto tmp = dst + L".incoming." + std::to_wstring(GetTickCount64());
        jobs.push_back({path, ext, fname, dst, tmp, replacing});
      } else if (ext == L".dll") {
        showToast(L"请手动将可信的运行库放入模型目录");
      } else if (ext == L".wav" || ext == L".mp3" || ext == L".m4a" || ext == L".flac" || ext == L".wma" ||
                 ext == L".mp4") {
        ++audioCount;
        if (audioToImport.empty())
          audioToImport = path;
      }
    }
    DragFinish(hDrop);

    if (skippedModelBusy) {
      showToast(L"录制或转写中已锁定模型，请完成后再导入");
    } else if (!jobs.empty()) {
      deferredAudio = audioToImport;
      nextModel();
      return;
    }
    if (!audioToImport.empty()) {
      startImportFile(audioToImport);
      if (audioCount > 1)
        showToast(L"本次仅导入首个音视频文件");
    }
  }

  float sc(float v) const;
  float headerHeight() const;
  void updateEditVisibility();
  void updateLayout();
  void paint();
  void drawMeter(D2D1_RECT_F meterCard);
  void refreshMeter();
  unsigned lastMissing = 0;
  std::string hitTest(float x, float y) const;

  void handleClick(const std::string &id) {
    if (preparing && id == "btn_record") {
      abortPrepare = true;
      showToast(L"正在取消准备…");
      return;
    }
    if (preparing || prompting || closePending || checkingModel)
      return;
    if (id.empty())
      return;
    const auto old = cfg;
    bool busy = state == AppState::Recording || state == AppState::Paused || state == AppState::Refining ||
                state == AppState::Importing;
    if (busy && (id == "next_voice" || id == "btn_refresh_models" || id == "btn_toggle_vp" || id == "btn_lang" ||
                 id.rfind("sel_asr_", 0) == 0 || id.rfind("src_", 0) == 0))
      return;
    if (id == "speaker_detail") {
      prompting = true;
      MessageBoxW(hwnd, speakerDetail.c_str(), L"声纹分析详情", MB_OK);
      prompting = false;
    } else if (id == "follow") {
      int end = GetWindowTextLengthW(editHwnd);
      SendMessageW(editHwnd, EM_SETSEL, end, end);
      SendMessageW(editHwnd, EM_SCROLLCARET, 0, 0);
      autoScroll = true;
      InvalidateRect(hwnd, nullptr, FALSE);
    } else if (id == "btn_record") {
      if (state == AppState::Recording || state == AppState::Paused)
        stopRecording();
      else
        startRecording();
    } else if (id == "btn_pause") {
      togglePauseRecording();
    } else if (id == "btn_settings") {
      settingsOpen = true;
      drawerScroll = 0;
      SetFocus(hwnd);
      capturingHotkey = false;
      updateEditVisibility();
      InvalidateRect(hwnd, nullptr, FALSE);
    } else if (id == "btn_close_settings" || id == "drawer_backdrop") {
      settingsOpen = false;
      capturingHotkey = false;
      updateEditVisibility();
      InvalidateRect(hwnd, nullptr, FALSE);
    } else if (id == "src_sys" || id == "src_both" || id == "src_mic") {
      cfg.source = (id == "src_sys") ? AudioSource::SystemOnly
                                     : (id == "src_both" ? AudioSource::SystemAndMic : AudioSource::MicOnly);
      persist(old);
      updateLayout();
      InvalidateRect(hwnd, nullptr, FALSE);
    } else if (id == "btn_denoise") {
      cfg.micDenoise = !cfg.micDenoise;
      if (!persist(old))
        return;
      capture.setMicDenoise(cfg.micDenoise);
      InvalidateRect(hwnd, nullptr, FALSE);
    } else if (id == "btn_lang") {
      if (scanned.asrModels.size() > 1) {
        size_t idx = 0;
        for (size_t i = 0; i < scanned.asrModels.size(); ++i) {
          if (&scanned.asrModels[i] == findSelectedModel()) {
            idx = i;
            break;
          }
        }
        auto &next = scanned.asrModels[(idx + 1) % scanned.asrModels.size()];
        cfg.lang = next.langCode;
        cfg.modelFile = wideToUtf8(next.fileName);
        if (!persist(old))
          return;
        showToast(L"已切换语言：" + findSelectedModel()->displayName);
        InvalidateRect(hwnd, nullptr, FALSE);
      } else {
        showToast(L"将其他语言 .tzf 拖入窗口即可扩展语种");
      }
    } else if (id == "btn_import") {
      pickImportFileDialog();
    } else if (id == "btn_cancel_import") {
      importCancel.store(true);
      showToast(L"正在取消离线转写…");
    } else if (id == "btn_skip_refine") {
      refineCancel.store(true);
      showToast(L"正在停止精修…");
    } else if (id == "btn_copy") {
      copyTranscript();
    } else if (id == "snapshot") {
      saveSnapshot();
    } else if (id == "btn_save") {
      saveTranscriptMd();
    } else if (id == "btn_open_models") {
      ensureDirW(modelsDir);
      ShellExecuteW(hwnd, L"open", modelsDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (id == "btn_model_help") {
      ShellExecuteW(hwnd, L"open", L"https://huggingface.co/TelegramMessenger/TinyASR/tree/main/models", nullptr,
                    nullptr, SW_SHOWNORMAL);
    } else if (id.rfind("sel_asr_", 0) == 0) {
      size_t idx = (size_t)std::strtoul(id.c_str() + 8, nullptr, 10);
      if (idx < scanned.asrModels.size() && &scanned.asrModels[idx] != findSelectedModel()) {
        cfg.lang = scanned.asrModels[idx].langCode;
        cfg.modelFile = wideToUtf8(scanned.asrModels[idx].fileName);
        if (!persist(old))
          return;
        showToast(L"已切换语音模型：" + scanned.asrModels[idx].displayName);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
    } else if (id == "next_voice" && scanned.voiceprintModels.size() > 1) {
      auto &vp = scanned.voiceprintModels[(voiceIndex() + 1) % scanned.voiceprintModels.size()];
      cfg.voiceFile = wideToUtf8(vp.displayName);
      if (persist(old)) {
        vpEngine.unload();
        showToast(L"声纹模型：" + vp.displayName);
      }
    } else if (id == "btn_toggle_vp") {
      cfg.voiceprintEnabled = !cfg.voiceprintEnabled;
      if (!persist(old))
        return;
      showToast(cfg.voiceprintEnabled ? L"已启用声纹识别（停录/导入后自动区分说话人）" : L"已关闭声纹识别");
      InvalidateRect(hwnd, nullptr, FALSE);
    } else if (id == "btn_refresh_models") {
      rescanModels();
      showToast(L"已刷新模型列表");
    } else if (id == "theme_system" || id == "theme_light" || id == "theme_dark") {
      cfg.theme = (id == "theme_system") ? "system" : (id == "theme_light" ? "light" : "dark");
      persist(old);
      applyTheme();
    } else if (id == "set_hotkey") {
      SetFocus(hwnd);
      capturingHotkey = true;
      InvalidateRect(hwnd, nullptr, FALSE);
    } else if (id == "recover_current") {
      if (state != AppState::Idle || dirty || documentChanged) {
        showToast(L"请在启动后、开始新任务前检查恢复目录");
        return;
      }
      settingsOpen = false;
      updateEditVisibility();
      showToast(L"正在检查当前保存目录…");
      recoverDraft(false, true);
    } else if (id == "set_savedir") {
      if ((state == AppState::Idle || state == AppState::Done) && !dirty)
        pickSaveDirDialog();
      else
        showToast(L"请先完成当前任务并保存文稿");
    } else if (id == "set_author") {
      copyWechat();
    } else if (id == "set_github") {
      ShellExecuteW(hwnd, L"open", L"https://github.com/say007go/Sonance", nullptr, nullptr, SW_SHOWNORMAL);
    }
  }
};

#include "recording_tasks.hpp"
#include "main_view.hpp"
#include "transcript_view.hpp"

App *gApp = nullptr;

LRESULT handleWindowMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (!gApp)
    return DefWindowProcW(hwnd, msg, wp, lp);

  switch (msg) {
  case WM_CREATE: {
    gApp->hwnd = hwnd;
    UINT dpi = GetDpiForWindow(hwnd);
    gApp->dpiScale = (dpi > 0) ? ((float)dpi / 96.f) : 1.0f;
    gApp->editHwnd = CreateWindowExW(
        0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN, 0, 0,
        100, 100, hwnd, (HMENU)1001, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(gApp->editHwnd, EM_SETLIMITTEXT, 0, 0); // Remove 32 KB Win32 limit
    gApp->rebuildEditFont();
    gApp->applyTheme();
    gApp->registerGlobalHotkey();
    DragAcceptFiles(hwnd, TRUE);
    SetTimer(hwnd, 3, 15000, nullptr);
    gApp->updateLayout();
    return 0;
  }
  case WM_GETMINMAXINFO: {
    auto *mmi = reinterpret_cast<MINMAXINFO *>(lp);
    mmi->ptMinTrackSize.x = (LONG)std::lround(460.f * gApp->dpiScale);
    mmi->ptMinTrackSize.y = (LONG)std::lround(440.f * gApp->dpiScale);
    return 0;
  }
  case WM_SIZE: {
    gApp->width = LOWORD(lp);
    gApp->height = HIWORD(lp);
    gApp->d2d.resize((UINT)gApp->width, (UINT)gApp->height);
    gApp->updateLayout();
    InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
  }
  case WM_DPICHANGED: {
    gApp->dpiScale = (float)HIWORD(wp) / 96.f;
    auto *rc = reinterpret_cast<const RECT *>(lp);
    SetWindowPos(hwnd, nullptr, rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    gApp->rebuildEditFont();
    gApp->updateLayout();
    InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
  }
  case WM_SETTINGCHANGE: {
    if (gApp->cfg.theme == "system")
      gApp->applyTheme();
    return 0;
  }
  case WM_CTLCOLORSTATIC:
  case WM_CTLCOLOREDIT: {
    HDC dc = (HDC)wp;
    bool dark = gApp->theme.dark;
    SetTextColor(dc, dark ? RGB(243, 243, 243) : RGB(24, 24, 24));
    SetBkColor(dc, dark ? RGB(38, 38, 38) : RGB(255, 255, 255));
    return (LRESULT)gApp->editBgBrush;
  }
  case WM_ERASEBKGND:
    return 1;
  case WM_PAINT: {
    PAINTSTRUCT ps{};
    BeginPaint(hwnd, &ps);
    gApp->paint();
    EndPaint(hwnd, &ps);
    return 0;
  }
  case WM_MOUSEMOVE: {
    float x = (float)(short)LOWORD(lp) / gApp->dpiScale;
    float y = (float)(short)HIWORD(lp) / gApp->dpiScale;
    std::string nid = gApp->hitTest(x, y);
    if (nid != gApp->hoverId) {
      gApp->hoverId = nid;
      SetCursor(LoadCursorW(nullptr, nid.empty() ? IDC_ARROW : IDC_HAND));
      InvalidateRect(hwnd, nullptr, FALSE);
    }
    return 0;
  }
  case WM_LBUTTONUP: {
    float x = (float)(short)LOWORD(lp) / gApp->dpiScale;
    float y = (float)(short)HIWORD(lp) / gApp->dpiScale;
    std::string cid = gApp->hitTest(x, y);
    gApp->handleClick(cid);
    return 0;
  }
  case WM_MOUSEWHEEL:
    if (gApp->settingsOpen) {
      gApp->drawerScroll = std::clamp(gApp->drawerScroll - GET_WHEEL_DELTA_WPARAM(wp) * 0.5f, 0.f, gApp->drawerMax);
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    break;
  case WM_SYSKEYDOWN:
  case WM_KEYDOWN: {
    if (gApp->settingsOpen && wp == VK_ESCAPE && !gApp->capturingHotkey) {
      gApp->handleClick("btn_close_settings");
      return 0;
    }
    if (gApp->capturingHotkey) {
      UINT vk = (UINT)wp;
      if (vk == VK_ESCAPE) {
        gApp->capturingHotkey = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (vk != VK_CONTROL && vk != VK_SHIFT && vk != VK_MENU && vk != VK_LWIN && vk != VK_RWIN) {
        uint32_t mod = 0;
        if (GetKeyState(VK_CONTROL) & 0x8000)
          mod |= MOD_CONTROL;
        if (GetKeyState(VK_MENU) & 0x8000)
          mod |= MOD_ALT;
        if (GetKeyState(VK_SHIFT) & 0x8000)
          mod |= MOD_SHIFT;
        if (mod != 0) {
          gApp->changeHotkey(mod, vk);
          InvalidateRect(hwnd, nullptr, FALSE);
        }
      }
      return 0;
    }
    break;
  }
  case WM_HOTKEY: {
    if (!gApp->checkingModel && !gApp->closePending && (int)wp == gApp->activeHotkey && !gApp->capturingHotkey &&
        !gApp->prompting) {
      if (gApp->preparing)
        gApp->abortPrepare = true;
      else if (gApp->state == AppState::Recording || gApp->state == AppState::Paused)
        gApp->stopRecording();
      else if (gApp->state == AppState::Idle || gApp->state == AppState::Done)
        gApp->startRecording();
    }
    return 0;
  }
  case WM_DROPFILES: {
    gApp->handleDropFiles((HDROP)wp);
    return 0;
  }
  case WM_QUERYENDSESSION:
    gApp->draft();
    return TRUE;
  case WM_COMMAND:
    if ((HWND)lp == gApp->editHwnd && HIWORD(wp) == EN_CHANGE)
      gApp->dirty = gApp->draftChanged = true;
    break;
  case WM_TIMER: {
    if (wp == 4) {
      KillTimer(hwnd, 4);
      if (gApp->preparing) {
        gApp->abortPrepare = true;
        gApp->showToast(L"初始化超时，正在取消准备");
      }
    }
    if (wp == 3)
      gApp->draft();
    if (wp == 5 && gApp->analyzing && !IsIconic(hwnd))
      InvalidateRect(hwnd, nullptr, FALSE);
    if (wp == TIMER_UI_TICK && gApp->capture.failed &&
        (gApp->state == AppState::Recording || gApp->state == AppState::Paused))
      SendMessageW(hwnd, WM_APP + 113, 0, 0);
    if (wp == TIMER_UI_TICK && !IsIconic(hwnd)) {
      unsigned missing = gApp->capture.missing.load();
      if (missing != gApp->lastMissing) {
        gApp->lastMissing = missing;
        InvalidateRect(hwnd, nullptr, FALSE);
      } else if (gApp->state == AppState::Recording && !gApp->settingsOpen)
        gApp->refreshMeter();
    } else if (wp == TIMER_TOAST_HIDE) {
      KillTimer(hwnd, TIMER_TOAST_HIDE);
      {
        std::lock_guard<std::mutex> lk(gApp->dataMtx);
        gApp->toastVisible = false;
      }
      InvalidateRect(hwnd, nullptr, FALSE);
    }
    return 0;
  }
  case WM_APP_UPDATE_UI: {
    if (wp == 1) {
      gApp->textPosted = false;
      if (gApp->state == AppState::Recording || gApp->state == AppState::Paused || gApp->state == AppState::Refining)
        gApp->syncEditTextFromWords(true);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
  }
  case App::modelDone:
    gApp->finishModel(wp != 0, lp != 0);
    return 0;
  case App::recoveryDone:
    if (gApp->recoveryThread.joinable())
      gApp->recoveryThread.join();
    gApp->acceptRecovery(false);
    return 0;
  case WM_APP_PREPARED:
    if (!gApp->preparing)
      return 0;
    if (gApp->prepareThread.joinable())
      gApp->prepareThread.join();
    KillTimer(hwnd, 4);
    gApp->preparing = false;
    if (!wp || gApp->abortPrepare) {
      if (wp) {
        gApp->cancelPreparedFiles();
      }
      if (gApp->closePending)
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
      else
        gApp->showToast(gApp->abortPrepare ? L"已取消录音准备"
                                           : L"录音初始化失败：" + utf8ToWide(gApp->prepareError));
    } else {
      gApp->currentWavPath = gApp->preparingStem + L".wav";
      gApp->newDocument(gApp->preparingStem);
      gApp->state = AppState::Recording;
      gApp->asrRunning = true;
      gApp->launch(gApp->asrThread, [] { gApp->asrStreamLoop(); }, [] { gApp->failLive(); });
      SetTimer(hwnd, TIMER_UI_TICK, 100, nullptr);
      if (gApp->diskError)
        gApp->stopRecording();
      else
        gApp->showToast(L"录音已开始");
    }
    gApp->updateLayout();
    return 0;
  case WM_APP + 113:
    gApp->stopRecording();
    gApp->showToast(L"采集异常，已停止并保留现有音频");
    return 0;
  case WM_APP_DISK_ERROR:
    gApp->stopRecording();
    gApp->showToast(L"录音写入失败，已停止录制，请检查磁盘空间");
    return 0;
  case WM_APP_FINISH_DONE: {
    if (gApp->refineThread.joinable())
      gApp->refineThread.join();
    gApp->state = AppState::Done;
    gApp->syncEditTextFromWords(true);
    gApp->updateLayout();
    KillTimer(hwnd, 5);
    if (wp == 1 || wp == 3)
      gApp->updateSpeakerSummary(wp == 1);
    const wchar_t *results[] = {L"已跳过精修，保留实时稿",       L"精修完成，可保存文稿",
                                L"精修失败，已保留实时稿",       L"精修完成，声纹标注不完整，点击底部查看",
                                L"未识别到有效语音，已保留原稿", L"录音写入失败，音频可能不完整，请保存实时稿"};
    gApp->showToast(gApp->missedLive && wp != 1 && wp != 3 && wp != 5 ? L"实时稿不完整，请重新导入录音"
                                                                      : results[wp < 6 ? wp : 2]);
    gApp->draft();
    if (gApp->saveOnClose) {
      gApp->saveOnClose = false;
      if (gApp->diskError || (wp != 1 && wp != 3) || !gApp->saveTranscriptMd())
        gApp->closePending = false;
      else if (wp == 3) {
        gApp->closePending = false;
        gApp->showToast(L"文稿已保存，声纹标注不完整，请核对后退出");
      }
    }
    if (gApp->closePending)
      PostMessageW(hwnd, WM_CLOSE, 0, 0);
    InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
  }
  case WM_APP_IMPORT_DONE: {
    KillTimer(hwnd, 5);
    if (gApp->importThread.joinable())
      gApp->importThread.join();
    if (wp && !gApp->importCancel && !gApp->imported.empty()) {
      gApp->committedWords = std::move(gApp->imported);
      gApp->liveOpenWords.clear();
      gApp->livePartialUtf8.clear();
      gApp->acceptImport();
      gApp->updateSpeakerSummary(wp == 1);
      gApp->state = AppState::Done;
      gApp->syncEditTextFromWords(true);
      gApp->showToast(gApp->readEditTextW().empty() ? L"未识别到有效语音"
                      : wp == 1                     ? L"离线文件转写完成"
                                                    : L"转写完成，声纹标注不完整，点击底部查看");
    } else {
      gApp->state = gApp->importStarted ? AppState::Done : gApp->stateBeforeImport;
      if (lp == 1)
        gApp->showToast(L"导入任务异常，已保留原稿");
      else if (gApp->importCancel)
        gApp->showToast(L"已取消导入，原文稿保留");
      else if (wp)
        gApp->showToast(L"未检测到语音，原文稿保留");
      gApp->imported.clear();
    }
    gApp->draft();
    if (gApp->closePending)
      PostMessageW(hwnd, WM_CLOSE, 0, 0);
    gApp->updateLayout();
    InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
  }
  case WM_APP_TOAST: {
    auto *p = reinterpret_cast<std::wstring *>(lp);
    if (p) {
      gApp->showToast(*p);
      delete p;
    }
    return 0;
  }
  case WM_APP_ERROR: {
    auto *p = reinterpret_cast<std::wstring *>(lp);
    if (p) {
      gApp->showToast(L"错误：" + *p);
      delete p;
    }
    return 0;
  }
  case WM_CLOSE: {
    if (gApp->checkingModel) {
      gApp->closePending = true;
      return 0;
    }
    if (gApp->prompting ||
        (gApp->closePending && (gApp->state == AppState::Refining || gApp->state == AppState::Importing)))
      return 0;
    if (gApp->preparing) {
      gApp->abortPrepare = true;
      gApp->closePending = true;
      return 0;
    }
    if (gApp->state == AppState::Recording || gApp->state == AppState::Paused) {
      gApp->prompting = true;
      int answer = MessageBoxW(hwnd,
                               L"是否停止录音并精修保存后退出？\n是：精修并保存。\n否：停止并保留录音，另行确认实时稿"
                               L"。\n取消：维持当前录制状态。",
                               L"声映 · 正在录音", MB_YESNOCANCEL | MB_DEFBUTTON3 | MB_ICONQUESTION);
      gApp->prompting = false;
      if (gApp->state == AppState::Recording || gApp->state == AppState::Paused)
        gApp->closeRecording(answer);
      return 0;
    }
    if (gApp->state == AppState::Refining || gApp->state == AppState::Importing) {
      gApp->closePending = true;
      gApp->refineCancel = true;
      gApp->importCancel = true;
      return 0;
    }
    gApp->closePending = false;
    if (!gApp->confirmChange())
      return 0;
    if (!gApp->draftPath.empty())
      DeleteFileW(gApp->draftPath.c_str());
    DestroyWindow(hwnd);
    return 0;
  }
  case WM_DESTROY: {
    gApp->stopRecovery = true;
    if (gApp->recoveryThread.joinable()) {
      gApp->recoveryThread.join();
    }
    if (gApp->modelThread.joinable())
      gApp->modelThread.join();
    if (gApp->prepareThread.joinable())
      gApp->prepareThread.join();
    UnregisterHotKey(hwnd, gApp->activeHotkey);
    gApp->importCancel.store(true);
    gApp->refineCancel.store(true);
    if (gApp->refineThread.joinable())
      gApp->refineThread.join();
    gApp->capture.stop();
    gApp->stopConsumer();
    if (gApp->importThread.joinable())
      gApp->importThread.join();
    gApp->wavWriter.close();
    gApp->vpEngine.unload();
    gApp->engine.unload();
    gApp->d2d.shutdown();
    if (gApp->editFont)
      DeleteObject(gApp->editFont);
    if (gApp->editBgBrush)
      DeleteObject(gApp->editBgBrush);
    PostQuitMessage(0);
    return 0;
  }
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
  try {
    return handleWindowMessage(hwnd, msg, wp, lp);
  } catch (...) {
    if (msg == WM_CREATE)
      return -1;
    if (msg == WM_NCCREATE)
      return FALSE;
    if (msg == WM_PAINT)
      ValidateRect(hwnd, nullptr);
    if (gApp && !gApp->prompting) {
      gApp->prompting = true;
      MessageBoxW(hwnd, L"当前操作异常，请先复制或保存已有文稿。", L"声映", MB_OK | MB_ICONERROR);
      gApp->prompting = false;
    }
    return 0;
  }
}
#include "self_test.hpp"

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR cmdLine, int nCmdShow) {
  std::wstring cmd = cmdLine ? cmdLine : L"";
  bool isTest = cmd.find(L"--test") != std::wstring::npos;
  bool isSmoke = cmd.find(L"--smoke") != std::wstring::npos;

  if (isTest) {
    AttachConsole(ATTACH_PARENT_PROCESS);
    FILE *fp = nullptr;
    freopen_s(&fp, "CONOUT$", "w", stdout);
    std::wstring testModels;
    size_t pos = cmd.find(L"--models=");
    if (pos != std::wstring::npos) {
      testModels = cmd.substr(pos + 9);
      if (!testModels.empty() && testModels.front() == L'"') {
        size_t endq = testModels.find(L'"', 1);
        testModels = (endq == std::wstring::npos) ? testModels.substr(1) : testModels.substr(1, endq - 1);
      } else {
        size_t sp = testModels.find(L' ');
        if (sp != std::wstring::npos)
          testModels = testModels.substr(0, sp);
      }
    }
    return runSelfTests(getExeDir(), testModels);
  }

  // Single instance check (bring existing window to front)
  HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Sonance_SingleInstance_Mutex");
  if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS && !isSmoke) {
    HWND existing = FindWindowW(L"SonanceMainWindow", nullptr);
    if (existing) {
      ShowWindow(existing, SW_RESTORE);
      SetForegroundWindow(existing);
    }
    CloseHandle(hMutex);
    return 0;
  }

  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  App app;
  gApp = &app;
  app.exeDir = getExeDir();
  app.configPath = app.exeDir + L"\\config.json";
  app.modelsDir = app.exeDir + L"\\models";
  app.cfg = AppConfig::load(app.configPath);
  app.rescanModels();

  if (!app.d2d.init()) {
    MessageBoxW(nullptr, L"无法初始化 Direct2D / DirectWrite 渲染引擎。", L"声映 Sonance", MB_ICONERROR);
    if (SUCCEEDED(comHr))
      CoUninitialize();
    return 1;
  }

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = WndProc;
  wc.hInstance = hInst;
  int smIconPx = GetSystemMetrics(SM_CXSMICON);
  if (smIconPx <= 0) smIconPx = 16;
  wc.hIcon = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(101), IMAGE_ICON, 48, 48, LR_DEFAULTCOLOR);
  wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(101), IMAGE_ICON, smIconPx, smIconPx, LR_DEFAULTCOLOR);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.lpszClassName = L"SonanceMainWindow";
  RegisterClassExW(&wc);

  HDC screenDc = GetDC(nullptr);
  float initScale = screenDc ? (float)GetDeviceCaps(screenDc, LOGPIXELSX) / 96.f : 1.0f;
  if (screenDc)
    ReleaseDC(nullptr, screenDc);

  int winW = (int)std::lround(560.f * initScale);
  int winH = (int)std::lround(620.f * initScale);
  int sx = (GetSystemMetrics(SM_CXSCREEN) - winW) / 2;
  int sy = (GetSystemMetrics(SM_CYSCREEN) - winH) / 2;

  HWND hwnd = CreateWindowExW(0, L"SonanceMainWindow", L"声映 Sonance", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, sx, sy,
                              winW, winH, nullptr, nullptr, hInst, nullptr);

  if (!hwnd) {
    if (SUCCEEDED(comHr))
      CoUninitialize();
    return 1;
  }
  ShowWindow(hwnd, isSmoke ? SW_SHOWNOACTIVATE : nCmdShow);
  UpdateWindow(hwnd);

  if (!isSmoke) {
    app.recoverDraft();
  }
  if (isSmoke) {
#ifdef SONANCE_QA
#include "qa.inc"
#endif
    MSG msg{};
    DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < 500) {
      while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }
      Sleep(16);
    }
    DestroyWindow(hwnd);
  } else {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }

  if (hMutex)
    CloseHandle(hMutex);
  if (SUCCEEDED(comHr))
    CoUninitialize();
  return 0;
}
