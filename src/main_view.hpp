#pragma once
// App implementation. Included after the class definition.
// ── Layout & Painting (Single Source of Truth for Rects) ────────────────
inline float App::sc(float v) const { return v * dpiScale; }

inline float App::headerHeight() const {
  float h = 104.f; // 14 pad + 40 row1 + 10 gap + 28 row2 + 12 pad
  if (cfg.source == AudioSource::SystemAndMic)
    h += 32.f;
  if (state == AppState::Refining)
    h += 48.f;
  if (state == AppState::Importing)
    h += 48.f;
  return h;
}

inline void App::updateEditVisibility() {
  if (!editHwnd)
    return;
  bool show = scanned.hasRunnableAsr() && !settingsOpen;
  ShowWindow(editHwnd, show ? SW_SHOW : SW_HIDE);
}

inline void App::updateLayout() {
  if (!editHwnd)
    return;
  bool busy = preparing || state == AppState::Recording || state == AppState::Paused ||
              state == AppState::Importing || state == AppState::Refining;
  SendMessageW(editHwnd, EM_SETREADONLY, busy, 0);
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

inline void App::drawMeter(D2D1_RECT_F meterCard) {
  d2d.fillRR(meterCard, 6.f, theme.surfaceCard);
  d2d.drawRR(meterCard, 6.f, theme.strokeSubtle, 1.f);

  D2D1_COLOR_F dotCol =
      (state == AppState::Recording)
          ? theme.danger
          : (state == AppState::Paused ? ui::rgba(245, 158, 11, 1.0f)
                                       : (state == AppState::Done ? theme.success : theme.textDisabled));
  d2d.fillCircle(meterCard.left + 15.f, meterCard.top + 20.f, 3.8f, dotCol);
  std::wstring timeStr = utf8ToWide(formatDuration(capture.elapsedSeconds()));
  d2d.drawText(timeStr, D2D1::RectF(meterCard.left + 25.f, meterCard.top, meterCard.left + 108.f, meterCard.bottom),
               theme.textPrimary, 13.5f, 600, 0, true);

  float meterLeft = meterCard.left + 114.f;
  float meterRight = meterCard.right - 12.f;
  if (meterRight - meterLeft > 40.f) {
    int nBars = std::min(16, int((meterRight - meterLeft) / 4.5f));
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
}

inline void App::refreshMeter() {
  if (!d2d.rt || GetUpdateRect(hwnd, nullptr, FALSE))
    return;
  D2D1_RECT_F card = D2D1::RectF(190.f, 14.f, width / dpiScale - 60.f, 54.f);
  d2d.rt->BeginDraw();
  d2d.rt->SetTransform(D2D1::Matrix3x2F::Scale(dpiScale, dpiScale));
  d2d.fillRect(D2D1::RectF(card.left - 1, 13, card.right + 1, 55), theme.surfaceBase);
  drawMeter(card);
  if (FAILED(d2d.rt->EndDraw())) {
    d2d.discardTarget();
    InvalidateRect(hwnd, nullptr, FALSE);
  }
}

inline void App::paint() {
  if (!hwnd)
    return;
  RECT cr{};
  GetClientRect(hwnd, &cr);
  UINT pw = (UINT)std::max<LONG>(1, cr.right - cr.left);
  UINT ph = (UINT)std::max<LONG>(1, cr.bottom - cr.top);
  if (!d2d.ensureTarget(hwnd, pw, ph))
    return;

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
    D2D1_RECT_F stopRc = D2D1::RectF(pauseRc.right + 6.f, y, pad + btnW, y + 40.f);
    addHit(pauseRc, "btn_pause");
    addHit(stopRc, "btn_record");

    if (state == AppState::Paused) {
      d2d.fillRR(pauseRc, 6.f, isHover("btn_pause") ? theme.accentHover : theme.accent);
      d2d.drawCenteredIconLabel(pauseRc, "play", 14.f, L"继续", 12.5f, 600, theme.accentText);
    } else {
      d2d.fillRR(pauseRc, 6.f, isHover("btn_pause") ? theme.surfaceCardHover : theme.surfaceCard);
      d2d.drawRR(pauseRc, 6.f, theme.strokeStrong, 1.f);
      d2d.drawCenteredIconLabel(pauseRc, "pause", 14.f, L"暂停", 12.5f, 500, theme.textPrimary);
    }

    d2d.fillRR(stopRc, 6.f, isHover("btn_record") ? theme.dangerHover : theme.danger);
    d2d.drawCenteredIconLabel(stopRc, "stop", 14.f, L"停止", 12.5f, 600, theme.dangerText);
  } else {
    bool recEnabled =
        !preparing && scanned.hasRunnableAsr() && state != AppState::Refining && state != AppState::Importing;
    addHit(recRc, "btn_record", recEnabled || preparing);

    D2D1_COLOR_F recBg =
        recEnabled ? (isHover("btn_record") ? theme.accentHover : theme.accent) : theme.surfaceCardActive;
    D2D1_COLOR_F recFg = recEnabled ? theme.accentText : theme.textDisabled;
    std::wstring recLabel = preparing                       ? L"取消准备"
                            : (state == AppState::Refining) ? L"精修中…"
                                                            : (state == AppState::Done ? L"开始新录制" : L"开始录制");
    d2d.fillRR(recRc, 6.f, recBg);
    d2d.fillCircle(recRc.left + 17.5f, recRc.top + 20.f, 4.5f, recFg);
    d2d.drawText(recLabel, D2D1::RectF(recRc.left + 28.f, recRc.top, recRc.left + 104.f, recRc.bottom), recFg, 13.f,
                 600);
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
  drawMeter(meterCard);

  // Row 2: 3-way Source Segmented Control + Denoise + Language
  y += 50.f;
  float segW = std::min(216.f, W - 2 * pad - 196.f);
  D2D1_RECT_F segBg = D2D1::RectF(pad, y, pad + segW, y + 28.f);
  d2d.fillRR(segBg, 6.f, theme.surfaceCardActive);
  d2d.drawRR(segBg, 6.f, theme.strokeSubtle, 1.f);
  const wchar_t *srcLabels[3] = {L"仅系统声", L"系统 + 麦", L"仅麦克风"};
  const char *srcIds[3] = {"src_sys", "src_both", "src_mic"};
  float sw = (segW - 4.f) / 3.f;
  for (int i = 0; i < 3; ++i) {
    D2D1_RECT_F r =
        D2D1::RectF(segBg.left + 2.f + i * sw, segBg.top + 2.f, segBg.left + 2.f + (i + 1) * sw, segBg.bottom - 2.f);
    bool active = ((int)cfg.source == i);
    addHit(r, srcIds[i], !preparing && (state == AppState::Done || state == AppState::Idle));
    if (active) {
      d2d.fillRR(r, 4.5f, theme.surfaceCard);
      d2d.drawRR(r, 4.5f, theme.strokeSubtle, 1.f);
    }
    d2d.drawText(srcLabels[i], r, active ? theme.textPrimary : theme.textSecondary, 11.5f, active ? 600 : 400, 1);
  }

  // Right side of Row 2: Language button + optional Denoise toggle
  float langW = std::min(128.f, W - 2 * pad - segW - 84.f);
  D2D1_RECT_F langRc = D2D1::RectF(W - pad - langW, y, W - pad, y + 28.f);
  bool isModelLocked = preparing || isLiveSession || state == AppState::Refining || state == AppState::Importing;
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
                 D2D1::RectF(tipRc.left + 10.f, tipRc.top, tipRc.right - 10.f, tipRc.bottom), theme.accent, 11.f, 400,
                 0);
    y += 32.f;
  }

  // Optional Refining / Importing Progress Banner
  if (state == AppState::Refining) {
    D2D1_RECT_F banRc = D2D1::RectF(pad, y - 2.f, W - pad, y + 42.f);
    d2d.fillRR(banRc, 5.f, theme.accentSoft);
    float pct = std::clamp(refineProgress.load(), 0.0f, 1.0f);
    int pctInt = (int)std::lround(pct * 100.0f);
    std::wstring label = L"正在全上下文高精度精修（beam=4）" +
                         (cfg.voiceprintEnabled ? std::wstring(L"+ 声纹区分") : std::wstring(L"")) + L" · " +
                         std::to_wstring(pctInt) + L"%";
    if (analyzing) {
      pct = speakerProgress.load();
      label = L"正在区分说话人 · " + std::to_wstring(int(100 * pct)) + L"%";
    }
    if (refineCancel)
      label = L"正在停止精修…";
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
    if (importProgress < 0)
      label = L"转写中（时长未知） · " + importFileName;
    if (analyzing) {
      pct = speakerProgress.load();
      label = L"正在区分说话人 · " + std::to_wstring(int(100 * pct)) + L"%";
    }
    if (importCancel)
      label = L"正在取消导入…";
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
                 D2D1::RectF(box.left + 16.f, cy - 56.f, box.right - 16.f, cy - 28.f), theme.textPrimary, 14.f, 600,
                 1);
    d2d.drawText(L"将 .tzf、.tpar 与 silero_vad.onnx 直接拖入本窗口，即可自动导入并离线使用。",
                 D2D1::RectF(box.left + 20.f, cy - 24.f, box.right - 20.f, cy + 12.f), theme.textSecondary, 12.f, 400,
                 1, false, false);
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
  const wchar_t *badgeTxt =
      (state == AppState::Recording)
          ? L"实时"
          : (state == AppState::Paused
                 ? L"暂停"
                 : (state == AppState::Refining ? L"精修" : (state == AppState::Importing ? L"离线" : L"就绪")));
  if (liveFailed && isLiveSession)
    badgeTxt = L"异常";
  if (!autoScroll && isModelLocked) {
    badgeTxt = L"到底";
    addHit(badgeRc, "follow");
  }
  d2d.drawText(badgeTxt, badgeRc, state == AppState::Paused ? ui::rgba(245, 158, 11, 1.0f) : theme.textSecondary,
               11.f, 500, 1);

  std::wstring partialW;
  {
    std::lock_guard<std::mutex> lk(dataMtx);
    partialW = utf8ToWide(livePartialUtf8);
  }
  if (state == AppState::Recording) {
    auto mask = capture.missing.load();
    if (mask)
      partialW = mask == 3   ? L"两个设备均断开，正在重连"
                 : mask == 1 ? L"系统声缺失，正在重连"
                             : L"麦克风缺失，正在重连";
    else if (liveFailed)
      partialW = L"实时识别已停止，录音仍在继续。停录后请完成精修。";
    else if (liveOverrun)
      partialW = L"识别积压，正在恢复实时转写";
  }
  if (state == AppState::Paused && liveFailed)
    partialW = L"录音已暂停，实时识别不可用。停录后请完成精修。";
  if (checkingModel)
    partialW = L"正在后台验证模型…";
  if (state == AppState::Importing)
    partialW = L"导入成功后替换正文，取消或失败将保留原稿";
  if (partialW.empty()) {
    if (state == AppState::Recording)
      partialW = L"正在聆听，实时识别文字将低延迟显示于此…";
    else if (state == AppState::Paused)
      partialW = L"录制已暂停，点击「继续」无缝续录，或点击「停止」精修保存。";
    else if (state == AppState::Done)
      partialW = L"转写已完成，可直接编辑、复制或一键保存为 .md。";
    else
      partialW = L"按快捷键开始内录，或直接拖入 .mp3 / .m4a / .wav / .mp4 文件转写…";
  }
  d2d.drawText(partialW, D2D1::RectF(badgeRc.right + 10.f, liveY + 4.f, W - pad, footerY - 4.f), theme.textSecondary,
               12.f, 400, 0, false, false);

  // ── Footer Action Bar (44 px) ─────────────────────────────────────────
  d2d.fillRect(D2D1::RectF(0.f, footerY, W, H), theme.surfaceBase);
  d2d.drawLine(0.f, footerY, W, footerY, theme.strokeSubtle, 1.f);

  D2D1_RECT_F impRc = D2D1::RectF(pad, footerY + 8.f, pad + 92.f, footerY + 36.f);
  bool impEnabled =
      scanned.hasRunnableAsr() && !isLiveSession && state != AppState::Refining && state != AppState::Importing;
  addHit(impRc, "btn_import", impEnabled);
  d2d.fillRR(impRc, 5.f, isHover("btn_import") && impEnabled ? theme.surfaceCardHover : theme.surfaceCard);
  d2d.drawRR(impRc, 5.f, theme.strokeSubtle, 1.f);
  d2d.drawCenteredIconLabel(impRc, "arrow_upload", 14.f, L"导入音频", 11.5f, 400,
                            impEnabled ? theme.textPrimary : theme.textDisabled, 5.f);

  D2D1_RECT_F saveRc = D2D1::RectF(W - pad - 88.f, footerY + 8.f, W - pad, footerY + 36.f);
  D2D1_RECT_F copyRc = D2D1::RectF(saveRc.left - 8.f - 88.f, footerY + 8.f, saveRc.left - 8.f, footerY + 36.f);
  addHit(copyRc, "btn_copy");
  bool allowSave = (state == AppState::Idle || state == AppState::Done) && !preparing;
  allowSave = allowSave || isLiveSession;
  addHit(saveRc, isLiveSession ? "snapshot" : "btn_save", allowSave);
  d2d.fillRR(copyRc, 5.f, isHover("btn_copy") ? theme.surfaceCardHover : theme.surfaceCard);
  d2d.drawRR(copyRc, 5.f, theme.strokeSubtle, 1.f);
  d2d.drawCenteredIconLabel(copyRc, "copy", 13.5f, L"复制全文", 11.5f, 400, theme.textPrimary, 5.f);

  d2d.fillRR(saveRc, 5.f,
             !allowSave                                         ? theme.surfaceCardActive
             : isHover(isLiveSession ? "snapshot" : "btn_save") ? theme.accentHover
                                                                : theme.accent);
  d2d.drawCenteredIconLabel(saveRc, "save", 13.5f, isLiveSession ? L"存快照" : L"保存 .md", 11.5f, 500,
                            allowSave ? theme.accentText : theme.textDisabled, 5.f);

  std::wstring footStatus = scanned.hasRunnableAsr() ? L"离线就绪" : L"等待导入模型";
  if (state == AppState::Recording) {
    footStatus = missedLive ? L"实时稿有缺口" : std::to_wstring(capture.activeSampleRate() / 1000) + L"kHz → 16kHz";
  } else if (state == AppState::Paused) {
    footStatus = L"已暂停 · 点击继续";
  }
  if (isLiveSession && liveFailed)
    footStatus = L"实时识别停止";
  if (state == AppState::Done && !speakerSummary.empty()) {
    footStatus = speakerSummary;
    addHit(D2D1::RectF(impRc.right + 4, footerY, copyRc.left - 4, H), "speaker_detail");
  }
  d2d.drawText(footStatus, D2D1::RectF(impRc.right + 10.f, footerY, copyRc.left - 8.f, H), theme.textSecondary, 11.5f,
               400, 0);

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
    float content = 518.f + 30.f * std::max<size_t>(1, scanned.asrModels.size());
    drawerMax = std::max(0.f, content - H);
    drawerScroll = std::min(drawerScroll, drawerMax);
    float sy = 14.f - drawerScroll;
    if (drawerMax > 0) {
      float bar = H * H / content;
      float pos = (H - bar) * drawerScroll / drawerMax;
      d2d.fillRR(D2D1::RectF(W - 6, pos, W - 2, pos + bar), 2.f, theme.strokeStrong);
    }

    d2d.drawText(L"设置", D2D1::RectF(sx, sy, sx + 120.f, sy + 28.f), theme.textPrimary, 14.5f, 600);
    D2D1_RECT_F closeRc = D2D1::RectF(W - 44.f, sy, W - 16.f, sy + 28.f);
    addHit(closeRc, "btn_close_settings");
    if (isHover("btn_close_settings"))
      d2d.fillRR(closeRc, 5.f, theme.surfaceCardHover);
    d2d.drawIcon("dismiss", (closeRc.left + closeRc.right) * 0.5f, (closeRc.top + closeRc.bottom) * 0.5f, 14.f,
                 theme.textSecondary);
    sy += 32.f;
    d2d.drawLine(sx, sy, sx + cw, sy, theme.strokeSubtle, 1.f);
    sy += 10.f;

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
      D2D1_RECT_F r = D2D1::RectF(thBox.left + 2.f + i * tw, thBox.top + 2.f, thBox.left + 2.f + (i + 1) * tw,
                                  thBox.bottom - 2.f);
      bool active = (cfg.theme == thVals[i]);
      addHit(r, thIds[i]);
      if (active) {
        d2d.fillRR(r, 4.5f, theme.surfaceCard);
        d2d.drawRR(r, 4.5f, theme.strokeSubtle, 1.f);
      }
      d2d.drawText(thLabels[i], r, active ? theme.textPrimary : theme.textSecondary, 11.5f, active ? 600 : 400, 1);
    }
    sy += 38.f;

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
    sy += 42.f;

    // 3) Save directory
    if (state == AppState::Idle && !dirty && !documentChanged && !preparing) {
      auto check = D2D1::RectF(sx + cw - 114.f, sy, sx + cw, sy + 18.f);
      addHit(check, "recover_current");
      d2d.drawText(L"检查恢复文件", check, theme.accent, 11.f, 500, 2);
    }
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
    sy += 42.f;

    // 4) Model Management (unified Fluent card spacing & breathable row heights)
    std::wstring modelSecTitle = isModelLocked ? L"模型管理（录制/转写中已锁定）" : L"模型管理（models\\）";
    d2d.drawText(modelSecTitle, D2D1::RectF(sx, sy, sx + cw, sy + 18.f),
                 isModelLocked ? theme.textDisabled : theme.textSecondary, 11.5f, 500);
    sy += 24.f;

    size_t shownAsr = scanned.asrModels.size();
    float asrCardH = 34.f + std::max<size_t>(1, shownAsr) * 30.f + 6.f;
    D2D1_RECT_F asrCard = D2D1::RectF(sx, sy, sx + cw, sy + asrCardH);
    d2d.fillRR(asrCard, 6.f, theme.surfaceCard);
    d2d.drawRR(asrCard, 6.f, theme.strokeSubtle, 1.f);
    d2d.drawText(L"语音识别模型", D2D1::RectF(sx + 12.f, sy + 5.f, sx + cw - 76.f, sy + 28.f), theme.textSecondary,
                 11.f, 500);
    std::wstring asrStatus =
        scanned.hasRunnableAsr() ? L"已就绪" : (!scanned.asrModels.empty() ? L"缺 VAD" : L"未放置");
    d2d.drawText(asrStatus, D2D1::RectF(sx + cw - 72.f, sy + 5.f, sx + cw - 12.f, sy + 28.f),
                 scanned.hasRunnableAsr() ? (isModelLocked ? theme.textDisabled : theme.accent) : theme.textDisabled,
                 11.f, 500, 2);
    d2d.drawLine(sx + 10.f, sy + 30.f, sx + cw - 10.f, sy + 30.f, theme.strokeSubtle, 1.f);

    float my = sy + 34.f;
    if (scanned.asrModels.empty()) {
      d2d.drawText(L"未检测到 .tzf 模型", D2D1::RectF(sx + 12.f, my, sx + cw - 12.f, my + 28.f), theme.textSecondary,
                   12.f);
    } else {
      for (size_t i = 0; i < shownAsr; ++i) {
        const auto &m = scanned.asrModels[i];
        bool isCur = (&m == findSelectedModel());
        std::string rowId = "sel_asr_" + std::to_string(i);
        D2D1_RECT_F rowRc = D2D1::RectF(sx + 6.f, my, sx + cw - 6.f, my + 28.f);
        addHit(rowRc, rowId, !isModelLocked);
        if (!isModelLocked && isHover(rowId))
          d2d.fillRR(rowRc, 4.f, theme.surfaceCardHover);
        std::wstring rowLabel = (isCur ? L"● " : L"○ ") + m.displayName + L" · " + m.fileName;
        d2d.drawText(rowLabel, D2D1::RectF(sx + 12.f, my, sx + cw - 72.f, my + 28.f),
                     isModelLocked ? theme.textDisabled : (isCur ? theme.accent : theme.textPrimary), 12.f,
                     isCur ? 600 : 400);
        std::wstring rightTag;
        if (isCur) {
          rightTag = L"已启用";
        } else {
          wchar_t szBuf[32];
          swprintf(szBuf, 32, L"%.1f MiB", (double)m.sizeBytes / (1024.0 * 1024.0));
          rightTag = szBuf;
        }
        d2d.drawText(rightTag, D2D1::RectF(sx + cw - 72.f, my, sx + cw - 12.f, my + 28.f),
                     isModelLocked ? theme.textDisabled : (isCur ? theme.accent : theme.textSecondary), 11.f,
                     isCur ? 500 : 400, 2, !isCur);
        my += 30.f;
      }
    }
    sy += asrCardH + 10.f;

    // Voiceprint Model Card (matching header + divider + 32px content row)
    float vpCardH = 70.f;
    D2D1_RECT_F vpCard = D2D1::RectF(sx, sy, sx + cw, sy + vpCardH);
    d2d.fillRR(vpCard, 6.f, theme.surfaceCard);
    d2d.drawRR(vpCard, 6.f, theme.strokeSubtle, 1.f);
    d2d.drawText(L"声纹识别模型", D2D1::RectF(sx + 12.f, sy + 5.f, sx + cw - 76.f, sy + 28.f), theme.textSecondary,
                 11.f, 500);
    bool hasVp = !scanned.voiceprintModels.empty();
    bool vpReady = hasVp && scanned.voiceprintModels[voiceIndex()].runtimeReady;
    std::wstring vpStatus = vpReady ? L"已就绪" : (hasVp ? L"缺 ORT" : L"未放置");
    d2d.drawText(vpStatus, D2D1::RectF(sx + cw - 72.f, sy + 5.f, sx + cw - 12.f, sy + 28.f),
                 vpReady ? (isModelLocked ? theme.textDisabled : theme.accent) : theme.textDisabled, 11.f, 500, 2);
    d2d.drawLine(sx + 10.f, sy + 30.f, sx + cw - 10.f, sy + 30.f, theme.strokeSubtle, 1.f);

    std::wstring vpName = hasVp ? scanned.voiceprintModels[voiceIndex()].displayName : L"放入声纹 .onnx 后自动识别";
    if (scanned.voiceprintModels.size() > 1) {
      addHit(D2D1::RectF(sx + 8, sy + 34, sx + cw - 72, sy + 64), "next_voice", !isModelLocked);
      vpName = L"切换 › " + vpName;
    }
    d2d.drawText(vpName, D2D1::RectF(sx + 12.f, sy + 34.f, sx + cw - 76.f, sy + 64.f),
                 isModelLocked ? theme.textDisabled : (hasVp ? theme.textPrimary : theme.textSecondary), 12.f);
    if (vpReady) {
      D2D1_RECT_F vpTog = D2D1::RectF(sx + cw - 68.f, sy + 37.f, sx + cw - 10.f, sy + 61.f);
      addHit(vpTog, "btn_toggle_vp", !isModelLocked);
      d2d.fillRR(vpTog, 4.f,
                 (!isModelLocked && isHover("btn_toggle_vp")) ? theme.surfaceCardHover : theme.surfaceBase);
      d2d.drawRR(vpTog, 4.f, (!isModelLocked && cfg.voiceprintEnabled) ? theme.accent : theme.strokeSubtle, 1.f);
      d2d.drawText(cfg.voiceprintEnabled ? L"☑ 启用" : L"☐ 启用", vpTog,
                   isModelLocked ? theme.textDisabled : (cfg.voiceprintEnabled ? theme.accent : theme.textSecondary),
                   11.f, 500, 1);
    }
    sy += vpCardH + 10.f;

    // Refresh + Open models folder buttons (pixel-accurate centered icon + label)
    float bw2 = (cw - 8.f) * 0.5f;
    D2D1_RECT_F refRc = D2D1::RectF(sx, sy, sx + bw2, sy + 32.f);
    D2D1_RECT_F opnRc = D2D1::RectF(sx + bw2 + 8.f, sy, sx + cw, sy + 32.f);
    addHit(refRc, "btn_refresh_models", !isModelLocked);
    addHit(opnRc, "btn_open_models");
    d2d.fillRR(refRc, 5.f,
               (!isModelLocked && isHover("btn_refresh_models")) ? theme.surfaceCardHover : theme.surfaceCard);
    d2d.drawRR(refRc, 5.f, theme.strokeSubtle, 1.f);
    d2d.drawCenteredIconLabel(refRc, "arrow_sync", 14.f, L"刷新列表", 12.f, 400,
                              isModelLocked ? theme.textDisabled : theme.textPrimary, 6.f);
    d2d.fillRR(opnRc, 5.f, isHover("btn_open_models") ? theme.surfaceCardHover : theme.surfaceCard);
    d2d.drawRR(opnRc, 5.f, theme.strokeSubtle, 1.f);
    d2d.drawCenteredIconLabel(opnRc, "folder", 14.f, L"打开目录", 12.f, 400, theme.textPrimary, 6.f);

    // 5) GestureDuo / SnapKit unified 40px Developer Card at bottom of drawer
    float devY = std::max(sy + 48.f, H + drawerMax - drawerScroll - 72.f);
    D2D1_RECT_F aboutRc = D2D1::RectF(sx, devY, sx + cw, devY + 40.f);
    d2d.fillRR(aboutRc, 6.f, theme.surfaceCard);
    d2d.drawRR(aboutRc, 6.f, theme.strokeSubtle, 1.f);
    float divX = sx + cw - 40.f;
    D2D1_RECT_F authorRc = D2D1::RectF(sx, devY, divX, devY + 40.f);
    D2D1_RECT_F ghRc = D2D1::RectF(divX, devY, sx + cw, devY + 40.f);
    addHit(authorRc, "set_author");
    addHit(ghRc, "set_github");
    if (isHover("set_author"))
      d2d.fillRR(D2D1::RectF(sx + 1.f, devY + 1.f, divX - 1.f, devY + 39.f), 5.f, theme.surfaceCardHover);
    if (isHover("set_github"))
      d2d.fillRR(D2D1::RectF(divX + 1.f, devY + 1.f, sx + cw - 1.f, devY + 39.f), 5.f, theme.surfaceCardHover);
    d2d.drawText(L"开发者：圣婴  |  微信：say007go", D2D1::RectF(sx + 10.f, devY, divX - 6.f, devY + 40.f),
                 isHover("set_author") ? theme.textPrimary : theme.textSecondary, 11.2f, 400, 0);
    d2d.drawLine(divX, devY + 8.f, divX, devY + 32.f, theme.strokeSubtle, 1.f);
    d2d.drawGitHub(divX + 20.f, devY + 20.f, 16.f, isHover("set_github") ? theme.accent : theme.textPrimary);

    d2d.drawText(L"Sonance " SONANCE_VERSION L" · 零联网离线",
                 D2D1::RectF(sx, devY + 48.f, sx + cw * 0.6f, devY + 64.f), theme.textDisabled, 10.5f);
    d2d.drawText(L"tinyasr · Apache 2.0", D2D1::RectF(sx + cw * 0.5f, devY + 48.f, sx + cw, devY + 64.f),
                 theme.textDisabled, 10.5f, 400, 2);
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
  if (hr == D2DERR_RECREATE_TARGET)
    d2d.discardTarget();
}

inline std::string App::hitTest(float x, float y) const {
  for (auto it = hits.rbegin(); it != hits.rend(); ++it) {
    if (!it->enabled)
      continue;
    if (x >= it->rc.left && x <= it->rc.right && y >= it->rc.top && y <= it->rc.bottom) {
      return it->id;
    }
  }
  return {};
}
