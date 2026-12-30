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
#include <thread>

using namespace sonance;

namespace {

constexpr UINT WM_APP_UPDATE_UI = WM_APP + 101;
constexpr UINT WM_APP_TOAST = WM_APP + 102;
constexpr UINT WM_APP_FINISH_DONE = WM_APP + 103;
constexpr UINT WM_APP_IMPORT_PROGRESS = WM_APP + 104;
constexpr UINT WM_APP_IMPORT_DONE = WM_APP + 105;
constexpr UINT WM_APP_ERROR = WM_APP + 106;

constexpr int HOTKEY_ID = 0x534E; // 'SN'
constexpr UINT_PTR TIMER_UI_TICK = 1;
constexpr UINT_PTR TIMER_TOAST_HIDE = 2;

enum class AppState { Idle, Recording, Paused, Refining, Importing, Done };

struct App {
  HWND hwnd = nullptr;
  HWND editHwnd = nullptr;
  HFONT editFont = nullptr;
  HBRUSH editBgBrush = nullptr;
  HICON appIcon = nullptr;

  std::wstring exeDir;
  std::wstring configPath;
  std::wstring modelsDir;

  AppConfig cfg;
  ScannedModels scanned;
  TinyAsrEngine engine;
  VoiceprintEngine vpEngine;
  AudioCaptureManager capture;
  WavWriter wavWriter;

  ui::D2DRenderer d2d;
  ui::Theme theme;
  float dpiScale = 1.0f;
  int width = 560;
  int height = 620;

  AppState state = AppState::Idle;
  bool settingsOpen = false;
  bool capturingHotkey = false;
  bool autoScroll = true;

  std::vector<ui::HitItem> hits;
  std::string hoverId;

  // Transcript data (guarded by dataMtx)
  std::mutex dataMtx;
  std::vector<TimedWord> committedWords;
  std::vector<TimedWord> liveOpenWords;
  std::string livePartialUtf8;
  std::string lastRenderedMd;
  std::wstring toastText;
  bool toastVisible = false;

  // Current session / import tracking
  std::wstring currentSlug;
  std::wstring currentWavPath;
  bool lastResultFromImport = false;
  std::wstring importFileName;
  std::atomic<float> importProgress{0.0f};
  std::atomic<bool> importCancel{false};
  std::atomic<float> refineProgress{0.0f};
  std::atomic<bool> refineCancel{false};
  std::thread importThread;

  // Background ASR streaming queue
  std::mutex pcmMtx;
  std::condition_variable pcmCv;
  std::queue<std::vector<float>> pcmQueue;
  std::atomic<bool> asrRunning{false};
  std::thread asrThread;

