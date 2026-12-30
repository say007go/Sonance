auto dir = app.exeDir + L"\\验证 空格 " + std::to_wstring(GetTickCount64());
ensureDirW(dir);
app.cfg.saveDir = wideToUtf8(dir);
app.cfg.voiceprintEnabled = true;
auto fixture = app.exeDir + L"\\dialog_2spk.wav";
{
  std::string err;
  if (!app.ensureVoiceprintLoaded(err))
    ExitProcess(59);
  RecordingReader rd;
  std::vector<float> buf, pcm;
  if (!rd.open(fixture))
    ExitProcess(60);
  while (rd.read(buf))
    pcm.insert(pcm.end(), buf.begin(), buf.end());
  if (pcm.size() < 26 * 16000)
    ExitProcess(62);
  WavWriter longWav;
  if (!longWav.open(app.exeDir + L"\\long.wav"))
    ExitProcess(63);
  std::vector<float> silence(16000 * 3);
  for (int k = 0; k < 920; k++)
    if (!longWav.writeFloat(silence.data(), silence.size()))
      ExitProcess(64);
  if (!longWav.writeFloat(pcm.data(), pcm.size()) || !longWav.close())
    ExitProcess(65);
  {
    SpeakerStats stats;
    std::atomic<float> progress{0};
    std::atomic<bool> cancel{false};
    auto check = [&](std::vector<TimedWord> &words, size_t limit) {
      return app.vpEngine.assignSpeakers(
          words,
          [&](size_t a, size_t b, std::vector<float> &out) {
            b = std::min(b, limit);
            if (a >= b)
              return false;
            out.assign(pcm.begin() + a, pcm.begin() + b);
            return true;
          },
          cancel, stats, progress);
    };
    std::vector<TimedWord> test = {{"甲", 1, 6, false}};
    if (check(test, 24000) || stats.percent() || stats.errors != 1)
      ExitProcess(90);
    if (check(test, 94400) != 1 || stats.percent() != 98 || stats.truncated != 1 || stats.complete())
      ExitProcess(91);
    test = {{"甲。", 1, 3, false}, {"乙", 3.1, 3.3, false}};
    if (check(test, pcm.size()) != 1 || stats.skippedShort != 1 || stats.complete() ||
        stats.eligiblePercent() != 100 || stats.percent() != 90 || test.back().speakerId)
      ExitProcess(92);
    test = {{"长", 0, 13, false}};
    if (check(test, pcm.size()) || stats.percent() || !stats.errors)
      ExitProcess(93);
    // Adjacent speakers without a punctuation or silence boundary.
    std::vector<float> splice(pcm.begin() + 16000, pcm.begin() + 48000);
    splice.insert(splice.end(), pcm.begin() + 160000, pcm.begin() + 192000);
    test = {{"甲", 0, 2, false}, {"乙", 2, 4, false}};
    int count = app.vpEngine.assignSpeakers(
        test,
        [&](size_t a, size_t b, std::vector<float> &out) {
          if (b > splice.size())
            return false;
          out.assign(splice.begin() + a, splice.begin() + b);
          return true;
        },
        cancel, stats, progress);
    if (count != 2 || stats.changes != 1 || stats.total != 2 || stats.percent() != 100 ||
        test[0].speakerId == test[1].speakerId)
      ExitProcess(94);
  }
  {
    // Repeat speaker turns with gain and deterministic low-level noise.
    std::vector<TimedWord> turns;
    for (int i = 0; i < 24; ++i)
      turns.push_back({"语音。", double(i * 2), double(i * 2 + 2), false});
    SpeakerStats metrics;
    std::atomic<bool> stop{false};
    std::atomic<float> prog{0};
    auto read = [&](size_t a, size_t b, std::vector<float> &v) {
      size_t i = a / 32000;
      size_t p = (i % 2 ? 10 + 3 * ((i / 2) % 3) : 1 + 3 * ((i / 2) % 2)) * 16000;
      v.resize(b - a);
      for (size_t k = 0; k < v.size(); ++k)
        v[k] = pcm[p + k] * (0.65f + float(i % 5) * 0.08f) + 0.00004f * (int((k * 13 + i) % 17) - 8);
      return true;
    };
    auto n = app.vpEngine.assignSpeakers(turns, read, stop, metrics, prog);
    if (n != 2 || metrics.labeled != 24)
      ExitProcess(108);
    for (size_t i = 0; i < turns.size(); ++i)
      if (turns[i].speakerId != int(i % 2) + 1)
        ExitProcess(109);
  }
  std::vector<std::vector<float>> vectors;
  std::string scores;
  for (int t : {1, 4, 10, 13, 16, 21, 24}) {
    std::vector<float> e;
    if (!app.vpEngine.extractEmbedding(pcm.data() + t * 16000, 32000, e))
      ExitProcess(61);
    for (auto &v : vectors) {
      double dot = 0;
      for (size_t j = 0; j < v.size(); ++j)
        dot += v[j] * e[j];
      scores += std::to_string(dot) + " ";
    }
    scores += "\n";
    vectors.push_back(e);
  }
  writeTextFileAtomicW(app.exeDir + L"\\scores.txt", scores);
}
#ifdef SONANCE_DEVICE_CHECK
{
  std::atomic<bool> cancel{false};
  std::string why, metrics;
  auto log = app.exeDir + L"\\device-check.txt";
  AudioCaptureManager real;
  for (int k = 0; k < 6; ++k) {
    std::atomic<unsigned> frames{0};
    if (!real.start(
            AudioSource::SystemOnly, true,
            [&](const float *, size_t n) {
              if (n == 320)
                ++frames;
            },
            {}, why, cancel)) {
      writeTextFileAtomicW(log, metrics + "device unavailable: " + why);
      ExitProcess(81);
    }
    Sleep(k == 0 ? 1000 : 180);
    real.setPaused(true);
    Sleep(150);
    unsigned paused = frames;
    Sleep(250);
    if (paused != frames)
      ExitProcess(82);
    real.setPaused(false);
    Sleep(k == 0 ? 1000 : 180);
    real.stop();
    metrics += std::to_string(real.activeSampleRate()) + " Hz, frames=" + std::to_string(frames.load()) +
               ", paused=" + std::to_string(paused) + ", seconds=" + std::to_string(real.elapsedSeconds()) + "\n";
    writeTextFileAtomicW(log, metrics);
    if (!paused || frames <= paused || real.missing || std::abs(real.elapsedSeconds() - frames * 0.02) > 0.021)
      ExitProcess(83);
  }
}
#endif
auto pump = [&]() {
  ULONGLONG start = GetTickCount64();
  while (app.state == AppState::Importing || app.state == AppState::Refining) {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
      DispatchMessageW(&msg);
    if (GetTickCount64() - start > 180000)
      ExitProcess(21);
    Sleep(5);
  }
};
auto snapshot = [&](const wchar_t *name, int w, int h, float scale, bool dark, bool settings, float scroll) {
  app.cfg.theme = dark ? "dark" : "light";
  app.applyTheme();
  app.dpiScale = scale;
  app.settingsOpen = settings;
  app.drawerScroll = scroll;
  app.toastVisible = false;
  SetWindowPos(hwnd, nullptr, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
  app.rebuildEditFont();
  app.updateLayout();
  RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
  DwmFlush();
  if (settings) {
    float bottom = -1, top = -1;
    for (auto &hit : app.hits) {
      if (hit.id == "btn_refresh_models")
        bottom = hit.rc.bottom;
      if (hit.id == "set_author")
        top = hit.rc.top;
    }
    if (bottom < 0 || top - bottom < 15.99f ||
        (w == 560 && h == 620 && app.scanned.asrModels.size() == 1 && app.drawerMax > 0))
      ExitProcess(95);
  }
  RECT rc{};
  GetClientRect(hwnd, &rc);
  w = rc.right;
  h = rc.bottom;
  HDC dc = GetDC(hwnd), dst = CreateCompatibleDC(dc);
  HBITMAP bmp = CreateCompatibleBitmap(dc, w, h);
  auto old = SelectObject(dst, bmp);
  BitBlt(dst, 0, 0, w, h, dc, 0, 0, SRCCOPY);
  SelectObject(dst, old);
  BITMAPINFO info{};
  auto &hdr = info.bmiHeader;
  hdr = {sizeof(hdr), w, h, 1, 32, BI_RGB};
  std::vector<BYTE> pixels(w * h * 4);
  GetDIBits(dst, bmp, 0, h, pixels.data(), &info, DIB_RGB_COLORS);
  auto f = _wfopen((app.exeDir + L"\\" + name + L".bmp").c_str(), L"wb");
  BITMAPFILEHEADER fh{0x4d42, DWORD(54 + pixels.size()), 0, 0, 54};
  fwrite(&fh, 14, 1, f);
  fwrite(&hdr, 40, 1, f);
  fwrite(pixels.data(), 1, pixels.size(), f);
  fclose(f);
  DeleteObject(bmp);
  DeleteDC(dst);
  ReleaseDC(hwnd, dc);
};
snapshot(L"main", 560, 620, 1, false, false, 0);
snapshot(L"small", 460, 440, 1, true, true, 10000);
snapshot(L"scale", 840, 930, 1.5, true, true, 0);
snapshot(L"light", 560, 620, 1, false, true, 0);
snapshot(L"normal", 560, 620, 1, false, false, 0);
{
  App local;
  local.exeDir = dir;
  local.cfg.saveDir = wideToUtf8(dir + L"\\new");
  auto prev = dir + L"\\previous";
  ensureDirW(prev);
  local.trackFolder(prev);
  auto draft = prev + L"\\saved.sonance.draft";
  writeTextFileAtomicW(draft, "recovery");
  writeTextFileAtomicW(dir + L"\\sonance.recovery", wideToUtf8(prev) + "\r\n");
  Sleep(20);
  local.recoverDraft(true);
  if (local.draftPath != draft || !local.dirty)
    ExitProcess(48);
}
{
  std::atomic<bool> cancelStart{false};
  auto late = std::make_shared<std::atomic<int>>(0);
  std::string why;
  {
    AudioCaptureManager test;
    test.simulated = late;
    test.delayMs = 120;
    if (test.start(AudioSource::SystemOnly, true, {}, {}, why, cancelStart, 10))
      ExitProcess(75);
    test.simulated = std::make_shared<std::atomic<int>>(0);
    test.delayMs = 1;
    if (!test.start(AudioSource::SystemOnly, true, {}, {}, why, cancelStart, 1000))
      ExitProcess(76);
    test.stop();
    if (*test.simulated != 1)
      ExitProcess(77);
  }
  auto until = GetTickCount64() + 3000;
  while (!late->load() && GetTickCount64() < until)
    Sleep(5);
  if (*late != -1)
    ExitProcess(78);
}
{
  app.capture.simulated = std::make_shared<std::atomic<int>>(0);
  app.capture.delayMs = 40;
  app.startRecording();
  if (!app.preparing)
    ExitProcess(111);
  app.prepareThread.join();
  auto cancelled = app.preparingStem;
  if (cancelled.empty() || !fileExistsW(cancelled + L".wav"))
    ExitProcess(112);
  app.handleClick("btn_record");
  MSG m{};
  if (!PeekMessageW(&m, hwnd, WM_APP_PREPARED, WM_APP_PREPARED, PM_REMOVE))
    ExitProcess(113);
  DispatchMessageW(&m);
  if (app.preparing || fileExistsW(cancelled + L".wav") || fileExistsW(cancelled + L".wav.sonance.pending"))
    ExitProcess(114);
  app.capture.simulated.reset();
  app.abortPrepare = false;
}
app.preparing = true;
SendMessageW(hwnd, WM_TIMER, 4, 0);
if (!app.abortPrepare)
  ExitProcess(49);
app.preparing = false;
app.abortPrepare = false;
auto backup = app.scanned;
auto oldCfg = app.cfg;
app.configPath = dir + L"\\settings.json";
for (int i = 1; i < 6; i++) {
  auto item = app.scanned.asrModels.front();
  item.fileName = std::to_wstring(i) + L".tzf";
  app.scanned.asrModels.push_back(item);
}
app.handleClick("sel_asr_5");
if (app.findSelectedModel()->fileName != L"5.tzf")
  ExitProcess(33);
snapshot(L"many", 560, 620, 1, false, true, 10000);
app.scanned = backup;
app.cfg = oldCfg;
app.settingsOpen = false;
app.updateLayout();
if (!RegisterHotKey(hwnd, 777, MOD_CONTROL | MOD_ALT, VK_F8))
  ExitProcess(34);
app.changeHotkey(MOD_CONTROL | MOD_ALT, VK_F8);
if (app.cfg.hotkeyVk != oldCfg.hotkeyVk)
  ExitProcess(35);
UnregisterHotKey(hwnd, 777);
auto configBefore = app.configPath;
app.configPath = dir + L"\\missing\\config.json";
auto original = app.cfg;
app.handleClick("btn_toggle_vp");
app.handleClick("btn_denoise");
app.handleClick("src_mic");
app.handleClick("theme_dark");
if (app.cfg.voiceprintEnabled != original.voiceprintEnabled || app.cfg.micDenoise != original.micDenoise ||
    app.cfg.theme != original.theme || app.cfg.source != original.source)
  ExitProcess(42);
app.configPath = configBefore;
auto broken = dir + L"\\broken.tzf";
writeTextFileAtomicW(broken, "bad");
if (app.validateModel(broken, L".tzf", L"zh.tzf") ||
    !app.validateModel(app.modelsDir + L"\\zh.tzf", L".tzf", L"zh.tzf"))
  ExitProcess(43);
{
  auto testDst = dir + L"\\candidate.tzf";
  if (!writeTextFileAtomicW(testDst, "sentinel", false))
    ExitProcess(96);
  auto queueModel = [&](const std::wstring &candidate) {
    app.modelError = false;
    app.jobs.push_back({candidate, L".tzf", L"zh.tzf", testDst, testDst + L".tmp", true});
    app.nextModel();
    auto expiry = GetTickCount64() + 30000;
    while (app.checkingModel) {
      MSG m{};
      while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE))
        DispatchMessageW(&m);
      if (GetTickCount64() > expiry)
        ExitProcess(97);
      Sleep(5);
    }
  };
  queueModel(broken);
  if (!app.modelError || readTextFileW(testDst) != "sentinel")
    ExitProcess(98);
  queueModel(app.modelsDir + L"\\zh.tzf");
  if (app.modelError || getFileSizeW(testDst) != getFileSizeW(app.modelsDir + L"\\zh.tzf"))
    ExitProcess(99);
  auto item = app.scanned.voiceprintModels.front();
  item.displayName = L"Alternate";
  app.scanned.voiceprintModels.push_back(item);
  app.handleClick("next_voice");
  if (app.voiceIndex() != 1 || AppConfig::load(app.configPath).voiceFile != "Alternate")
    ExitProcess(100);
  snapshot(L"voice-select", 560, 620, 1, false, true, 0);
  app.settingsOpen = false;
  app.updateLayout();
  app.handleClick("next_voice");
  app.rescanModels();
  auto scratch = dir + L"\\cancelled";
  app.preparingStem = scratch;
  if (!app.wavWriter.open(scratch + L".wav", 16000))
    ExitProcess(101);
  app.cancelPreparedFiles();
  if (fileExistsW(scratch + L".wav") || fileExistsW(scratch + L".wav.sonance.pending"))
    ExitProcess(102);
}
app.startImportFile(app.exeDir + L"\\long.wav");
pump();
if (app.readEditTextW().find(L"[00:46:") == std::wstring::npos ||
    app.readEditTextW().find(L"说话人") == std::wstring::npos || !app.saveTranscriptMd())
  ExitProcess(31);
