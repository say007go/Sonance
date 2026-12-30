#pragma once
// App implementation. Included after the class definition.
inline void App::updateEditScrollbar() {
  if (!editHwnd)
    return;
  RECT rc{};
  GetClientRect(editHwnd, &rc);
  int lineCount = (int)SendMessageW(editHwnd, EM_GETLINECOUNT, 0, 0);
  int lineH = std::max(14, (int)std::lround(19.f * dpiScale));
  int visibleLines = std::max(1, (int)((rc.bottom - rc.top) / lineH));
  ShowScrollBar(editHwnd, SB_VERT, lineCount > visibleLines ? TRUE : FALSE);
}

inline void App::syncEditTextFromWords(bool scrollToEnd) {
  if (!editHwnd)
    return;
  const bool streaming = state == AppState::Recording || state == AppState::Paused;
  std::vector<TimedWord> words;
  size_t committed = 0;
  {
    std::lock_guard<std::mutex> lock(dataMtx);
    if (!streaming || drawnRevision != wordRevision || frozenWords > committedWords.size()) {
      frozenWords = frozenChars = 0;
      drawnRevision = wordRevision;
    }
    words.assign(committedWords.begin() + frozenWords, committedWords.end());
    committed = words.size();
    if (streaming)
      words.insert(words.end(), liveOpenWords.begin(), liveOpenWords.end());
  }
  size_t freeze = 0;
  if (streaming)
    for (size_t i = 0; i < committed; ++i) {
      auto &text = words[i].text;
      if (text == "\n" || text == "\n\n" || endsParagraph(text, i + 1 - freeze))
        freeze = i + 1;
    }
  auto format = [](const std::vector<TimedWord> &part) {
    std::string crlf;
    for (char c : wordsToMarkdown(part)) {
      if (c == '\n')
        crlf += "\r\n";
      else if (c != '\r')
        crlf += c;
    }
    return utf8ToWide(crlf);
  };
  size_t start = frozenChars;
  std::wstring w;
  if (freeze) {
    w = format({words.begin(), words.begin() + freeze});
    if (!w.empty() && start)
      w.insert(0, L"\r\n");
    frozenChars += w.size();
    frozenWords += freeze;
  }
  auto tail = format({words.begin() + freeze, words.end()});
  if (frozenChars && !tail.empty())
    w += L"\r\n";
  w += tail;
  if (rendered.size() == start + w.size() && rendered.compare(start, w.size(), w) == 0)
    return;
  DWORD first = 0, last = 0;
  SendMessageW(editHwnd, EM_GETSEL, (WPARAM)&first, (LPARAM)&last);
  int top = (int)SendMessageW(editHwnd, EM_GETFIRSTVISIBLELINE, 0, 0);
  SCROLLINFO scroll{sizeof(SCROLLINFO), SIF_ALL};
  bool atBottom = !GetScrollInfo(editHwnd, SB_VERT, &scroll) || scroll.nPos + (int)scroll.nPage >= scroll.nMax;
  autoScroll = atBottom && first == last;
  if (first == last && GetFocus() == editHwnd && first < rendered.size() && !rendered.empty())
    autoScroll = false;
  size_t prefix = 0;
  while (prefix < w.size() && start + prefix < rendered.size() && rendered[start + prefix] == w[prefix])
    ++prefix;
  if (prefix && (rendered[start + prefix - 1] == L'\r' || IS_HIGH_SURROGATE(rendered[start + prefix - 1])))
    --prefix;
  SendMessageW(editHwnd, WM_SETREDRAW, FALSE, 0);
  SendMessageW(editHwnd, EM_SETSEL, start + prefix, -1);
  SendMessageW(editHwnd, EM_REPLACESEL, FALSE, (LPARAM)(w.c_str() + prefix));
  rendered.replace(start, std::wstring::npos, w);
  if (!autoScroll) {
    SendMessageW(editHwnd, EM_SETSEL, first, last);
    int now = (int)SendMessageW(editHwnd, EM_GETFIRSTVISIBLELINE, 0, 0);
    SendMessageW(editHwnd, EM_LINESCROLL, 0, top - now);
  }
  SendMessageW(editHwnd, WM_SETREDRAW, TRUE, 0);
  updateEditVisibility();
  InvalidateRect(editHwnd, nullptr, TRUE);
  dirty = draftChanged = !rendered.empty();
  updateEditScrollbar();
  if (scrollToEnd && autoScroll) {
    int len = GetWindowTextLengthW(editHwnd);
    SendMessageW(editHwnd, EM_SETSEL, (WPARAM)len, (LPARAM)len);
    SendMessageW(editHwnd, EM_SCROLLCARET, 0, 0);
  }
}

inline std::wstring App::readEditTextW() const {
  if (!editHwnd)
    return {};
  int len = GetWindowTextLengthW(editHwnd);
  if (len <= 0)
    return {};
  std::wstring w((size_t)len + 1, L'\0');
  GetWindowTextW(editHwnd, w.data(), len + 1);
  w.resize((size_t)len);
  return w;
}