  bool resolveDarkTheme() const {
    if (cfg.theme == "dark") return true;
    if (cfg.theme == "light") return false;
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
    if (editBgBrush) { DeleteObject(editBgBrush); editBgBrush = nullptr; }
    editBgBrush = CreateSolidBrush(dark ? RGB(38, 38, 38) : RGB(255, 255, 255));
    if (editHwnd) {
      SetWindowTheme(editHwnd, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
      InvalidateRect(editHwnd, nullptr, TRUE);
    }
    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
  }

  void rebuildEditFont() {
    if (editFont) { DeleteObject(editFont); editFont = nullptr; }
    int px = (int)std::lround(14.5f * dpiScale);
    editFont = CreateFontW(-px, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    if (editHwnd && editFont) SendMessageW(editHwnd, WM_SETFONT, (WPARAM)editFont, TRUE);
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
    if (!hwnd || !PostMessageW(hwnd, WM_APP_TOAST, 0, (LPARAM)p)) delete p;
  }

  void postError(const std::wstring &msg) {
    auto *p = new std::wstring(msg);
    if (!hwnd || !PostMessageW(hwnd, WM_APP_ERROR, 0, (LPARAM)p)) delete p;
  }

  void registerGlobalHotkey() {
    if (!hwnd) return;
    UnregisterHotKey(hwnd, HOTKEY_ID);
    if (!RegisterHotKey(hwnd, HOTKEY_ID, cfg.hotkeyMod | MOD_NOREPEAT, cfg.hotkeyVk)) {
      showToast(L"全局快捷键 " + formatHotkey(cfg.hotkeyMod, cfg.hotkeyVk) + L" 被占用，可在设置中修改");
    }
  }

  void rescanModels() {
    scanned = scanModelsDir(modelsDir);
    if (!scanned.asrModels.empty()) {
      bool found = false;
      for (const auto &m : scanned.asrModels) {
        if (m.langCode == cfg.lang) { found = true; break; }
      }
      if (!found) cfg.lang = scanned.asrModels.front().langCode;
    }
    updateEditVisibility();
    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
  }

  const AsrModelEntry *findSelectedModel() const {
    for (const auto &m : scanned.asrModels) {
      if (m.langCode == cfg.lang) return &m;
    }
    return scanned.asrModels.empty() ? nullptr : &scanned.asrModels.front();
  }

  bool ensureVoiceprintLoaded(std::string &errOut) {
    if (scanned.voiceprintModels.empty() || !scanned.voiceprintModels.front().runtimeReady) {
      errOut = "未检测到声纹模型或 onnxruntime.dll";
      return false;
    }
    const auto &vp = scanned.voiceprintModels.front();
    if (vpEngine.isLoaded() && vpEngine.loadedModel() == vp.filePath) return true;
    std::wstring dllPath = modelsDir + L"\\onnxruntime.dll";
    if (!fileExistsW(dllPath)) dllPath = exeDir + L"\\onnxruntime.dll";
    return vpEngine.load(vp.filePath, dllPath, errOut);
  }

  void runVoiceprintOnWords(std::vector<TimedWord> &words, const std::vector<float> &pcm16k) {
    if (!cfg.voiceprintEnabled || words.empty() || pcm16k.size() < 8000) return;
    if (scanned.voiceprintModels.empty() || !scanned.voiceprintModels.front().runtimeReady) return;
    std::string err;
    if (ensureVoiceprintLoaded(err)) {
      vpEngine.assignSpeakers(words, pcm16k);
    }
  }

  bool ensureModelLoaded(std::string &errOut) {
    const AsrModelEntry *m = findSelectedModel();
    if (!m || scanned.vadPath.empty()) {
      errOut = "未在 models 目录找到必需的语音识别模型（.tzf 与 silero_vad.onnx）";
      return false;
    }
    if (engine.isLoaded() && engine.loadedTzf() == m->filePath) return true;
    return engine.load(m->filePath, scanned.vadPath, scanned.paraPath, 4, errOut);
  }

  void updateEditScrollbar() {
    if (!editHwnd) return;
    RECT rc{};
    GetClientRect(editHwnd, &rc);
    int lineCount = (int)SendMessageW(editHwnd, EM_GETLINECOUNT, 0, 0);
    int lineH = std::max(14, (int)std::lround(19.f * dpiScale));
    int visibleLines = std::max(1, (int)((rc.bottom - rc.top) / lineH));
    ShowScrollBar(editHwnd, SB_VERT, lineCount > visibleLines ? TRUE : FALSE);
  }

  void syncEditTextFromWords(bool scrollToEnd) {
    if (!editHwnd) return;
    std::string md;
    {
      std::lock_guard<std::mutex> lk(dataMtx);
      if (liveOpenWords.empty()) {
        md = wordsToMarkdown(committedWords);
      } else {
        std::vector<TimedWord> combined = committedWords;
        combined.insert(combined.end(), liveOpenWords.begin(), liveOpenWords.end());
        md = wordsToMarkdown(combined);
      }
    }
    if (md == lastRenderedMd) return;
    lastRenderedMd = md;
    // Convert \n to \r\n for Win32 EDIT
    std::string crlf;
    crlf.reserve(md.size() + 64);
    for (char c : md) {
      if (c == '\n') crlf += "\r\n";
      else if (c != '\r') crlf.push_back(c);
    }
    std::wstring w = utf8ToWide(crlf);
    SetWindowTextW(editHwnd, w.c_str());
    updateEditScrollbar();
    if (scrollToEnd) {
      int len = GetWindowTextLengthW(editHwnd);
      SendMessageW(editHwnd, EM_SETSEL, (WPARAM)len, (LPARAM)len);
      SendMessageW(editHwnd, EM_SCROLLCARET, 0, 0);
    }
  }

  std::wstring readEditTextW() const {
    if (!editHwnd) return {};
    int len = GetWindowTextLengthW(editHwnd);
    if (len <= 0) return {};
    std::wstring w((size_t)len + 1, L'\0');
    GetWindowTextW(editHwnd, w.data(), len + 1);
    w.resize((size_t)len);
    return w;
  }

  // ── Recording Control ───────────────────────────────────────────────────
  void startRecording() {
    if (state == AppState::Recording || state == AppState::Paused ||
        state == AppState::Refining || state == AppState::Importing) return;
    if (!scanned.hasRunnableAsr()) {
      showToast(L"请先将 .tzf 与 silero_vad.onnx 放入 models\\ 目录");
      return;
    }

    std::string err;
    if (!ensureModelLoaded(err)) {
      showToast(L"模型加载失败：" + utf8ToWide(err));
      return;
    }
    if (!engine.startSession(cfg.lang, err)) {
      showToast(L"创建识别会话失败：" + utf8ToWide(err));
      return;
    }

    std::wstring saveDir = cfg.resolvedSaveDir(exeDir);
    ensureDirW(saveDir);
    currentSlug = makeTimestampSlug();
    currentWavPath = saveDir + L"\\" + currentSlug + L".wav";
    lastResultFromImport = false;
    if (!wavWriter.open(currentWavPath, 16000)) {
      showToast(L"无法创建录音文件，请检查保存目录权限");
      engine.endSession();
      return;
    }

    {
      std::lock_guard<std::mutex> lk(dataMtx);
      committedWords.clear();
      liveOpenWords.clear();
      livePartialUtf8.clear();
    }
    lastRenderedMd.clear();
    SetWindowTextW(editHwnd, L"");
    updateEditScrollbar();

    // Start ASR consumer thread
    {
      std::lock_guard<std::mutex> lk(pcmMtx);
      while (!pcmQueue.empty()) pcmQueue.pop();
    }
    asrRunning.store(true);
    asrThread = std::thread([this]() { asrStreamLoop(); });

    // Start WASAPI capture
    bool ok = capture.start(
        cfg.source, cfg.micDenoise,
        [this](const float *pcm, size_t n) {
          wavWriter.writeFloat(pcm, n);
          {
            std::lock_guard<std::mutex> lk(pcmMtx);
            pcmQueue.emplace(pcm, pcm + n);
          }
          pcmCv.notify_one();
        },
        [this](const std::wstring &ev) { postToast(ev); },
        err);

    if (!ok) {
      asrRunning.store(false);
      pcmCv.notify_all();
      if (asrThread.joinable()) asrThread.join();
      wavWriter.close();
      DeleteFileW(currentWavPath.c_str());
      engine.endSession();
      showToast(L"启动录制失败：" + utf8ToWide(err));
      return;
    }

    state = AppState::Recording;
    SetTimer(hwnd, TIMER_UI_TICK, 60, nullptr);
    updateLayout();
    InvalidateRect(hwnd, nullptr, FALSE);
  }

  void togglePauseRecording() {
    if (state == AppState::Recording) {
      capture.setPaused(true);
      state = AppState::Paused;
      showToast(L"录制已暂停，点击「继续」无缝续录");
      InvalidateRect(hwnd, nullptr, FALSE);
    } else if (state == AppState::Paused) {
      capture.setPaused(false);
      state = AppState::Recording;
      showToast(L"已继续录制");
      InvalidateRect(hwnd, nullptr, FALSE);
    }
  }

  void stopRecording() {
    if (state != AppState::Recording && state != AppState::Paused) return;
    capture.setPaused(false);
    state = AppState::Refining;
    refineProgress.store(0.0f);
    refineCancel.store(false);
    KillTimer(hwnd, TIMER_UI_TICK);
    updateLayout();
    InvalidateRect(hwnd, nullptr, FALSE);

    std::string lang = cfg.lang;
    // Stop capture, finalize WAV, then run full-context beam=4 file pass + optional voiceprint clustering
    std::thread([this, lang]() {
      capture.stop();
      wavWriter.close();
      asrRunning.store(false);
      pcmCv.notify_all();
      if (asrThread.joinable()) asrThread.join();

      if (!currentWavPath.empty() && !refineCancel.load()) {
        std::vector<float> pcm;
        if (VoiceprintEngine::readWav16k(currentWavPath, pcm) && pcm.size() >= 3200) {
          std::vector<TimedWord> refinedWords;
          std::string err;
          size_t off = 0;
          bool ok = engine.transcribePcmStream(
              lang,
              [&](std::vector<float> &buf) {
                if (off >= pcm.size()) return (size_t)0;
                size_t take = std::min<size_t>(16000 * 3, pcm.size() - off);
                buf.assign(pcm.begin() + off, pcm.begin() + off + take);
                off += take;
                return take;
              },
              [this](float prog, const std::vector<TimedWord> &) {
                refineProgress.store(prog);
                if (hwnd) PostMessageW(hwnd, WM_APP_UPDATE_UI, 0, 0);
              },
              refineCancel, refinedWords, err);

          if (ok && !refinedWords.empty()) {
            if (cfg.voiceprintEnabled) {
              runVoiceprintOnWords(refinedWords, pcm);
            }
            std::lock_guard<std::mutex> lk(dataMtx);
            committedWords = std::move(refinedWords);
            liveOpenWords.clear();
            livePartialUtf8.clear();
          } else if (cfg.voiceprintEnabled) {
            // Fallback: if skipped/empty, still optionally run voiceprint on live transcript
            std::vector<TimedWord> copyWords;
            {
              std::lock_guard<std::mutex> lk(dataMtx);
              copyWords = committedWords;
            }
            runVoiceprintOnWords(copyWords, pcm);
            std::lock_guard<std::mutex> lk(dataMtx);
            committedWords = std::move(copyWords);
          }
        }
      }

      if (hwnd) PostMessageW(hwnd, WM_APP_FINISH_DONE, refineCancel.load() ? 0 : 1, 0);
    }).detach();
  }

  void asrStreamLoop() {
    StreamCallbacks cb;
    cb.onCommit = [this](const std::vector<TimedWord> &words) {
      {
        std::lock_guard<std::mutex> lk(dataMtx);
        committedWords.insert(committedWords.end(), words.begin(), words.end());
        liveOpenWords.clear();
      }
      if (hwnd) PostMessageW(hwnd, WM_APP_UPDATE_UI, 1, 0);
    };
    cb.onPartial = [this](const std::vector<TimedWord> &openWords, const std::string &tailText) {
      bool hasOpen = false;
      {
        std::lock_guard<std::mutex> lk(dataMtx);
        liveOpenWords = openWords;
        livePartialUtf8 = tailText;
        hasOpen = !openWords.empty();
      }
      if (hwnd) PostMessageW(hwnd, WM_APP_UPDATE_UI, hasOpen ? 1 : 0, 0);
    };
    cb.onReplace = [this](const std::vector<TimedWord> &words) {
      {
        std::lock_guard<std::mutex> lk(dataMtx);
        committedWords = words;
        liveOpenWords.clear();
        livePartialUtf8.clear();
      }
      if (hwnd) PostMessageW(hwnd, WM_APP_UPDATE_UI, 1, 0);
    };

    std::vector<float> batch;
    batch.reserve(4800);
    while (true) {
      {
        std::unique_lock<std::mutex> lk(pcmMtx);
        pcmCv.wait(lk, [&]() { return !pcmQueue.empty() || !asrRunning.load(); });
        while (!pcmQueue.empty()) {
          auto &front = pcmQueue.front();
          batch.insert(batch.end(), front.begin(), front.end());
          pcmQueue.pop();
        }
      }
      if (!batch.empty()) {
        engine.pushSessionPcm(batch.data(), batch.size(), cb);
        batch.clear();
      }
      if (!asrRunning.load()) {
        std::lock_guard<std::mutex> lk(pcmMtx);
        if (pcmQueue.empty()) break;
      }
    }
    engine.finishSession(cb);
  }

  // ── Offline Audio/Video File Import ─────────────────────────────────────
  void startImportFile(const std::wstring &filePath) {
    if (state == AppState::Recording || state == AppState::Paused ||
        state == AppState::Refining || state == AppState::Importing) {
      showToast(L"当前正在录制或转写中，请稍候再导入");
      return;
    }
    if (!scanned.hasRunnableAsr()) {
      showToast(L"请先将 .tzf 与 silero_vad.onnx 放入 models\\ 目录");
      return;
    }
    if (importThread.joinable()) importThread.join();

    size_t slash = filePath.find_last_of(L"\\/");
    importFileName = (slash == std::wstring::npos) ? filePath : filePath.substr(slash + 1);
    size_t dot = importFileName.rfind(L'.');
    currentSlug = (dot == std::wstring::npos) ? importFileName : importFileName.substr(0, dot);
    currentWavPath.clear();
    lastResultFromImport = true;

    {
      std::lock_guard<std::mutex> lk(dataMtx);
      committedWords.clear();
      liveOpenWords.clear();
      livePartialUtf8 = "正在解码并执行离线二遍精修…";
    }
    lastRenderedMd.clear();
    SetWindowTextW(editHwnd, L"");
    updateEditScrollbar();

    state = AppState::Importing;
    importProgress.store(0.0f);
    importCancel.store(false);
    updateLayout();
    InvalidateRect(hwnd, nullptr, FALSE);

    std::string lang = cfg.lang;
    importThread = std::thread([this, filePath, lang]() {
      std::string err;
      if (!ensureModelLoaded(err)) {
        postError(L"模型加载失败：" + utf8ToWide(err));
        if (hwnd) PostMessageW(hwnd, WM_APP_IMPORT_DONE, 0, 0);
        return;
      }

      MediaFileDecoder dec;
      if (!dec.open(filePath, err)) {
        postError(utf8ToWide(err));
        if (hwnd) PostMessageW(hwnd, WM_APP_IMPORT_DONE, 0, 0);
        return;
      }

      std::vector<TimedWord> outWords;
      std::vector<float> cachedPcm;
      bool wantVp = cfg.voiceprintEnabled && !scanned.voiceprintModels.empty() &&
                    scanned.voiceprintModels.front().runtimeReady;
      bool ok = engine.transcribePcmStream(
          lang,
          [&](std::vector<float> &buf) {
            size_t got = dec.readChunk(buf, 16000 * 3);
            // Cap in-memory PCM cache at ~45 min (43M samples) for voiceprint clustering
            if (wantVp && got > 0 && cachedPcm.size() < 43200000) {
              cachedPcm.insert(cachedPcm.end(), buf.begin(), buf.begin() + got);
            }
            return got;
          },
          [this](float prog, const std::vector<TimedWord> &partialWords) {
            importProgress.store(prog);
            {
              std::lock_guard<std::mutex> lk(dataMtx);
              committedWords = partialWords;
            }
            if (hwnd) PostMessageW(hwnd, WM_APP_IMPORT_PROGRESS, 0, 0);
          },
          importCancel, outWords, err);

      dec.close();

      if (ok) {
        if (wantVp && !cachedPcm.empty()) {
          runVoiceprintOnWords(outWords, cachedPcm);
        }
        {
          std::lock_guard<std::mutex> lk(dataMtx);
          committedWords = std::move(outWords);
          livePartialUtf8.clear();
        }
        if (hwnd) PostMessageW(hwnd, WM_APP_IMPORT_DONE, 1, 0);
      } else {
        if (!importCancel.load() && !err.empty()) postError(utf8ToWide(err));
        if (hwnd) PostMessageW(hwnd, WM_APP_IMPORT_DONE, 0, 0);
      }
    });
  }

  // ── Save & Clipboard ────────────────────────────────────────────────────
  void copyTranscript() {
    std::wstring w = readEditTextW();
    if (w.empty()) { showToast(L"当前暂无可复制的文稿"); return; }
    if (OpenClipboard(hwnd)) {
      EmptyClipboard();
      size_t bytes = (w.size() + 1) * sizeof(wchar_t);
      HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
      if (h) {
        std::memcpy(GlobalLock(h), w.c_str(), bytes);
        GlobalUnlock(h);
        SetClipboardData(CF_UNICODETEXT, h);
      }
      CloseClipboard();
      showToast(L"已复制全文到剪贴板");
    }
  }

  void copyWechat() {
    const wchar_t *wx = L"say007go";
    if (OpenClipboard(hwnd)) {
      EmptyClipboard();
      size_t bytes = (wcslen(wx) + 1) * sizeof(wchar_t);
      HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
      if (h) {
        std::memcpy(GlobalLock(h), wx, bytes);
        GlobalUnlock(h);
        SetClipboardData(CF_UNICODETEXT, h);
      }
      CloseClipboard();
      showToast(L"已复制微信号：say007go");
    }
  }

  void saveTranscriptMd() {
    std::wstring w = readEditTextW();
    if (w.empty()) { showToast(L"当前暂无可保存的文稿"); return; }
    // Normalize CRLF -> LF for clean UTF-8 Markdown
    std::wstring lf;
    lf.reserve(w.size());
    for (wchar_t c : w) if (c != L'\r') lf.push_back(c);

    std::wstring saveDir = cfg.resolvedSaveDir(exeDir);
    ensureDirW(saveDir);
    std::wstring slug = currentSlug.empty() ? makeTimestampSlug() : currentSlug;
    std::wstring mdPath = saveDir + L"\\" + slug + L".md";

    if (writeTextFileAtomicW(mdPath, wideToUtf8(lf))) {
      if (!lastResultFromImport && !currentWavPath.empty() && fileExistsW(currentWavPath)) {
        showToast(L"已保存 " + slug + L".md 与 .wav");
      } else {
        showToast(L"已保存 " + slug + L".md");
      }
    } else {
      showToast(L"保存失败，请检查目标目录写权限");
    }
  }

  void pickImportFileDialog() {
    wchar_t buf[MAX_PATH * 4]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = L"音视频文件 (*.wav;*.mp3;*.m4a;*.flac;*.wma;*.mp4)\0*.wav;*.mp3;*.m4a;*.flac;*.wma;*.mp4\0所有文件 (*.*)\0*.*\0";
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
        cfg.saveDir = wideToUtf8(path);
        cfg.save(configPath);
        showToast(L"已更新保存目录");
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      CoTaskMemFree(pidl);
    }
  }

  void handleDropFiles(HDROP hDrop) {
    UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
    bool isBusy = (state == AppState::Recording || state == AppState::Paused ||
                   state == AppState::Refining || state == AppState::Importing);
    bool copiedModel = false;
    bool skippedModelBusy = false;
    std::wstring audioToImport;

    for (UINT i = 0; i < count; ++i) {
      wchar_t buf[MAX_PATH * 4]{};
      if (!DragQueryFileW(hDrop, i, buf, (UINT)(sizeof(buf) / sizeof(buf[0])))) continue;
      std::wstring path = buf;
      size_t dot = path.rfind(L'.');
      std::wstring ext = (dot == std::wstring::npos) ? L"" : path.substr(dot);
      std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);

      if (ext == L".tzf" || ext == L".tpar" || ext == L".onnx" || ext == L".dll") {
        if (isBusy) {
          skippedModelBusy = true;
          continue;
        }
        ensureDirW(modelsDir);
        size_t sl = path.find_last_of(L"\\/");
        std::wstring fname = (sl == std::wstring::npos) ? path : path.substr(sl + 1);
        if (CopyFileW(path.c_str(), (modelsDir + L"\\" + fname).c_str(), FALSE)) {
          copiedModel = true;
        }
      } else if (ext == L".wav" || ext == L".mp3" || ext == L".m4a" ||
                 ext == L".flac" || ext == L".wma" || ext == L".mp4") {
        if (audioToImport.empty()) audioToImport = path;
      }
    }
    DragFinish(hDrop);

    if (skippedModelBusy) {
      showToast(L"录制或转写中已锁定模型，请完成后再导入");
    } else if (copiedModel) {
      rescanModels();
      showToast(L"已导入模型文件到 models\\ 目录");
    }
    if (!audioToImport.empty()) {
      startImportFile(audioToImport);
    }
  }

