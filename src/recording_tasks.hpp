#pragma once
// App implementation. Included after the class definition.
// ── Recording Control ───────────────────────────────────────────────────
inline void App::startRecording() {
  if (checkingModel || prompting || closePending || preparing)
    return;
  if (state == AppState::Recording || state == AppState::Paused || state == AppState::Refining ||
      state == AppState::Importing)
    return;
  if (!scanned.hasRunnableAsr()) {
    showToast(L"请先将 .tzf 与 silero_vad.onnx 放入 models\\ 目录");
    return;
  }

  if (!confirmChange())
    return;
  trackFolder(cfg.resolvedSaveDir(exeDir));
  abortPrepare = false;
  preparing = true;
  SetTimer(hwnd, 4, 15000, nullptr);
  updateLayout();
  showToast(L"正在准备录音…");
  launch(
      prepareThread,
      [this] {
        prepareError.clear();
        bool ok = ensureModelLoaded(prepareError) && !abortPrepare && engine.startSession(cfg.lang, prepareError) &&
                  beginCapture(prepareError);
        if (ok && abortPrepare) {
          cancelPreparedFiles();
          ok = false;
        }
        PostMessageW(hwnd, WM_APP_PREPARED, ok, 0);
      },
      [this] {
        cancelPreparedFiles();
        if (prepareError.empty())
          prepareError = "初始化发生异常";
        PostMessageW(hwnd, WM_APP_PREPARED, 0, 0);
      });
}

inline bool App::beginCapture(std::string &err) {
  std::wstring saveDir = cfg.resolvedSaveDir(exeDir);
  ensureDirW(saveDir);
  ULARGE_INTEGER free{};
  auto nextStem = availableStem(saveDir + L"\\" + makeTimestampSlug());
  auto nextWav = nextStem + L".wav";
  liveOverrun = false;
  diskError = false;
  if ((GetDiskFreeSpaceExW(saveDir.c_str(), &free, nullptr, nullptr) && free.QuadPart < 1048576) ||
      !wavWriter.open(nextWav, 16000)) {
    err = "无法创建录音文件，请检查目录权限及剩余空间";
    engine.endSession();
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(dataMtx);
    ++wordRevision;
    committedWords.clear();
    liveOpenWords.clear();
    livePartialUtf8.clear();
  }
  // Reset the queue before device startup. The UI starts the consumer once preparation succeeds.
  {
    std::lock_guard<std::mutex> lk(pcmMtx);
    while (!pcmQueue.empty())
      pcmQueue.pop();
  }
  framesWritten = 0;
  resetStream = false;
  missedLive = false;
  liveFailed = false;

  // Start WASAPI capture
  bool ok = capture.start(
      cfg.source, cfg.micDenoise,
      [this](const float *pcm, size_t n) {
        if (abortPrepare)
          return;
        if (!diskError && !wavWriter.writeFloat(pcm, n) && !diskError.exchange(true))
          PostMessageW(hwnd, WM_APP_DISK_ERROR, 0, 0);
        if (n == 320)
          enqueueFrame(pcm);
      },
      [this](const std::wstring &ev) { postToast(ev); }, err, abortPrepare);

  if (!ok) {
    wavWriter.close();
    DeleteFileW(nextWav.c_str());
    engine.endSession();
    return false;
  }
  preparingStem = nextStem;
  return true;
}

inline void App::enqueueFrame(const float *pcm) {
  {
    std::lock_guard<std::mutex> lock(pcmMtx);
    if (liveFailed)
      return;
    if (pcmQueue.size() >= 1500) {
      while (pcmQueue.size() > 50)
        pcmQueue.pop();
      resetStream = true;
      missedLive = true;
      liveOverrun = true;
    }
    ++framesWritten;
    pcmQueue.emplace();
    std::copy_n(pcm, 320, pcmQueue.back().begin());
  }
  pcmCv.notify_one();
}