SpeakerWindow window;
std::vector<float> out;
size_t cursor = 0;
std::atomic<bool> cancel{false};
auto next = [&](std::vector<float> &v) {
  v.assign(48000, float(cursor / 48000));
  cursor += 48000;
  return v.size();
};
if (!window.get(16000 * 7200, 16000 * 7201, out, next, cancel) || out.size() != 16000 || out.front() != 2400)
  ExitProcess(29);
if (!window.get(16000 * 14400, 16000 * 14401, out, next, cancel) || out.front() != 4800 || out.size() != 16000)
  ExitProcess(110);
std::vector<int> series;
for (auto &word : app.committedWords)
  if (word.speakerId && (series.empty() || series.back() != word.speakerId))
    series.push_back(word.speakerId);
if (series != std::vector<int>{1, 2, 1})
  ExitProcess(74);
auto first = dir + L"\\split.wav";
RecordingWriter pieces(240000);
RecordingReader source;
std::vector<float> slice;
if (!pieces.open(first, 16000) || !source.open(fixture))
  ExitProcess(50);
while (source.read(slice))
  if (!pieces.writeFloat(slice.data(), slice.size()))
    ExitProcess(51);
if (!pieces.close() || pieces.parts().size() < 2)
  ExitProcess(52);
app.startImportFile(first);
pump();
if (app.committedWords.empty() || app.committedWords.back().end < 20 || !app.saveTranscriptMd())
  ExitProcess(53);