  // ── Layout & Painting (Single Source of Truth for Rects) ────────────────
  float sc(float v) const { return v * dpiScale; }

  float headerHeight() const {
    float h = 104.f; // 14 pad + 40 row1 + 10 gap + 28 row2 + 12 pad
    if (cfg.source == AudioSource::SystemAndMic) h += 32.f;
    if (state == AppState::Refining) h += 48.f;
    if (state == AppState::Importing) h += 48.f;
    return h;
  }

  void updateEditVisibility() {
    if (!editHwnd) return;
    bool show = scanned.hasRunnableAsr() && !settingsOpen;
    ShowWindow(editHwnd, show ? SW_SHOW : SW_HIDE);
  }

  void updateLayout() {
    if (!editHwnd) return;
    float top = headerHeight();
    float footerH = 44.f;
    float liveH = 52.f;
    int x = (int)std::lround(sc(18.f));
    int y = (int)std::lround(sc(top + 10.f));
    int w = std::max(100, (int)std::lround(sc((float)width / dpiScale - 36.f)));
    int h = std::max(60, (int)std::lround(sc((float)height / dpiScale - top - footerH - liveH - 18.f)));
    MoveWindow(editHwnd, x, y, w, h, TRUE);
    updateEditScrollbar();
    updateEditVisibility();
  }

