#pragma once
// ── Automated Self-Test (--test) ────────────────────────────────────────────
int runSelfTests(const std::wstring &exeDir, const std::wstring &testModelsDir) {
  auto emit = [](const char *s) {
    std::printf("%s\n", s);
    std::fflush(stdout);
  };
  int fails = 0;
  auto fail = [&](int line) {
    if (!fails)
      fails = line;
    std::printf("[FAIL] self_test.hpp line %d, system error %lu\n", line, GetLastError());
  };

  // 1. tinyasr library version
  uint32_t ver = TinyAsrEngine::libraryVersion();
  if (ver >= 10)
    emit("[PASS] tinyasr_version >= 10");
  else {
    emit("[FAIL] tinyasr_version");
    fail(__LINE__);
  }

  // 2. JSON parser + Unicode escape
  Json j;
  if (parseJson(R"([{"type":"commit","words":[{"text":"\u4f60\u597d","start":1.25,"end":1.8}]}])", j) &&
      j.type == Json::Array && j.arr.size() == 1 && j.arr[0].getStr("type") == "commit" && j.arr[0].get("words") &&
      j.arr[0].get("words")->arr.at(0).getStr("text") == "你好") {
    emit("[PASS] JSON parser + Unicode escape");
  } else {
    emit("[FAIL] JSON parser");
    fail(__LINE__);
  }

  // 3. Timestamp & Markdown formatting
  std::vector<TimedWord> tw = {{"你好，", 3.2, 3.8, false}, {"世界。", 3.8, 4.4, false}};
  std::string md = wordsToMarkdown(tw);
  if (md.find("[00:00:03]") != std::string::npos && md.find("你好") != std::string::npos) {
    emit("[PASS] Markdown timestamp formatting");
  } else {
    emit("[FAIL] Markdown formatting");
    fail(__LINE__);
  }

  // 4. Streaming WAV writer + atomic config roundtrip
  std::wstring tmpWav = exeDir + L"\\sonance_selftest_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                        std::to_wstring(GetTickCount64()) + L".wav";
  {
    WavWriter w;
    std::vector<float> tone(16000, 0.0f);
    for (size_t i = 0; i < tone.size(); ++i)
      tone[i] = 0.25f * std::sin(2.f * 3.1415926f * 440.f * (float)i / 16000.f);
    if (!w.open(tmpWav, 16000))
      return __LINE__;
    {
      w.writeFloat(tone.data(), tone.size());
      if (!w.close() || w.open(tmpWav))
        fail(__LINE__);
      std::vector<float> samples;
      {
        RecordingReader reader;
        if (!reader.open(tmpWav) || reader.read(samples) != 16000 || std::abs(samples[10] - tone[10]) > 0.001f)
          fail(__LINE__);
      }
      if (!writeTextFileAtomicW(tmpWav + L".sonance.pending", "Sonance PCM16", false))
        fail(__LINE__);
      FILE *append = _wfopen(tmpWav.c_str(), L"ab");
      if (append) {
        fwrite("000", 1, 3, append); // simulate power-loss odd byte tail
        fclose(append);
      }
      if (!recoverRecording(tmpWav))
        fail(__LINE__);
      auto header = readTextFileW(tmpWav);
      uint32_t size = 0;
      if (header.size() >= 44)
        memcpy(&size, header.data() + 40, 4);
      if (size != 32002 || header.size() != 44 + 32002)
        fail(__LINE__);
      auto mdTest = tmpWav + L".md";
      if (!writeTextFileAtomicW(mdTest, "first", false) || writeTextFileAtomicW(mdTest, "second", false) ||
          readTextFileW(mdTest) != "first")
        fail(__LINE__);
      DeleteFileW(mdTest.c_str());
    }
  }
  uint64_t wavSz = getFileSizeW(tmpWav);
  DeleteFileW(tmpWav.c_str());
  if (wavSz == 46 + 16000 * 2)
    emit("[PASS] WavWriter 16kHz PCM header + size");
  else {
    emit("[FAIL] WavWriter size mismatch");
    fail(__LINE__);
  }

  {
    tmpWav += L".split.wav";
    RecordingWriter parts(640);
    std::vector<float> frame(320, 0.5f);
    if (!parts.open(tmpWav, 16000))
      return __LINE__;
    for (int i = 0; i < 4; ++i)
      if (!parts.writeFloat(frame.data(), frame.size()))
        fail(__LINE__);
    if (!parts.close() || parts.parts().size() != 4)
      fail(__LINE__);
    {
      RecordingReader reader;
      if (!reader.open(tmpWav, parts.parts()))
        return __LINE__;
      size_t n = 0;
      while (auto count = reader.read(frame))
        n += count;
      if (n != 1280 || reader.failed)
        fail(__LINE__);
    }
    if (recordingParts(tmpWav) != parts.parts())
      fail(__LINE__);
    {
      // Verify CRLF line endings in .sonance.parts
      std::string crlf;
      for (size_t i = 1; i < parts.parts().size(); ++i)
        crlf += wideToUtf8(parts.parts()[i].substr(parts.parts()[i].find_last_of(L"\\/") + 1)) + "\r\n";
      if (!writeTextFileAtomicW(tmpWav + L".sonance.parts", crlf) || recordingParts(tmpWav) != parts.parts())
        fail(__LINE__);
    }
    DeleteFileW((tmpWav + L".sonance.parts").c_str());
    for (auto &path : parts.parts())
      DeleteFileW(path.c_str());
  }
  {
    // Verify SpeakerWindow tolerates slight EOF overrun when >= 0.4s audio is available
    SpeakerWindow sw;
    std::vector<float> out;
    bool sent = false;
    std::atomic<bool> cancel{false};
    auto feed = [&](std::vector<float> &chunk) -> size_t {
      if (sent)
        return 0;
      sent = true;
      chunk.assign(10000, 0.25f);
      return chunk.size();
    };
    if (!sw.get(0, 10080, out, feed, cancel) || out.size() != 10000)
      fail(__LINE__);
    if (sw.get(5000, 12000, out, feed, cancel)) // only 5000 < 6400 samples left
      fail(__LINE__);
  }
  if (!usableVoiceWindow(24000, 21600) || usableVoiceWindow(24000, 21599) || usableVoiceWindow(80000, 8000) ||
      usableVoiceWindow(48000, 45599) || usableVoiceWindow(192001, 192001) || usableVoiceWindow(7000, 6399))
    fail(__LINE__);
  SpeakerStats shortStats;
  shortStats.total = 100;
  shortStats.skippedShort = 70;
  shortStats.labeled = 30;
  shortStats.seconds = 50;
  shortStats.covered = 30;
  if (shortStats.complete() || shortStats.percent() != 60 || shortStats.eligiblePercent() != 100)
    fail(__LINE__);
  std::deque<float> q;
  placePacket(q, 0, 44800, std::vector<float>(3200, 1.f));
  if (q.size() != 48000 || q[44799] != 0 || q[44800] != 1)
    fail(__LINE__);
  placePacket(q, 0, 47840, std::vector<float>(320, 2.f));
  if (q.size() != 48160 || q[48000] != 2)
    fail(__LINE__);
  AppConfig config;
  config.saveDir = wideToUtf8(L"中文 路径\\会议");
  config.modelFile = "tinyasr_zh.tzf";
  auto testCfg = tmpWav + L".json";
  if (!config.save(testCfg) || AppConfig::load(testCfg).saveDir != config.saveDir ||
      AppConfig::load(testCfg).modelFile != config.modelFile)
    fail(__LINE__);
  for (auto invalid : {R"({"hotkey_mod":2,"hotkey_vk":-1})", R"({"hotkey_mod":0,"hotkey_vk":65})",
                       R"({"hotkey_mod":999,"hotkey_vk":65})", R"({"hotkey_mod":2,"hotkey_vk":123})",
                       R"({"hotkey_mod":2,"hotkey_vk":67.7,"source":1e99})"}) {
    if (!writeTextFileAtomicW(testCfg, invalid))
      fail(__LINE__);
    auto loaded = AppConfig::load(testCfg);
    if (loaded.hotkeyMod != (MOD_CONTROL | MOD_ALT) || loaded.hotkeyVk != 'R' ||
        loaded.source != AudioSource::SystemOnly)
      fail(__LINE__);
  }
  DeleteFileW(testCfg.c_str());
  for (unsigned rate : {44100u, 48000u}) {
    Resampler16k rs;
    rs.reset(rate);
    std::vector<float> src(rate, 0.25f), dst;
    for (unsigned i = 0; i < rate; i += rate / 100)
      rs.process(src.data() + i, rate / 100, dst);
    if (std::abs(int(dst.size()) - 16000) > 1 || std::abs(dst.back() - 0.25f) > 0.001f)
      fail(__LINE__);
  }

  for (unsigned rate : {44100u, 48000u}) {
    auto gain = [&](double hz) {
      Resampler16k filter;
      filter.reset(rate);
      std::vector<float> src(rate), out;
      for (unsigned i = 0; i < rate; ++i)
        src[i] = float(std::sin(i * hz * 6.283185307179586 / rate));
      filter.process(src.data(), src.size(), out);
      double energy = 0;
      for (size_t i = 160; i < out.size(); ++i)
        energy += double(out[i]) * out[i];
      return std::sqrt(2 * energy / (out.size() - 160));
    };
    auto pass = gain(1000), stop = gain(12000);
    if (!(pass > 0.95 && pass < 1.05 && stop < 0.1))
      fail(__LINE__);
  }
  for (int i = -100; i <= 100; ++i) {
    auto x = i / 100.f;
    if (std::abs(mixSample(x, x)) > 1 || mixSample(x, -x) != 0 ||
        (std::abs(x) < 0.4 && std::abs(mixSample(x, x) - 2 * x) > 1.e-6))
      fail(__LINE__);
  }
  // 5. Optional real model load test if models dir provided
  if (!testModelsDir.empty()) {
    ScannedModels sm = scanModelsDir(testModelsDir);
    if (!sm.hasRunnableAsr())
      return __LINE__;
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
        } else {
          emit("[FAIL] startSession");
          fail(__LINE__);
        }
      } else {
        std::printf("[FAIL] load model: %s\n", err.c_str());
        fail(__LINE__);
      }
    }
  }

  return fails;
}
