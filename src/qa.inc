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
if (app.liveOverrun || app.readEditTextW().empty() || app.committedWords.empty() || app.committedWords.back().end < 29 || !app.saveTranscriptMd())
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
writeTextFileAtomicW(app.exeDir + L"\\qa-result.txt",
                     "PASS calibration, coverage, partial failure, 2000-token incremental equality, timeout, config "
                     "rollback, model validation, overrun recovery, multi-volume import, draft recovery, import, "
                     "speaker labels, save, cancel, invalid path, 50 consumer stops, refine, close");
return 0;