app.startImportFile(fixture);
pump();
if (app.state != AppState::Done || app.readEditTextW().find(L"说话人") == std::wstring::npos)
  ExitProcess(22);
if (!app.dirty)
  ExitProcess(32);
if (app.speakerStats.speakers != 2 || app.speakerStats.percent() < 80)
  ExitProcess(66);
snapshot(L"result", 560, 620, 1, false, false, 0);
writeTextFileAtomicW(app.exeDir + L"\\coverage.txt", wideToUtf8(app.speakerDetail));
{
  SpeakerStats partial;
  std::atomic<float> progress{0};
  std::vector<TimedWord> test = {{"一。", 0, 2, false}, {"二。", 3, 5, false}};
  RecordingReader reader;
  reader.open(fixture);
  auto read = [&](size_t a, size_t b, std::vector<float> &v) {
    if (a > 0)
      return false;
    reader.read(v);
    v.resize(b);
    return true;
  };
  if (!app.vpEngine.assignSpeakers(test, read, cancel, partial, progress) || partial.complete() ||
      partial.errors != 1 || partial.percent() != 50 || test[1].speakerId != 0)
    ExitProcess(67);
  cancel = true;
  if (app.vpEngine.assignSpeakers(test, read, cancel, partial, progress) != 0)
    ExitProcess(68);
  cancel = false;
}
app.draft();
if (!fileExistsW(app.draftPath) || !app.saveTranscriptMd() || fileExistsW(app.draftPath))
  ExitProcess(23);