  void paint() {
    if (!hwnd) return;
    RECT cr{};
    GetClientRect(hwnd, &cr);
    UINT pw = (UINT)std::max<LONG>(1, cr.right - cr.left);
    UINT ph = (UINT)std::max<LONG>(1, cr.bottom - cr.top);
    if (!d2d.ensureTarget(hwnd, pw, ph)) return;

    float W = (float)pw / dpiScale;
    float H = (float)ph / dpiScale;
    hits.clear();

    d2d.rt->BeginDraw();
    d2d.rt->SetTransform(D2D1::Matrix3x2F::Scale(dpiScale, dpiScale));
    d2d.rt->Clear(theme.surfaceBase);

    auto addHit = [&](D2D1_RECT_F rc, const std::string &id, bool enabled = true) {
      hits.push_back({rc, id, enabled});
    };
    auto isHover = [&](const std::string &id) { return hoverId == id; };

    // ── Header Area ───────────────────────────────────────────────────────
    float y = 14.f;
    float pad = 14.f;

    // Row 1: Primary Record Button (splits into Pause/Resume + Stop while active) + Timer/Level Card + Settings Gear
    float gearW = 36.f;
    float btnW = 166.f;
    bool isLiveSession = (state == AppState::Recording || state == AppState::Paused);
    D2D1_RECT_F recRc = D2D1::RectF(pad, y, pad + btnW, y + 40.f);

    if (isLiveSession) {
      float halfW = (btnW - 6.f) * 0.5f;
      D2D1_RECT_F pauseRc = D2D1::RectF(pad, y, pad + halfW, y + 40.f);
      D2D1_RECT_F stopRc  = D2D1::RectF(pauseRc.right + 6.f, y, pad + btnW, y + 40.f);
      addHit(pauseRc, "btn_pause");
      addHit(stopRc, "btn_record");

      if (state == AppState::Paused) {
        d2d.fillRR(pauseRc, 6.f, isHover("btn_pause") ? theme.accentHover : theme.accent);
        d2d.drawIcon("play", pauseRc.left + 21.f, (pauseRc.top + pauseRc.bottom) * 0.5f, 14.f, theme.accentText);
        d2d.drawText(L"继续", D2D1::RectF(pauseRc.left + 31.f, pauseRc.top, pauseRc.right - 8.f, pauseRc.bottom), theme.accentText, 12.5f, 600, 0);
      } else {
        d2d.fillRR(pauseRc, 6.f, isHover("btn_pause") ? theme.surfaceCardHover : theme.surfaceCard);
        d2d.drawRR(pauseRc, 6.f, theme.strokeStrong, 1.f);
        d2d.drawIcon("pause", pauseRc.left + 21.f, (pauseRc.top + pauseRc.bottom) * 0.5f, 14.f, theme.textPrimary);
        d2d.drawText(L"暂停", D2D1::RectF(pauseRc.left + 31.f, pauseRc.top, pauseRc.right - 8.f, pauseRc.bottom), theme.textPrimary, 12.5f, 500, 0);
      }

      d2d.fillRR(stopRc, 6.f, isHover("btn_record") ? theme.dangerHover : theme.danger);
      d2d.drawIcon("stop", stopRc.left + 21.f, (stopRc.top + stopRc.bottom) * 0.5f, 14.f, theme.dangerText);
      d2d.drawText(L"停止", D2D1::RectF(stopRc.left + 31.f, stopRc.top, stopRc.right - 8.f, stopRc.bottom), theme.dangerText, 12.5f, 600, 0);
    } else {
      bool recEnabled = scanned.hasRunnableAsr() && state != AppState::Refining && state != AppState::Importing;
      addHit(recRc, "btn_record", recEnabled);

      D2D1_COLOR_F recBg = recEnabled ? (isHover("btn_record") ? theme.accentHover : theme.accent) : theme.surfaceCardActive;
      D2D1_COLOR_F recFg = recEnabled ? theme.accentText : theme.textDisabled;
      std::wstring recLabel = (state == AppState::Refining) ? L"精修中…" : (state == AppState::Done ? L"开始新录制" : L"开始录制");
      d2d.fillRR(recRc, 6.f, recBg);
      d2d.fillCircle(recRc.left + 17.5f, recRc.top + 20.f, 4.5f, recFg);
      d2d.drawText(recLabel, D2D1::RectF(recRc.left + 28.f, recRc.top, recRc.left + 104.f, recRc.bottom), recFg, 13.f, 600);
      std::wstring hk = formatHotkey(cfg.hotkeyMod, cfg.hotkeyVk);
      d2d.drawText(hk, D2D1::RectF(recRc.left + 96.f, recRc.top, recRc.right - 10.f, recRc.bottom),
                   D2D1::ColorF(recFg.r, recFg.g, recFg.b, 0.78f), 10.5f, 400, 2);
    }

    // Settings gear button (official Fluent settings vector icon)
    D2D1_RECT_F gearRc = D2D1::RectF(W - pad - gearW, y, W - pad, y + 40.f);
    addHit(gearRc, "btn_settings");
    d2d.fillRR(gearRc, 6.f, isHover("btn_settings") ? theme.surfaceCardHover : theme.surfaceCard);
    d2d.drawRR(gearRc, 6.f, theme.strokeSubtle, 1.f);
    d2d.drawIcon("settings", (gearRc.left + gearRc.right) * 0.5f, (gearRc.top + gearRc.bottom) * 0.5f, 17.f,
                 isHover("btn_settings") ? theme.accent : theme.textSecondary);

    // Timer + 16-bar Level Meter Card (middle)
    D2D1_RECT_F meterCard = D2D1::RectF(recRc.right + 10.f, y, gearRc.left - 10.f, y + 40.f);
    d2d.fillRR(meterCard, 6.f, theme.surfaceCard);
    d2d.drawRR(meterCard, 6.f, theme.strokeSubtle, 1.f);

    D2D1_COLOR_F dotCol = (state == AppState::Recording) ? theme.danger
                        : (state == AppState::Paused ? ui::rgba(245, 158, 11, 1.0f)
                        : (state == AppState::Done ? theme.success : theme.textDisabled));
    d2d.fillCircle(meterCard.left + 15.f, meterCard.top + 20.f, 3.8f, dotCol);
    std::wstring timeStr = utf8ToWide(formatDuration(capture.elapsedSeconds()));
    d2d.drawText(timeStr, D2D1::RectF(meterCard.left + 25.f, meterCard.top, meterCard.left + 108.f, meterCard.bottom),
                 theme.textPrimary, 13.5f, 600, 0, true);

    float meterLeft = meterCard.left + 114.f;
    float meterRight = meterCard.right - 12.f;
    if (meterRight - meterLeft > 40.f) {
      int nBars = 16;
      float gap = 2.5f;
      float bw = std::max(2.f, std::min(4.f, (meterRight - meterLeft - gap * (nBars - 1)) / nBars));
      float totalW = nBars * bw + (nBars - 1) * gap;
      float startX = meterRight - totalW;
      float lv = (state == AppState::Recording) ? capture.currentLevel() : 0.0f;
      for (int i = 0; i < nBars; ++i) {
        float thresh = (float)(i + 1) / (float)nBars;
        bool active = (lv >= thresh * 0.85f && lv > 0.02f);
        float bh = active ? (5.f + 13.f * std::min(1.f, (float)(i + 2) / (float)nBars)) : 3.f;
        float bx = startX + i * (bw + gap);
        float by = meterCard.top + 28.f - bh;
        D2D1_COLOR_F bc = !active ? theme.strokeStrong : (i >= 13 ? theme.danger : theme.accent);
        d2d.fillRR(D2D1::RectF(bx, by, bx + bw, meterCard.top + 28.f), 1.5f, bc);
      }
    }

    // Row 2: 3-way Source Segmented Control + Denoise + Language
    y += 50.f;
    float segW = 216.f;
    D2D1_RECT_F segBg = D2D1::RectF(pad, y, pad + segW, y + 28.f);
    d2d.fillRR(segBg, 6.f, theme.surfaceCardActive);
    d2d.drawRR(segBg, 6.f, theme.strokeSubtle, 1.f);
    const wchar_t *srcLabels[3] = {L"仅系统声", L"系统 + 麦", L"仅麦克风"};
    const char *srcIds[3] = {"src_sys", "src_both", "src_mic"};
    float sw = (segW - 4.f) / 3.f;
    for (int i = 0; i < 3; ++i) {
      D2D1_RECT_F r = D2D1::RectF(segBg.left + 2.f + i * sw, segBg.top + 2.f,
                                  segBg.left + 2.f + (i + 1) * sw, segBg.bottom - 2.f);
      bool active = ((int)cfg.source == i);
      addHit(r, srcIds[i], !isLiveSession);
      if (active) {
        d2d.fillRR(r, 4.5f, theme.surfaceCard);
        d2d.drawRR(r, 4.5f, theme.strokeSubtle, 1.f);
      }
      d2d.drawText(srcLabels[i], r, active ? theme.textPrimary : theme.textSecondary, 11.5f, active ? 600 : 400, 1);
    }

    // Right side of Row 2: Language button + optional Denoise toggle
    float langW = 128.f;
    D2D1_RECT_F langRc = D2D1::RectF(W - pad - langW, y, W - pad, y + 28.f);
    bool isModelLocked = isLiveSession || state == AppState::Refining || state == AppState::Importing;
    addHit(langRc, "btn_lang", !isModelLocked && !scanned.asrModels.empty());
    d2d.fillRR(langRc, 6.f, (!isModelLocked && isHover("btn_lang")) ? theme.surfaceCardHover : theme.surfaceCard);
    d2d.drawRR(langRc, 6.f, theme.strokeSubtle, 1.f);
    const AsrModelEntry *selM = findSelectedModel();
    std::wstring langLabel = selM ? (selM->displayName + L" ▾") : L"无语言模型";
    d2d.drawText(langLabel, D2D1::RectF(langRc.left + 8.f, langRc.top, langRc.right - 8.f, langRc.bottom),
                 (selM && !isModelLocked) ? theme.textPrimary : theme.textDisabled, 11.5f, 400, 1);

    if (cfg.source != AudioSource::SystemOnly) {
      float dnW = 72.f;
      D2D1_RECT_F dnRc = D2D1::RectF(langRc.left - 8.f - dnW, y, langRc.left - 8.f, y + 28.f);
      addHit(dnRc, "btn_denoise");
      d2d.fillRR(dnRc, 6.f, isHover("btn_denoise") ? theme.surfaceCardHover : theme.surfaceCard);
      d2d.drawRR(dnRc, 6.f, cfg.micDenoise ? theme.accent : theme.strokeSubtle, 1.f);
      std::wstring dnTxt = cfg.micDenoise ? L"☑ 降噪" : L"☐ 降噪";
      d2d.drawText(dnTxt, dnRc, cfg.micDenoise ? theme.accent : theme.textSecondary, 11.5f, 500, 1);
    }

    y += 40.f;

    // Optional Echo Tip
    if (cfg.source == AudioSource::SystemAndMic) {
      D2D1_RECT_F tipRc = D2D1::RectF(pad, y - 4.f, W - pad, y + 22.f);
      d2d.fillRR(tipRc, 5.f, theme.accentSoft);
      d2d.drawText(L"提示：同时启用系统声与麦克风时，建议佩戴耳机以防外放回声。",
                   D2D1::RectF(tipRc.left + 10.f, tipRc.top, tipRc.right - 10.f, tipRc.bottom),
                   theme.accent, 11.f, 400, 0);
      y += 32.f;
    }

    // Optional Refining / Importing Progress Banner
    if (state == AppState::Refining) {
      D2D1_RECT_F banRc = D2D1::RectF(pad, y - 2.f, W - pad, y + 42.f);
      d2d.fillRR(banRc, 5.f, theme.accentSoft);
      float pct = std::clamp(refineProgress.load(), 0.0f, 1.0f);
      int pctInt = (int)std::lround(pct * 100.0f);
      std::wstring label = L"正在全上下文高精度精修（beam=4）" +
                           (cfg.voiceprintEnabled ? std::wstring(L"+ 声纹区分") : std::wstring(L"")) +
                           L" · " + std::to_wstring(pctInt) + L"%";
      d2d.drawText(label, D2D1::RectF(banRc.left + 10.f, banRc.top + 3.f, banRc.right - 66.f, banRc.top + 23.f),
                   theme.accent, 11.5f, 500, 0);
      D2D1_RECT_F skipRc = D2D1::RectF(banRc.right - 56.f, banRc.top + 4.f, banRc.right - 8.f, banRc.top + 24.f);
      addHit(skipRc, "btn_skip_refine");
      d2d.fillRR(skipRc, 4.f, theme.surfaceCard);
      d2d.drawRR(skipRc, 4.f, theme.strokeSubtle, 1.f);
      d2d.drawText(L"跳过", skipRc, theme.textPrimary, 11.f, 400, 1);
      D2D1_RECT_F track = D2D1::RectF(banRc.left + 10.f, banRc.bottom - 10.f, banRc.right - 10.f, banRc.bottom - 5.f);
      d2d.fillRR(track, 2.5f, theme.strokeStrong);
      float fillW = std::max(6.f, (track.right - track.left) * pct);
      d2d.fillRR(D2D1::RectF(track.left, track.top, track.left + fillW, track.bottom), 2.5f, theme.accent);
      y += 48.f;
    } else if (state == AppState::Importing) {
      D2D1_RECT_F banRc = D2D1::RectF(pad, y - 2.f, W - pad, y + 42.f);
      d2d.fillRR(banRc, 5.f, theme.accentSoft);
      float pct = std::clamp(importProgress.load(), 0.0f, 1.0f);
      int pctInt = (int)std::lround(pct * 100.0f);
      std::wstring label = L"离线转写：" + importFileName + L" · " + std::to_wstring(pctInt) + L"%";
      d2d.drawText(label, D2D1::RectF(banRc.left + 10.f, banRc.top + 3.f, banRc.right - 66.f, banRc.top + 23.f),
                   theme.accent, 11.5f, 500, 0);
      D2D1_RECT_F cancelRc = D2D1::RectF(banRc.right - 56.f, banRc.top + 4.f, banRc.right - 8.f, banRc.top + 24.f);
      addHit(cancelRc, "btn_cancel_import");
      d2d.fillRR(cancelRc, 4.f, theme.surfaceCard);
      d2d.drawRR(cancelRc, 4.f, theme.strokeSubtle, 1.f);
      d2d.drawText(L"取消", cancelRc, theme.textPrimary, 11.f, 400, 1);
      // Progress bar
      D2D1_RECT_F track = D2D1::RectF(banRc.left + 10.f, banRc.bottom - 10.f, banRc.right - 10.f, banRc.bottom - 5.f);
      d2d.fillRR(track, 2.5f, theme.strokeStrong);
      float fillW = std::max(6.f, (track.right - track.left) * pct);
      d2d.fillRR(D2D1::RectF(track.left, track.top, track.left + fillW, track.bottom), 2.5f, theme.accent);
      y += 48.f;
    }

    d2d.drawLine(0.f, y, W, y, theme.strokeSubtle, 1.f);

    // ── Center Area: Missing Model Empty State OR Frame around Native EDIT ──
    float footerY = H - 44.f;
    float liveY = footerY - 52.f;

    if (!scanned.hasRunnableAsr()) {
      D2D1_RECT_F box = D2D1::RectF(pad + 24.f, y + 40.f, W - pad - 24.f, liveY - 24.f);
      d2d.fillRR(box, 10.f, theme.surfaceCard);
      d2d.drawRR(box, 10.f, theme.strokeStrong, 1.f);
      float cy = (box.top + box.bottom) * 0.5f;
      d2d.drawText(L"未在 models\\ 目录检测到语音识别模型",
                   D2D1::RectF(box.left + 16.f, cy - 56.f, box.right - 16.f, cy - 28.f),
                   theme.textPrimary, 14.f, 600, 1);
      d2d.drawText(L"将 .tzf、.tpar 与 silero_vad.onnx 直接拖入本窗口，即可自动导入并离线使用。",
                   D2D1::RectF(box.left + 20.f, cy - 24.f, box.right - 20.f, cy + 12.f),
                   theme.textSecondary, 12.f, 400, 1, false, false);
      float bw = 132.f;
      float cx = (box.left + box.right) * 0.5f;
      D2D1_RECT_F openBtn = D2D1::RectF(cx - bw - 6.f, cy + 22.f, cx - 6.f, cy + 52.f);
      D2D1_RECT_F docBtn = D2D1::RectF(cx + 6.f, cy + 22.f, cx + bw + 6.f, cy + 52.f);
      addHit(openBtn, "btn_open_models");
      addHit(docBtn, "btn_model_help");
      d2d.fillRR(openBtn, 6.f, isHover("btn_open_models") ? theme.accentHover : theme.accent);
      d2d.drawText(L"打开 models 目录", openBtn, theme.accentText, 12.f, 500, 1);
      d2d.fillRR(docBtn, 6.f, isHover("btn_model_help") ? theme.surfaceCardHover : theme.surfaceBase);
      d2d.drawRR(docBtn, 6.f, theme.strokeStrong, 1.f);
      d2d.drawText(L"获取模型说明", docBtn, theme.textPrimary, 12.f, 400, 1);
    } else {
      // Subtle border around EDIT region
      D2D1_RECT_F editFrame = D2D1::RectF(pad - 1.f, y + 7.f, W - pad + 1.f, liveY - 5.f);
      d2d.fillRR(editFrame, 6.f, theme.surfaceInput);
      d2d.drawRR(editFrame, 6.f, theme.strokeSubtle, 1.f);
    }

    // ── Independent Direct2D Live Partial Strip (2-line wrapped) ──────────
    d2d.fillRect(D2D1::RectF(0.f, liveY, W, footerY), theme.surfaceLive);
    d2d.drawLine(0.f, liveY, W, liveY, theme.strokeSubtle, 1.f);
    D2D1_RECT_F badgeRc = D2D1::RectF(pad, liveY + 15.f, pad + 38.f, liveY + 37.f);
    d2d.fillRR(badgeRc, 4.f, theme.surfaceCardActive);
    const wchar_t *badgeTxt = (state == AppState::Recording) ? L"实时"
                            : (state == AppState::Paused ? L"暂停"
                            : (state == AppState::Refining ? L"精修"
                            : (state == AppState::Importing ? L"离线" : L"就绪")));
    d2d.drawText(badgeTxt, badgeRc, state == AppState::Paused ? ui::rgba(245, 158, 11, 1.0f) : theme.textSecondary, 11.f, 500, 1);

    std::wstring partialW;
    {
      std::lock_guard<std::mutex> lk(dataMtx);
      partialW = utf8ToWide(livePartialUtf8);
    }
    if (partialW.empty()) {
      if (state == AppState::Recording) partialW = L"正在聆听，实时识别文字将低延迟显示于此…";
      else if (state == AppState::Paused) partialW = L"录制已暂停，点击「继续」无缝续录，或点击「停止」精修保存。";
      else if (state == AppState::Done) partialW = L"转写已完成，可直接编辑、复制或一键保存为 .md。";
      else partialW = L"按快捷键开始内录，或直接拖入 .mp3 / .m4a / .wav / .mp4 文件转写…";
    }
    d2d.drawText(partialW, D2D1::RectF(badgeRc.right + 10.f, liveY + 4.f, W - pad, footerY - 4.f),
                 theme.textSecondary, 12.f, 400, 0, false, false);

    // ── Footer Action Bar (44 px) ─────────────────────────────────────────
    d2d.fillRect(D2D1::RectF(0.f, footerY, W, H), theme.surfaceBase);
    d2d.drawLine(0.f, footerY, W, footerY, theme.strokeSubtle, 1.f);

    D2D1_RECT_F impRc = D2D1::RectF(pad, footerY + 8.f, pad + 90.f, footerY + 36.f);
    bool impEnabled = scanned.hasRunnableAsr() && !isLiveSession &&
                      state != AppState::Refining && state != AppState::Importing;
    addHit(impRc, "btn_import", impEnabled);
    d2d.fillRR(impRc, 5.f, isHover("btn_import") && impEnabled ? theme.surfaceCardHover : theme.surfaceCard);
    d2d.drawRR(impRc, 5.f, theme.strokeSubtle, 1.f);
    d2d.drawIcon("arrow_upload", impRc.left + 16.f, (impRc.top + impRc.bottom) * 0.5f, 14.f,
                 impEnabled ? theme.textPrimary : theme.textDisabled);
    d2d.drawText(L"导入音频", D2D1::RectF(impRc.left + 26.f, impRc.top, impRc.right - 6.f, impRc.bottom),
                 impEnabled ? theme.textPrimary : theme.textDisabled, 11.5f, 400, 1);

    D2D1_RECT_F saveRc = D2D1::RectF(W - pad - 88.f, footerY + 8.f, W - pad, footerY + 36.f);
    D2D1_RECT_F copyRc = D2D1::RectF(saveRc.left - 8.f - 86.f, footerY + 8.f, saveRc.left - 8.f, footerY + 36.f);
    addHit(copyRc, "btn_copy");
    addHit(saveRc, "btn_save");
    d2d.fillRR(copyRc, 5.f, isHover("btn_copy") ? theme.surfaceCardHover : theme.surfaceCard);
    d2d.drawRR(copyRc, 5.f, theme.strokeSubtle, 1.f);
    d2d.drawIcon("copy", copyRc.left + 15.f, (copyRc.top + copyRc.bottom) * 0.5f, 13.5f, theme.textPrimary);
    d2d.drawText(L"复制全文", D2D1::RectF(copyRc.left + 24.f, copyRc.top, copyRc.right - 6.f, copyRc.bottom), theme.textPrimary, 11.5f, 400, 1);

    d2d.fillRR(saveRc, 5.f, isHover("btn_save") ? theme.accentHover : theme.accent);
    d2d.drawIcon("save", saveRc.left + 15.f, (saveRc.top + saveRc.bottom) * 0.5f, 13.5f, theme.accentText);
    d2d.drawText(L"保存 .md", D2D1::RectF(saveRc.left + 24.f, saveRc.top, saveRc.right - 6.f, saveRc.bottom), theme.accentText, 11.5f, 500, 1);

    std::wstring footStatus = scanned.hasRunnableAsr() ? L"离线就绪" : L"等待导入模型";
    if (state == AppState::Recording) {
      footStatus = std::to_wstring(capture.activeSampleRate() / 1000) + L"kHz → 16kHz";
    } else if (state == AppState::Paused) {
      footStatus = L"已暂停 · 点击继续";
    }
    d2d.drawText(footStatus, D2D1::RectF(impRc.right + 10.f, footerY, copyRc.left - 8.f, H),
                 theme.textSecondary, 11.5f, 400, 0);

    // ── Settings Drawer Overlay ───────────────────────────────────────────
    if (settingsOpen) {
      hits.clear(); // Modal drawer captures all hits
      d2d.fillRect(D2D1::RectF(0.f, 0.f, W, H), D2D1::ColorF(0, 0, 0, 0.28f));
      float dw = std::min(310.f, W - 40.f);
      float dx = W - dw;
      addHit(D2D1::RectF(0.f, 0.f, dx, H), "drawer_backdrop");
      d2d.fillRect(D2D1::RectF(dx, 0.f, W, H), theme.surfaceBase);
      d2d.drawLine(dx, 0.f, dx, H, theme.strokeStrong, 1.f);

      float sx = dx + 16.f;
      float cw = dw - 32.f;
      float sy = 14.f;

      d2d.drawText(L"设置", D2D1::RectF(sx, sy, sx + 120.f, sy + 28.f), theme.textPrimary, 14.5f, 600);
      D2D1_RECT_F closeRc = D2D1::RectF(W - 44.f, sy, W - 16.f, sy + 28.f);
      addHit(closeRc, "btn_close_settings");
      if (isHover("btn_close_settings")) d2d.fillRR(closeRc, 5.f, theme.surfaceCardHover);
      d2d.drawIcon("dismiss", (closeRc.left + closeRc.right) * 0.5f, (closeRc.top + closeRc.bottom) * 0.5f, 14.f, theme.textSecondary);
      sy += 34.f;
      d2d.drawLine(sx, sy, sx + cw, sy, theme.strokeSubtle, 1.f);
      sy += 12.f;

      // 1) Theme selector
      d2d.drawText(L"界面外观", D2D1::RectF(sx, sy, sx + cw, sy + 18.f), theme.textSecondary, 11.5f, 500);
      sy += 22.f;
      D2D1_RECT_F thBox = D2D1::RectF(sx, sy, sx + cw, sy + 30.f);
      d2d.fillRR(thBox, 6.f, theme.surfaceCardActive);
      d2d.drawRR(thBox, 6.f, theme.strokeSubtle, 1.f);
      const wchar_t *thLabels[3] = {L"跟随系统", L"浅色", L"深色"};
      const char *thIds[3] = {"theme_system", "theme_light", "theme_dark"};
      const char *thVals[3] = {"system", "light", "dark"};
      float tw = (cw - 4.f) / 3.f;
      for (int i = 0; i < 3; ++i) {
        D2D1_RECT_F r = D2D1::RectF(thBox.left + 2.f + i * tw, thBox.top + 2.f,
                                    thBox.left + 2.f + (i + 1) * tw, thBox.bottom - 2.f);
        bool active = (cfg.theme == thVals[i]);
        addHit(r, thIds[i]);
        if (active) {
          d2d.fillRR(r, 4.5f, theme.surfaceCard);
          d2d.drawRR(r, 4.5f, theme.strokeSubtle, 1.f);
        }
        d2d.drawText(thLabels[i], r, active ? theme.textPrimary : theme.textSecondary, 11.5f, active ? 600 : 400, 1);
      }
      sy += 42.f;

      // 2) Global Hotkey
      d2d.drawText(L"全局开始 / 停止快捷键", D2D1::RectF(sx, sy, sx + cw, sy + 18.f), theme.textSecondary, 11.5f, 500);
      sy += 22.f;
      D2D1_RECT_F hkRc = D2D1::RectF(sx, sy, sx + cw, sy + 32.f);
      addHit(hkRc, "set_hotkey");
      d2d.fillRR(hkRc, 6.f, theme.surfaceInput);
      d2d.drawRR(hkRc, 6.f, capturingHotkey ? theme.accent : theme.strokeSubtle, 1.f);
      d2d.drawText(capturingHotkey ? L"请按下组合键（如 Ctrl+Alt+R）…" : formatHotkey(cfg.hotkeyMod, cfg.hotkeyVk),
                   D2D1::RectF(hkRc.left + 10.f, hkRc.top, hkRc.right - 64.f, hkRc.bottom),
                   capturingHotkey ? theme.accent : theme.textPrimary, 12.f, 400, 0, !capturingHotkey);
      if (!capturingHotkey) {
        d2d.drawText(L"点击重录", D2D1::RectF(hkRc.right - 64.f, hkRc.top, hkRc.right - 10.f, hkRc.bottom),
                     theme.textDisabled, 11.f, 400, 2);
      }
      sy += 44.f;

      // 3) Save directory
      d2d.drawText(L"保存目录", D2D1::RectF(sx, sy, sx + cw, sy + 18.f), theme.textSecondary, 11.5f, 500);
      sy += 22.f;
      D2D1_RECT_F dirRc = D2D1::RectF(sx, sy, sx + cw - 58.f, sy + 32.f);
      D2D1_RECT_F chgRc = D2D1::RectF(dirRc.right + 6.f, sy, sx + cw, sy + 32.f);
      addHit(chgRc, "set_savedir");
      d2d.fillRR(dirRc, 6.f, theme.surfaceInput);
      d2d.drawRR(dirRc, 6.f, theme.strokeSubtle, 1.f);
      std::wstring showDir = cfg.saveDir.empty() ? L".\\recordings\\" : utf8ToWide(cfg.saveDir);
      d2d.drawText(showDir, D2D1::RectF(dirRc.left + 10.f, dirRc.top, dirRc.right - 8.f, dirRc.bottom),
                   theme.textPrimary, 11.5f, 400, 0);
      d2d.fillRR(chgRc, 6.f, isHover("set_savedir") ? theme.surfaceCardHover : theme.surfaceCard);
      d2d.drawRR(chgRc, 6.f, theme.strokeSubtle, 1.f);
      d2d.drawText(L"更改", chgRc, theme.textPrimary, 11.5f, 400, 1);
      sy += 46.f;

      // 4) Model Management (unified Fluent card spacing & breathable row heights)
      std::wstring modelSecTitle = isModelLocked ? L"模型管理（录制/转写中已锁定）" : L"模型管理（models\\）";
      d2d.drawText(modelSecTitle, D2D1::RectF(sx, sy, sx + cw, sy + 18.f),
                   isModelLocked ? theme.textDisabled : theme.textSecondary, 11.5f, 500);
      sy += 24.f;

      size_t shownAsr = std::min<size_t>(3, scanned.asrModels.size());
      float asrCardH = 34.f + std::max<size_t>(1, shownAsr) * 30.f + 6.f;
      D2D1_RECT_F asrCard = D2D1::RectF(sx, sy, sx + cw, sy + asrCardH);
      d2d.fillRR(asrCard, 6.f, theme.surfaceCard);
      d2d.drawRR(asrCard, 6.f, theme.strokeSubtle, 1.f);
      d2d.drawText(L"语音识别模型", D2D1::RectF(sx + 12.f, sy + 5.f, sx + cw - 76.f, sy + 28.f), theme.textSecondary, 11.f, 500);
      std::wstring asrStatus = scanned.hasRunnableAsr() ? L"已就绪"
                             : (!scanned.asrModels.empty() ? L"缺 VAD" : L"未放置");
      d2d.drawText(asrStatus, D2D1::RectF(sx + cw - 72.f, sy + 5.f, sx + cw - 12.f, sy + 28.f),
                   scanned.hasRunnableAsr() ? (isModelLocked ? theme.textDisabled : theme.accent) : theme.textDisabled,
                   11.f, 500, 2);
      d2d.drawLine(sx + 10.f, sy + 30.f, sx + cw - 10.f, sy + 30.f, theme.strokeSubtle, 1.f);

      float my = sy + 34.f;
      if (scanned.asrModels.empty()) {
        d2d.drawText(L"未检测到 .tzf 模型", D2D1::RectF(sx + 12.f, my, sx + cw - 12.f, my + 28.f), theme.textSecondary, 12.f);
      } else {
        for (size_t i = 0; i < shownAsr; ++i) {
          const auto &m = scanned.asrModels[i];
          bool isCur = (m.langCode == cfg.lang);
          std::string rowId = "sel_asr_" + std::to_string(i);
          D2D1_RECT_F rowRc = D2D1::RectF(sx + 6.f, my, sx + cw - 6.f, my + 28.f);
          addHit(rowRc, rowId, !isModelLocked);
          if (!isModelLocked && isHover(rowId)) d2d.fillRR(rowRc, 4.f, theme.surfaceCardHover);
          std::wstring rowLabel = (isCur ? L"● " : L"○ ") + m.displayName;
          d2d.drawText(rowLabel, D2D1::RectF(sx + 12.f, my, sx + cw - 72.f, my + 28.f),
                       isModelLocked ? theme.textDisabled : (isCur ? theme.accent : theme.textPrimary),
                       12.f, isCur ? 600 : 400);
          std::wstring rightTag;
          if (isCur) {
            rightTag = L"已启用";
          } else {
            wchar_t szBuf[32];
            swprintf(szBuf, 32, L"%.1f MiB", (double)m.sizeBytes / (1024.0 * 1024.0));
            rightTag = szBuf;
          }
          d2d.drawText(rightTag, D2D1::RectF(sx + cw - 72.f, my, sx + cw - 12.f, my + 28.f),
                       isModelLocked ? theme.textDisabled : (isCur ? theme.accent : theme.textSecondary),
                       11.f, isCur ? 500 : 400, 2, !isCur);
          my += 30.f;
        }
      }
      sy += asrCardH + 10.f;

      // Voiceprint Model Card (matching header + divider + 32px content row)
      float vpCardH = 70.f;
      D2D1_RECT_F vpCard = D2D1::RectF(sx, sy, sx + cw, sy + vpCardH);
      d2d.fillRR(vpCard, 6.f, theme.surfaceCard);
      d2d.drawRR(vpCard, 6.f, theme.strokeSubtle, 1.f);
      d2d.drawText(L"声纹识别模型", D2D1::RectF(sx + 12.f, sy + 5.f, sx + cw - 76.f, sy + 28.f), theme.textSecondary, 11.f, 500);
      bool hasVp = !scanned.voiceprintModels.empty();
      bool vpReady = hasVp && scanned.voiceprintModels.front().runtimeReady;
      std::wstring vpStatus = vpReady ? L"已就绪" : (hasVp ? L"缺 ORT" : L"未放置");
      d2d.drawText(vpStatus, D2D1::RectF(sx + cw - 72.f, sy + 5.f, sx + cw - 12.f, sy + 28.f),
                   vpReady ? (isModelLocked ? theme.textDisabled : theme.accent) : theme.textDisabled, 11.f, 500, 2);
      d2d.drawLine(sx + 10.f, sy + 30.f, sx + cw - 10.f, sy + 30.f, theme.strokeSubtle, 1.f);

      std::wstring vpName = hasVp ? scanned.voiceprintModels.front().displayName : L"放入声纹 .onnx 后自动识别";
      d2d.drawText(vpName, D2D1::RectF(sx + 12.f, sy + 34.f, sx + cw - 76.f, sy + 64.f),
                   isModelLocked ? theme.textDisabled : (hasVp ? theme.textPrimary : theme.textSecondary), 12.f);
      if (vpReady) {
        D2D1_RECT_F vpTog = D2D1::RectF(sx + cw - 68.f, sy + 37.f, sx + cw - 10.f, sy + 61.f);
        addHit(vpTog, "btn_toggle_vp", !isModelLocked);
        d2d.fillRR(vpTog, 4.f, (!isModelLocked && isHover("btn_toggle_vp")) ? theme.surfaceCardHover : theme.surfaceBase);
        d2d.drawRR(vpTog, 4.f, (!isModelLocked && cfg.voiceprintEnabled) ? theme.accent : theme.strokeSubtle, 1.f);
        d2d.drawText(cfg.voiceprintEnabled ? L"☑ 启用" : L"☐ 启用", vpTog,
                     isModelLocked ? theme.textDisabled : (cfg.voiceprintEnabled ? theme.accent : theme.textSecondary),
                     11.f, 500, 1);
      }
      sy += vpCardH + 10.f;

      // Refresh + Open models folder buttons (with Fluent vector icons)
      float bw2 = (cw - 8.f) * 0.5f;
      D2D1_RECT_F refRc = D2D1::RectF(sx, sy, sx + bw2, sy + 32.f);
      D2D1_RECT_F opnRc = D2D1::RectF(sx + bw2 + 8.f, sy, sx + cw, sy + 32.f);
      addHit(refRc, "btn_refresh_models", !isModelLocked);
      addHit(opnRc, "btn_open_models");
      d2d.fillRR(refRc, 5.f, (!isModelLocked && isHover("btn_refresh_models")) ? theme.surfaceCardHover : theme.surfaceCard);
      d2d.drawRR(refRc, 5.f, theme.strokeSubtle, 1.f);
      d2d.drawIcon("arrow_sync", refRc.left + 26.f, (refRc.top + refRc.bottom) * 0.5f, 14.f,
                   isModelLocked ? theme.textDisabled : theme.textPrimary);
      d2d.drawText(L"刷新列表", D2D1::RectF(refRc.left + 38.f, refRc.top, refRc.right - 8.f, refRc.bottom),
                   isModelLocked ? theme.textDisabled : theme.textPrimary, 12.f, 400, 0);
      d2d.fillRR(opnRc, 5.f, isHover("btn_open_models") ? theme.surfaceCardHover : theme.surfaceCard);
      d2d.drawRR(opnRc, 5.f, theme.strokeSubtle, 1.f);
      d2d.drawIcon("folder", opnRc.left + 26.f, (opnRc.top + opnRc.bottom) * 0.5f, 14.f, theme.textPrimary);
      d2d.drawText(L"打开目录", D2D1::RectF(opnRc.left + 38.f, opnRc.top, opnRc.right - 8.f, opnRc.bottom),
                   theme.textPrimary, 12.f, 400, 0);

      // 5) GestureDuo / SnapKit unified 40px Developer Card at bottom of drawer
      float devY = H - 72.f;
      D2D1_RECT_F aboutRc = D2D1::RectF(sx, devY, sx + cw, devY + 40.f);
      d2d.fillRR(aboutRc, 6.f, theme.surfaceCard);
      d2d.drawRR(aboutRc, 6.f, theme.strokeSubtle, 1.f);
      float divX = sx + cw - 40.f;
      D2D1_RECT_F authorRc = D2D1::RectF(sx, devY, divX, devY + 40.f);
      D2D1_RECT_F ghRc = D2D1::RectF(divX, devY, sx + cw, devY + 40.f);
      addHit(authorRc, "set_author");
      addHit(ghRc, "set_github");
      if (isHover("set_author")) d2d.fillRR(D2D1::RectF(sx + 1.f, devY + 1.f, divX - 1.f, devY + 39.f), 5.f, theme.surfaceCardHover);
      if (isHover("set_github")) d2d.fillRR(D2D1::RectF(divX + 1.f, devY + 1.f, sx + cw - 1.f, devY + 39.f), 5.f, theme.surfaceCardHover);
      d2d.drawText(L"开发者：圣婴  |  微信：say007go",
                   D2D1::RectF(sx + 10.f, devY, divX - 6.f, devY + 40.f),
                   isHover("set_author") ? theme.textPrimary : theme.textSecondary, 11.2f, 400, 0);
      d2d.drawLine(divX, devY + 8.f, divX, devY + 32.f, theme.strokeSubtle, 1.f);
      d2d.drawGitHub(divX + 20.f, devY + 20.f, 16.f, isHover("set_github") ? theme.accent : theme.textPrimary);

      d2d.drawText(L"Sonance v1.0 · 零联网离线", D2D1::RectF(sx, H - 24.f, sx + cw * 0.6f, H - 8.f), theme.textDisabled, 10.5f);
      d2d.drawText(L"tinyasr · Apache 2.0", D2D1::RectF(sx + cw * 0.5f, H - 24.f, sx + cw, H - 8.f), theme.textDisabled, 10.5f, 400, 2);
    }

    // ── Toast Banner ──────────────────────────────────────────────────────
    std::wstring toastW;
    bool showT = false;
    {
      std::lock_guard<std::mutex> lk(dataMtx);
      toastW = toastText;
      showT = toastVisible;
    }
    if (showT && !toastW.empty()) {
      float tw = std::min(W - 40.f, std::max(180.f, (float)toastW.size() * 12.f + 36.f));
      D2D1_RECT_F tr = D2D1::RectF((W - tw) * 0.5f, H - 86.f, (W + tw) * 0.5f, H - 54.f);
      d2d.fillRR(tr, 8.f, theme.surfaceToast);
      d2d.drawRR(tr, 8.f, theme.strokeStrong, 1.f);
      d2d.drawText(toastW, tr, theme.textPrimary, 12.f, 400, 1);
    }

    HRESULT hr = d2d.rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) d2d.discardTarget();
  }