inline void App::togglePauseRecording() {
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

inline void App::stopRecording() {
  if (state != AppState::Recording && state != AppState::Paused)
    return;
  state = AppState::Refining;
  SetTimer(hwnd, 5, 250, nullptr);
  refineProgress.store(0.0f);
  refineCancel.store(false);
  KillTimer(hwnd, TIMER_UI_TICK);
  updateLayout();
  InvalidateRect(hwnd, nullptr, FALSE);

  std::string lang = cfg.lang;
  // Stop capture, finalize WAV, then run full-context beam=4 file pass + optional voiceprint clustering
  launch(
      refineThread,
      [this, lang]() {
        capture.stop();
        if (!wavWriter.close())
          diskError = true;
        stopConsumer();
        int result = 2;
        if (!diskError && !currentWavPath.empty() && !refineCancel.load()) {
          RecordingReader wav;
          if (wav.open(currentWavPath, wavWriter.parts()) && wav.duration >= 0.2) {
            std::vector<TimedWord> refinedWords;
            std::string err;
            bool ok = engine.transcribePcmStream(
                          lang, [&](std::vector<float> &buf) { return wav.read(buf); },
                          [this](float prog, const std::vector<TimedWord> &) {
                            refineProgress.store(std::min(prog, 0.99f));
                            if (hwnd)
                              PostMessageW(hwnd, WM_APP_UPDATE_UI, 0, 0);
                          },
                          refineCancel, refinedWords, err, wav.duration) &&
                      !wav.failed;

            if (ok && !refinedWords.empty() && !refineCancel) {
              result = runVoiceprintOnWords(refinedWords, currentWavPath, true, refineCancel) ? 1 : 3;
              if (!refineCancel) {
                std::lock_guard<std::mutex> lk(dataMtx);
                committedWords = std::move(refinedWords);
                liveOpenWords.clear();
                livePartialUtf8.clear();
              } else
                result = 0;
            } else if (ok && refinedWords.empty())
              result = 4;
          }
        }
        if (diskError)
          result = 5;
        else if (refineCancel && result != 1 && result != 3)
          result = 0;
        PostMessageW(hwnd, WM_APP_FINISH_DONE, result, 0);
      },
      [this] {
        capture.stop();
        if (!wavWriter.close())
          diskError = true;
        stopConsumer();
        analyzing = false;
        PostMessageW(hwnd, WM_APP_FINISH_DONE, diskError ? 5 : 2, 0);
      });
}

inline void App::asrStreamLoop() {
  double offset = 0;
  size_t base = 0;
  auto shifted = [&](std::vector<TimedWord> words) {
    for (auto &w : words) {
      w.start += offset;
      w.end += offset;
    }
    return words;
  };
  StreamCallbacks cb;
  cb.onCommit = [&](const std::vector<TimedWord> &raw) {
    auto words = shifted(raw);
    {
      std::lock_guard<std::mutex> lk(dataMtx);
      committedWords.insert(committedWords.end(), words.begin(), words.end());
      liveOpenWords.clear();
    }
    scheduleTranscript();
  };
  cb.onPartial = [&](const std::vector<TimedWord> &openWords, const std::string &tailText) {
    {
      std::lock_guard<std::mutex> lk(dataMtx);
      liveOpenWords = shifted(openWords);
      livePartialUtf8 = tailText;
    }
    scheduleTranscript();
  };
  cb.onReplace = [&](const std::vector<TimedWord> &raw) {
    auto words = shifted(raw);
    {
      std::lock_guard<std::mutex> lk(dataMtx);
      ++wordRevision;
      committedWords.resize(base);
      committedWords.insert(committedWords.end(), words.begin(), words.end());
      liveOpenWords.clear();
      livePartialUtf8.clear();
    }
    scheduleTranscript();
  };

  std::vector<float> batch;
  batch.reserve(4800);
  while (true) {
    double resume = -1;
    {
      std::unique_lock<std::mutex> lk(pcmMtx);
      pcmCv.wait(lk, [&]() { return !pcmQueue.empty() || !asrRunning.load(); });
      if (!asrRunning && refineCancel && pcmQueue.size() > 100) {
        while (!pcmQueue.empty())
          pcmQueue.pop();
        missedLive = true;
        break;
      }
      if (resetStream) {
        resume = double(framesWritten - pcmQueue.size()) * 0.02;
        resetStream = false;
      }
      while (!pcmQueue.empty() && batch.size() < 4800) {
        auto &front = pcmQueue.front();
        batch.insert(batch.end(), front.begin(), front.end());
        pcmQueue.pop();
      }
    }
    if (resume >= 0) {
      engine.finishSession(cb);
      offset = resume;
      {
        std::lock_guard<std::mutex> lock(dataMtx);
        committedWords.push_back({"\n", offset, offset, true});
        base = committedWords.size();
      }
      std::string error;
      if (
#ifdef SONANCE_QA
          injectRestartFailure ||
#endif
          !engine.startSession(cfg.lang, error)) {
        failLive();
        postError(L"实时恢复失败，完整录音仍在保存");
        return;
      }
      liveOverrun = false;
    }
    if (!batch.empty()) {
      engine.pushSessionPcm(batch.data(), batch.size(), cb);
      batch.clear();
    }
    if (!asrRunning.load()) {
      std::lock_guard<std::mutex> lk(pcmMtx);
      if (pcmQueue.empty())
        break;
    }
  }
  engine.finishSession(cb);
}

// ── Offline Audio/Video File Import ─────────────────────────────────────
inline void App::startImportFile(const std::wstring &filePath) {
  if (checkingModel || prompting || closePending || preparing)
    return;
  if (state == AppState::Recording || state == AppState::Paused || state == AppState::Refining ||
      state == AppState::Importing) {
    showToast(L"当前正在录制或转写中，请稍候再导入");
    return;
  }
  if (!scanned.hasRunnableAsr()) {
    showToast(L"请先将 .tzf 与 silero_vad.onnx 放入 models\\ 目录");
    return;
  }
  if (!confirmChange())
    return;
  if (importThread.joinable())
    importThread.join();

  size_t slash = filePath.find_last_of(L"\\/");
  importFileName = (slash == std::wstring::npos) ? filePath : filePath.substr(slash + 1);
  size_t dot = importFileName.rfind(L'.');
  auto currentSlug = (dot == std::wstring::npos) ? importFileName : importFileName.substr(0, dot);
  auto dir = cfg.resolvedSaveDir(exeDir);
  ensureDirW(dir);
  auto nextStem = availableStem(dir + L"\\" + currentSlug);
  pendingStem = nextStem;
  importStarted = false;
  stateBeforeImport = state;
  state = AppState::Importing;
  SetTimer(hwnd, 5, 250, nullptr);
  importProgress.store(0.0f);
  importCancel.store(false);
  updateLayout();
  InvalidateRect(hwnd, nullptr, FALSE);

  std::string lang = cfg.lang;
  launch(
      importThread,
      [this, filePath, lang]() {
#ifdef SONANCE_QA
        if (injectImportException)
          throw std::runtime_error("test import");
#endif
        std::string err;
        if (importCancel) {
          PostMessageW(hwnd, WM_APP_IMPORT_DONE, 0, 0);
          return;
        }
        if (!ensureModelLoaded(err)) {
          postError(L"模型加载失败：" + utf8ToWide(err));
          if (hwnd)
            PostMessageW(hwnd, WM_APP_IMPORT_DONE, 0, 0);
          return;
        }

        if (importCancel) {
          PostMessageW(hwnd, WM_APP_IMPORT_DONE, 0, 0);
          return;
        }
        MediaFileDecoder dec;
        RecordingReader multi;
        importParts = recordingParts(filePath);
        bool split = importParts.size() > 1;
        if (importParts.empty() || (split ? !multi.open(filePath, importParts) : !dec.open(filePath, err))) {
          if (err.empty())
            err = "分卷列表无效或文件缺失，已保留原稿";
          postError(utf8ToWide(err));
          if (hwnd)
            PostMessageW(hwnd, WM_APP_IMPORT_DONE, 0, 0);
          return;
        }

        std::vector<TimedWord> outWords;
        ULONGLONG nextRender = 0;
        if (!split && dec.durationSeconds() <= 0)
          importProgress = -1;
        bool ok = engine.transcribePcmStream(
            lang,
            [&](std::vector<float> &buf) {
              return split ? multi.read(buf) : dec.readChunk(buf, 16000 * 3, &importCancel);
            },
            [this, &nextRender](float prog, const std::vector<TimedWord> &partialWords) {
              importProgress.store(std::min(prog, 0.99f));
              auto now = GetTickCount64();
              if (prog < 1 && now < nextRender)
                return;
              nextRender = now + 200;
              PostMessageW(hwnd, WM_APP_UPDATE_UI, 0, 0);
            },
            importCancel, outWords, err, split ? multi.duration : dec.durationSeconds());

        if (multi.failed || dec.failed()) {
          err = "音频解码中断，结果可能不完整";
          ok = false;
        }
        dec.close();

        if (ok && !importCancel && std::any_of(outWords.begin(), outWords.end(), [](const auto &w) {
              return w.text.find_first_not_of(" \t\r\n") != std::string::npos;
            })) {
          bool vpOk = runVoiceprintOnWords(outWords, filePath, false, importCancel);
          if (importCancel) {
            PostMessageW(hwnd, WM_APP_IMPORT_DONE, 0, 0);
            return;
          }
          imported = std::move(outWords);
          if (hwnd)
            PostMessageW(hwnd, WM_APP_IMPORT_DONE, vpOk ? 1 : 2, 0);
        } else {
          if (ok && !importCancel)
            err = "未检测到有效语音，原文稿保留";
          if (!importCancel.load() && !err.empty())
            postError(utf8ToWide(err));
          if (hwnd)
            PostMessageW(hwnd, WM_APP_IMPORT_DONE, 0, 0);
        }
      },
      [this] {
        analyzing = false;
        PostMessageW(hwnd, WM_APP_IMPORT_DONE, 0, 1);
      });
}