auto path = app.savedPath;
app.injectImportException = true;
auto previous = app.readEditTextW();
app.startImportFile(fixture);
pump();
app.injectImportException = false;
if (app.state != AppState::Done || app.savedPath != path || app.readEditTextW() != previous)
  ExitProcess(103);
SendMessageW(app.editHwnd, EM_SETSEL, 2, 7);
app.committedWords.push_back({"补充", 30, 31, false});
app.syncEditTextFromWords(true);
DWORD a = 0, b = 0;
SendMessageW(app.editHwnd, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
if (a != 2 || b != 7 || app.autoScroll)
  ExitProcess(36);
app.handleClick("follow");
if (!app.autoScroll || !app.saveTranscriptMd() || app.savedPath != path)
  ExitProcess(37);
app.startImportFile(fixture);
if (app.saveTranscriptMd())
  ExitProcess(44);
app.importCancel = true;
pump();
if (app.savedPath != path || !fileExistsW(path))
  ExitProcess(24);
auto priorText = app.readEditTextW();
app.startImportFile(broken);
pump();
if (app.readEditTextW() != priorText || path != app.savedPath)
  ExitProcess(71);
auto quietFile = dir + L"\\quiet.wav";
WavWriter silent;
std::vector<float> zeros(48000);
if (!silent.open(quietFile) || !silent.writeFloat(zeros.data(), zeros.size()) || !silent.close())
  ExitProcess(72);
app.startImportFile(quietFile);
pump();
if (app.readEditTextW() != priorText || path != app.savedPath)
  ExitProcess(73);
app.startImportFile(dir + L"\\missing.wav");
pump();
if (app.savedPath != path)
  ExitProcess(25);
for (int i = 0; i < 50; ++i) {
  app.asrRunning = true;
  app.asrThread = std::thread([&]() { app.asrStreamLoop(); });
  app.stopConsumer();
}
app.currentWavPath = fixture;
app.newDocument(dir + L"\\incremental");
app.state = AppState::Recording;
app.committedWords.clear();
app.updateLayout();
for (int k = 0; k < 2000; k++) {
  app.committedWords.push_back({k % 309 == 308 ? "\n" : k % 87 == 86 ? "。" : "测", k * 0.1, k * 0.1 + 0.09, false});
  if (k % 17 == 0 || k == 1999) {
    app.syncEditTextFromWords(true);
    auto now = app.readEditTextW();
    now.erase(std::remove(now.begin(), now.end(), L'\r'), now.end());
    if (wideToUtf8(now) != wordsToMarkdown(app.committedWords))
      ExitProcess(69);
  }
}
snapshot(L"record", 460, 440, 1, true, false, 0);
app.refreshMeter();
app.draft();
auto savedBefore = app.savedPath;
for (auto st : {AppState::Recording, AppState::Paused, AppState::Refining, AppState::Importing}) {
  app.state = st;
  if (app.saveTranscriptMd())
    ExitProcess(104);
  if (app.saveSnapshot() != (st == AppState::Recording || st == AppState::Paused))
    ExitProcess(105);
}
if (!app.dirty || app.savedPath != savedBefore || !fileExistsW(app.draftPath) ||
    !fileExistsW(app.stem + L"_实时快照.md") || !fileExistsW(app.stem + L"_实时快照 (2).md"))
  ExitProcess(106);
app.state = AppState::Recording;
{
  std::array<float, 320> frame{};
  app.injectRestartFailure = true;
  for (int k = 0; k < 1501; ++k)
    app.enqueueFrame(frame.data());
  app.asrRunning = true;
  app.asrThread = std::thread([&] { app.asrStreamLoop(); });
  app.asrThread.join();
  app.enqueueFrame(frame.data());
  if (!app.liveFailed || app.liveOverrun || !app.missedLive || !app.pcmQueue.empty())
    ExitProcess(107);
  snapshot(L"failed", 560, 620, 1, false, false, 0);
  app.asrRunning = false;
  app.injectRestartFailure = false;
  app.liveFailed = false;
  app.missedLive = false;
  app.framesWritten = 0;
}
app.capture.missing = 3;
snapshot(L"missing", 560, 620, 1, false, false, 0);
app.capture.missing = 0;
app.dirty = false;
std::string liveErr;
if (!app.engine.startSession("zh", liveErr))
  ExitProcess(38);
app.newDocument(dir + L"\\live");
app.committedWords.clear();
app.asrRunning = true;
app.state = AppState::Recording;
if (app.closeRecording(IDCANCEL) || app.state != AppState::Recording)
  ExitProcess(45);
app.togglePauseRecording();
if (app.closeRecording(IDCANCEL) || app.state != AppState::Paused)
  ExitProcess(46);
if (!app.capture.isPaused())
  ExitProcess(39);
app.togglePauseRecording();
std::array<float, 320> quiet{};
for (int i = 0; i < 1501; ++i)
  app.enqueueFrame(quiet.data());
if (!app.liveOverrun || !app.missedLive || app.pcmQueue.size() != 51)
  ExitProcess(47);
RecordingReader input;
if (!input.open(fixture))
  ExitProcess(40);
std::vector<float> block;
while (input.read(block))
  for (size_t i = 0; i + 320 <= block.size(); i += 320) {
    app.enqueueFrame(block.data() + i);
  }
app.asrThread = std::thread([&]() { app.asrStreamLoop(); });
auto until = GetTickCount64() + 90000;
for (;;) {
  {
    std::lock_guard<std::mutex> lock(app.pcmMtx);
    if (app.pcmQueue.empty())
      break;
  }
  if (GetTickCount64() > until)
    ExitProcess(70);
  Sleep(5);
}
app.stopRecording();
app.refineCancel = true;
pump();
if (app.liveOverrun || app.readEditTextW().empty() || app.committedWords.empty() ||
    app.committedWords.back().end < 29 || !app.saveTranscriptMd())
  ExitProcess(41);
app.state = AppState::Recording;
app.stopRecording();
pump();
if (app.state != AppState::Done || app.readEditTextW().empty())
  ExitProcess(26);
if (app.committedWords.empty() || app.committedWords.back().end > 29 || app.speakerStats.speakers != 2)
  ExitProcess(79);
app.dirty = false;
app.state = AppState::Recording;
app.stopRecording();
SendMessageW(hwnd, WM_CLOSE, 0, 0);
pump();
if (app.refineThread.joinable() || IsWindow(hwnd))
  ExitProcess(27);
writeTextFileAtomicW(
    app.exeDir + L"\\qa-result.txt",
    "PASS 90-114 24 turns/four-hour stream/ EOF/short/change/spacing/model/cleanup/exception/snapshot/live failure; "
    "calibration, coverage, partial failure, 2000-token incremental equality, timeout, config "
    "rollback, model validation, overrun recovery, multi-volume import, draft recovery, import, "
    "speaker labels, save, cancel, invalid path, 50 consumer stops, refine, close");
return 0;