  std::string hitTest(float x, float y) const {
    for (auto it = hits.rbegin(); it != hits.rend(); ++it) {
      if (!it->enabled) continue;
      if (x >= it->rc.left && x <= it->rc.right && y >= it->rc.top && y <= it->rc.bottom) {
        return it->id;
      }
    }
    return {};
  }

  void handleClick(const std::string &id) {
    if (id.empty()) return;
    if (id == "btn_record") {
      if (state == AppState::Recording || state == AppState::Paused) stopRecording();
      else startRecording();
    } else if (id == "btn_pause") {
      togglePauseRecording();
    } else if (id == "btn_settings") {
      settingsOpen = true;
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
      cfg.save(configPath);
      updateLayout();
      InvalidateRect(hwnd, nullptr, FALSE);
    } else if (id == "btn_denoise") {
      cfg.micDenoise = !cfg.micDenoise;
      capture.setMicDenoise(cfg.micDenoise);
      cfg.save(configPath);
      InvalidateRect(hwnd, nullptr, FALSE);
    } else if (id == "btn_lang") {
      if (scanned.asrModels.size() > 1) {
        size_t idx = 0;
        for (size_t i = 0; i < scanned.asrModels.size(); ++i) {
          if (scanned.asrModels[i].langCode == cfg.lang) { idx = i; break; }
        }
        cfg.lang = scanned.asrModels[(idx + 1) % scanned.asrModels.size()].langCode;
        cfg.save(configPath);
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
      showToast(L"已跳过全上下文精修，保留实时稿");
    } else if (id == "btn_copy") {
      copyTranscript();
    } else if (id == "btn_save") {
      saveTranscriptMd();
    } else if (id == "btn_open_models") {
      ensureDirW(modelsDir);
      ShellExecuteW(hwnd, L"open", modelsDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (id == "btn_model_help") {
      ShellExecuteW(hwnd, L"open", L"https://huggingface.co/TelegramMessenger/TinyASR/tree/main/models", nullptr, nullptr, SW_SHOWNORMAL);
    } else if (id.rfind("sel_asr_", 0) == 0) {
      size_t idx = (size_t)std::strtoul(id.c_str() + 8, nullptr, 10);
      if (idx < scanned.asrModels.size() && cfg.lang != scanned.asrModels[idx].langCode) {
        cfg.lang = scanned.asrModels[idx].langCode;
        cfg.save(configPath);
        showToast(L"已切换语音模型：" + scanned.asrModels[idx].displayName);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
    } else if (id == "btn_toggle_vp") {
      cfg.voiceprintEnabled = !cfg.voiceprintEnabled;
      cfg.save(configPath);
      showToast(cfg.voiceprintEnabled ? L"已启用声纹识别（停录/导入后自动区分说话人）" : L"已关闭声纹识别");
      InvalidateRect(hwnd, nullptr, FALSE);
    } else if (id == "btn_refresh_models") {
      rescanModels();
      showToast(L"已刷新模型列表");
    } else if (id == "theme_system" || id == "theme_light" || id == "theme_dark") {
      cfg.theme = (id == "theme_system") ? "system" : (id == "theme_light" ? "light" : "dark");
      cfg.save(configPath);
      applyTheme();
    } else if (id == "set_hotkey") {
      capturingHotkey = true;
      InvalidateRect(hwnd, nullptr, FALSE);
    } else if (id == "set_savedir") {
      pickSaveDirDialog();
    } else if (id == "set_author") {
      copyWechat();
    } else if (id == "set_github") {
      ShellExecuteW(hwnd, L"open", L"https://github.com/say007go/Sonance", nullptr, nullptr, SW_SHOWNORMAL);
    }
  }
};

App *gApp = nullptr;

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (!gApp) return DefWindowProcW(hwnd, msg, wp, lp);

  switch (msg) {
    case WM_CREATE: {
      gApp->hwnd = hwnd;
      UINT dpi = GetDpiForWindow(hwnd);
      gApp->dpiScale = (dpi > 0) ? ((float)dpi / 96.f) : 1.0f;
      gApp->editHwnd = CreateWindowExW(
          0, L"EDIT", L"",
          WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
          0, 0, 100, 100, hwnd, (HMENU)1001, GetModuleHandleW(nullptr), nullptr);
      SendMessageW(gApp->editHwnd, EM_SETLIMITTEXT, 0, 0); // Remove 32 KB Win32 limit
      gApp->rebuildEditFont();
      gApp->applyTheme();
      gApp->registerGlobalHotkey();
      DragAcceptFiles(hwnd, TRUE);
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
      if (gApp->cfg.theme == "system") gApp->applyTheme();
      return 0;
    }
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
    case WM_KEYDOWN: {
      if (gApp->capturingHotkey) {
        UINT vk = (UINT)wp;
        if (vk == VK_ESCAPE) {
          gApp->capturingHotkey = false;
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        if (vk != VK_CONTROL && vk != VK_SHIFT && vk != VK_MENU && vk != VK_LWIN && vk != VK_RWIN) {
          uint32_t mod = 0;
          if (GetKeyState(VK_CONTROL) & 0x8000) mod |= MOD_CONTROL;
          if (GetKeyState(VK_MENU) & 0x8000) mod |= MOD_ALT;
          if (GetKeyState(VK_SHIFT) & 0x8000) mod |= MOD_SHIFT;
          if (mod != 0) {
            gApp->cfg.hotkeyMod = mod;
            gApp->cfg.hotkeyVk = vk;
            gApp->cfg.save(gApp->configPath);
            gApp->capturingHotkey = false;
            gApp->registerGlobalHotkey();
            gApp->showToast(L"已更新快捷键：" + formatHotkey(mod, vk));
            InvalidateRect(hwnd, nullptr, FALSE);
          }
        }
        return 0;
      }
      break;
    }
    case WM_HOTKEY: {
      if ((int)wp == HOTKEY_ID) {
        if (gApp->state == AppState::Recording || gApp->state == AppState::Paused) gApp->stopRecording();
        else if (gApp->state == AppState::Idle || gApp->state == AppState::Done) gApp->startRecording();
      }
      return 0;
    }
    case WM_DROPFILES: {
      gApp->handleDropFiles((HDROP)wp);
      return 0;
    }
    case WM_TIMER: {
      if (wp == TIMER_UI_TICK) {
        InvalidateRect(hwnd, nullptr, FALSE);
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
      if (wp == 1) gApp->syncEditTextFromWords(true);
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_APP_FINISH_DONE: {
      gApp->state = AppState::Done;
      gApp->syncEditTextFromWords(true);
      gApp->updateLayout();
      gApp->showToast(wp == 1 ? L"全上下文高精度精修完成，可点击「保存 .md」" : L"已保留实时转写稿");
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_APP_IMPORT_PROGRESS: {
      gApp->syncEditTextFromWords(true);
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_APP_IMPORT_DONE: {
      if (gApp->importThread.joinable()) gApp->importThread.join();
      if (wp == 1) {
        gApp->state = AppState::Done;
        gApp->syncEditTextFromWords(true);
        gApp->showToast(L"离线文件转写完成");
      } else {
        gApp->state = AppState::Idle;
      }
      gApp->updateLayout();
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_APP_TOAST: {
      auto *p = reinterpret_cast<std::wstring *>(lp);
      if (p) { gApp->showToast(*p); delete p; }
      return 0;
    }
    case WM_APP_ERROR: {
      auto *p = reinterpret_cast<std::wstring *>(lp);
      if (p) { gApp->showToast(L"错误：" + *p); delete p; }
      return 0;
    }
    case WM_DESTROY: {
      UnregisterHotKey(hwnd, HOTKEY_ID);
      gApp->importCancel.store(true);
      gApp->refineCancel.store(true);
      gApp->capture.stop();
      gApp->asrRunning.store(false);
      gApp->pcmCv.notify_all();
      if (gApp->asrThread.joinable()) gApp->asrThread.join();
      if (gApp->importThread.joinable()) gApp->importThread.join();
      gApp->wavWriter.close();
      gApp->vpEngine.unload();
      gApp->engine.unload();
      gApp->d2d.shutdown();
      if (gApp->editFont) DeleteObject(gApp->editFont);
      if (gApp->editBgBrush) DeleteObject(gApp->editBgBrush);
      PostQuitMessage(0);
      return 0;
    }
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

// ── Automated Self-Test (--test) ────────────────────────────────────────────
int runSelfTests(const std::wstring &exeDir, const std::wstring &testModelsDir) {
  auto emit = [](const char *s) { std::printf("%s\n", s); std::fflush(stdout); };
  int fails = 0;

  // 1. tinyasr library version
  uint32_t ver = TinyAsrEngine::libraryVersion();
  if (ver >= 10) emit("[PASS] tinyasr_version >= 10");
  else { emit("[FAIL] tinyasr_version"); ++fails; }

  // 2. JSON parser + Unicode escape
  Json j;
  if (parseJson(R"([{"type":"commit","words":[{"text":"\u4f60\u597d","start":1.25,"end":1.8}]}])", j) &&
      j.type == Json::Array && j.arr.size() == 1 && j.arr[0].getStr("type") == "commit") {
    emit("[PASS] JSON parser + Unicode escape");
  } else { emit("[FAIL] JSON parser"); ++fails; }

  // 3. Timestamp & Markdown formatting
  std::vector<TimedWord> tw = {{"你好，", 3.2, 3.8, false}, {"世界。", 3.8, 4.4, false}};
  std::string md = wordsToMarkdown(tw);
  if (md.find("[00:00:03]") != std::string::npos && md.find("你好") != std::string::npos) {
    emit("[PASS] Markdown timestamp formatting");
  } else { emit("[FAIL] Markdown formatting"); ++fails; }

  // 4. Streaming WAV writer + atomic config roundtrip
  std::wstring tmpWav = exeDir + L"\\sonance_selftest.wav";
  {
    WavWriter w;
    std::vector<float> tone(16000, 0.0f);
    for (size_t i = 0; i < tone.size(); ++i) tone[i] = 0.25f * std::sin(2.f * 3.1415926f * 440.f * (float)i / 16000.f);
    if (w.open(tmpWav, 16000)) {
      w.writeFloat(tone.data(), tone.size());
      w.close();
    }
  }
  uint64_t wavSz = getFileSizeW(tmpWav);
  DeleteFileW(tmpWav.c_str());
  if (wavSz == 44 + 16000 * 2) emit("[PASS] WavWriter 16kHz PCM header + size");
  else { emit("[FAIL] WavWriter size mismatch"); ++fails; }

  // 5. Optional real model load test if models dir provided
  if (!testModelsDir.empty() && dirExistsW(testModelsDir)) {
    ScannedModels sm = scanModelsDir(testModelsDir);
    if (sm.hasRunnableAsr()) {
      TinyAsrEngine eng;
      std::string err;
      if (eng.load(sm.asrModels.front().filePath, sm.vadPath, sm.paraPath, 4, err)) {
        emit("[PASS] Real tinyasr Chinese model + Silero VAD + tinypar loaded");
        if (eng.startSession("zh", err)) {
          std::vector<float> silence(16000, 0.0f);
          StreamCallbacks cb{};
          eng.pushSessionPcm(silence.data(), silence.size(), cb);
          eng.finishSession(cb);
          emit("[PASS] Real tinyasr streaming session push + finish");
        } else { emit("[FAIL] startSession"); ++fails; }
      } else {
        std::printf("[FAIL] load model: %s\n", err.c_str());
        ++fails;
      }
    }
  }

  return fails == 0 ? 0 : 1;
}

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
        if (sp != std::wstring::npos) testModels = testModels.substr(0, sp);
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

  App app;
  gApp = &app;
  app.exeDir = getExeDir();
  app.configPath = app.exeDir + L"\\config.json";
  app.modelsDir = app.exeDir + L"\\models";
  app.cfg = AppConfig::load(app.configPath);
  app.scanned = scanModelsDir(app.modelsDir);

  if (!app.d2d.init()) {
    MessageBoxW(nullptr, L"无法初始化 Direct2D / DirectWrite 渲染引擎。", L"声映 Sonance", MB_ICONERROR);
    return 1;
  }

  app.appIcon = LoadIconW(hInst, MAKEINTRESOURCEW(101));

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = WndProc;
  wc.hInstance = hInst;
  int smIconPx = GetSystemMetrics(SM_CXSMICON);
  if (smIconPx < 20) smIconPx = 20;
  wc.hIcon = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(101), IMAGE_ICON, 48, 48, LR_DEFAULTCOLOR);
  wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(101), IMAGE_ICON, smIconPx, smIconPx, LR_DEFAULTCOLOR);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.lpszClassName = L"SonanceMainWindow";
  RegisterClassExW(&wc);

  HDC screenDc = GetDC(nullptr);
  float initScale = screenDc ? (float)GetDeviceCaps(screenDc, LOGPIXELSX) / 96.f : 1.0f;
  if (screenDc) ReleaseDC(nullptr, screenDc);

  int winW = (int)std::lround(560.f * initScale);
  int winH = (int)std::lround(620.f * initScale);
  int sx = (GetSystemMetrics(SM_CXSCREEN) - winW) / 2;
  int sy = (GetSystemMetrics(SM_CYSCREEN) - winH) / 2;

  HWND hwnd = CreateWindowExW(
      0, L"SonanceMainWindow", L"声映 Sonance",
      WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, sx, sy, winW, winH,
      nullptr, nullptr, hInst, nullptr);

  if (!hwnd) return 1;
  ShowWindow(hwnd, isSmoke ? SW_SHOWNOACTIVATE : nCmdShow);
  UpdateWindow(hwnd);

  if (isSmoke) {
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

  if (hMutex) CloseHandle(hMutex);
  return 0;
}
