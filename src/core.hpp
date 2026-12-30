#pragma once
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <iomanip>
#include <io.h>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace sonance {

// ── UTF-8 / UTF-16 helpers ──────────────────────────────────────────────────
inline std::wstring utf8ToWide(const std::string &s) {
  if (s.empty())
    return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  if (n <= 0)
    return {};
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

inline std::string wideToUtf8(const std::wstring &w) {
  if (w.empty())
    return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  if (n <= 0)
    return {};
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
}

inline std::wstring getExeDir() {
  wchar_t buf[MAX_PATH * 4]{};
  DWORD len = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
  std::wstring path(buf, len);
  size_t pos = path.find_last_of(L"\\/");
  return (pos == std::wstring::npos) ? L"." : path.substr(0, pos);
}

inline bool fileExistsW(const std::wstring &p) {
  DWORD a = GetFileAttributesW(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

inline bool dirExistsW(const std::wstring &p) {
  DWORD a = GetFileAttributesW(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

inline void ensureDirW(const std::wstring &p) {
  if (p.empty() || dirExistsW(p))
    return;
  size_t pos = p.find_last_of(L"\\/");
  if (pos != std::wstring::npos && pos > 2)
    ensureDirW(p.substr(0, pos));
  CreateDirectoryW(p.c_str(), nullptr);
}

inline uint64_t getFileSizeW(const std::wstring &p) {
  WIN32_FILE_ATTRIBUTE_DATA d{};
  if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d))
    return 0;
  return ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
}

inline std::string readTextFileW(const std::wstring &p) {
  FILE *f = _wfopen(p.c_str(), L"rb");
  if (!f)
    return {};
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  if (sz <= 0) {
    fclose(f);
    return {};
  }
  fseek(f, 0, SEEK_SET);
  std::string out((size_t)sz, '\0');
  size_t rd = fread(out.data(), 1, (size_t)sz, f);
  fclose(f);
  out.resize(rd);
  return out;
}

inline bool writeTextFileAtomicW(const std::wstring &p, const std::string &content, bool replace = true) {
  std::wstring tmp =
      p + L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64()) + L".tmp";
  FILE *f = _wfopen(tmp.c_str(), L"wbx");
  if (!f)
    return false;
  bool ok = content.empty() || fwrite(content.data(), 1, content.size(), f) == content.size();
  if (fflush(f) != 0)
    ok = false;
  if (fclose(f) != 0)
    ok = false;
  if (!ok) {
    DeleteFileW(tmp.c_str());
    return false;
  }
  if (!MoveFileExW(tmp.c_str(), p.c_str(), (replace ? MOVEFILE_REPLACE_EXISTING : 0) | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(tmp.c_str());
    return false;
  }
  return true;
}

inline std::wstring availableStem(const std::wstring &base) {
  auto stem = base;
  for (unsigned i = 2; fileExistsW(stem + L".md") || fileExistsW(stem + L".wav") ||
                       fileExistsW(stem + L".wav.sonance.parts") || fileExistsW(stem + L".sonance.draft");
       ++i)
    stem = base + L" (" + std::to_wstring(i) + L")";
  return stem;
}

inline std::wstring makeTimestampSlug() {
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t buf[64];
  swprintf(buf, 64, L"%04d%02d%02d_%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
  return buf;
}

inline std::string formatTimestamp(double sec) {
  if (sec < 0.0)
    sec = 0.0;
  int total = (int)std::floor(sec + 0.0001);
  int h = total / 3600;
  int m = (total % 3600) / 60;
  int s = total % 60;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "[%02d:%02d:%02d]", h, m, s);
  return buf;
}

inline std::string formatDuration(double sec) {
  if (sec < 0.0)
    sec = 0.0;
  int total = (int)std::floor(sec);
  int h = total / 3600;
  int m = (total % 3600) / 60;
  int s = total % 60;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", h, m, s);
  return buf;
}

// ── Minimal JSON value & parser (RFC 8259 subset sufficient for tinyasr & config) ──
struct Json {
  enum Type { Null, Bool, Number, String, Array, Object } type = Null;
  bool b = false;
  double num = 0.0;
  std::string str;
  std::vector<Json> arr;
  std::map<std::string, Json> obj;

  const Json *get(const std::string &k) const {
    if (type != Object)
      return nullptr;
    auto it = obj.find(k);
    return it == obj.end() ? nullptr : &it->second;
  }
  std::string getStr(const std::string &k, const std::string &fb = "") const {
    const Json *v = get(k);
    return (v && v->type == String) ? v->str : fb;
  }
  double getNum(const std::string &k, double fb = 0.0) const {
    const Json *v = get(k);
    return (v && v->type == Number) ? v->num : fb;
  }
  bool getBool(const std::string &k, bool fb = false) const {
    const Json *v = get(k);
    return (v && v->type == Bool) ? v->b : fb;
  }
};

namespace detail {
inline void appendUtf8(std::string &out, uint32_t cp) {
  if (cp <= 0x7F) {
    out.push_back((char)cp);
  } else if (cp <= 0x7FF) {
    out.push_back((char)(0xC0 | (cp >> 6)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out.push_back((char)(0xE0 | (cp >> 12)));
    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  } else {
    out.push_back((char)(0xF0 | (cp >> 18)));
    out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  }
}

struct JsonParser {
  const char *s;
  size_t n;
  size_t i = 0;

  void skipWs() {
    while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n'))
      ++i;
  }

  bool parseHex4(uint32_t &v) {
    if (i + 4 > n)
      return false;
    v = 0;
    for (int k = 0; k < 4; ++k) {
      char c = s[i++];
      v <<= 4;
      if (c >= '0' && c <= '9')
        v |= (uint32_t)(c - '0');
      else if (c >= 'a' && c <= 'f')
        v |= (uint32_t)(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F')
        v |= (uint32_t)(c - 'A' + 10);
      else
        return false;
    }
    return true;
  }

  bool parseString(std::string &out) {
    if (i >= n || s[i] != '"')
      return false;
    ++i;
    out.clear();
    while (i < n) {
      char c = s[i++];
      if (c == '"')
        return true;
      if (c == '\\') {
        if (i >= n)
          return false;
        char e = s[i++];
        switch (e) {
        case '"':
          out.push_back('"');
          break;
        case '\\':
          out.push_back('\\');
          break;
        case '/':
          out.push_back('/');
          break;
        case 'b':
          out.push_back('\b');
          break;
        case 'f':
          out.push_back('\f');
          break;
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 't':
          out.push_back('\t');
          break;
        case 'u': {
          uint32_t cp = 0;
          if (!parseHex4(cp))
            return false;
          if (cp >= 0xD800 && cp <= 0xDBFF && i + 2 <= n && s[i] == '\\' && s[i + 1] == 'u') {
            i += 2;
            uint32_t lo = 0;
            if (!parseHex4(lo) || lo < 0xDC00 || lo > 0xDFFF)
              return false;
            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
          }
          if (cp >= 0xD800 && cp <= 0xDFFF)
            return false;
          appendUtf8(out, cp);
          break;
        }
        default:
          out.push_back(e);
          break;
        }
      } else {
        out.push_back(c);
      }
    }
    return false;
  }

  bool parseValue(Json &v) {
    skipWs();
    if (i >= n)
      return false;
    char c = s[i];
    if (c == '"') {
      v.type = Json::String;
      return parseString(v.str);
    }
    if (c == '{') {
      ++i;
      v.type = Json::Object;
      skipWs();
      if (i < n && s[i] == '}') {
        ++i;
        return true;
      }
      while (i < n) {
        skipWs();
        std::string key;
        if (!parseString(key))
          return false;
        skipWs();
        if (i >= n || s[i] != ':')
          return false;
        ++i;
        Json val;
        if (!parseValue(val))
          return false;
        v.obj[std::move(key)] = std::move(val);
        skipWs();
        if (i < n && s[i] == ',') {
          ++i;
          continue;
        }
        if (i < n && s[i] == '}') {
          ++i;
          return true;
        }
        return false;
      }
      return false;
    }
    if (c == '[') {
      ++i;
      v.type = Json::Array;
      skipWs();
      if (i < n && s[i] == ']') {
        ++i;
        return true;
      }
      while (i < n) {
        Json elem;
        if (!parseValue(elem))
          return false;
        v.arr.push_back(std::move(elem));
        skipWs();
        if (i < n && s[i] == ',') {
          ++i;
          continue;
        }
        if (i < n && s[i] == ']') {
          ++i;
          return true;
        }
        return false;
      }
      return false;
    }
    if (c == 't' && i + 4 <= n && std::memcmp(s + i, "true", 4) == 0) {
      i += 4;
      v.type = Json::Bool;
      v.b = true;
      return true;
    }
    if (c == 'f' && i + 5 <= n && std::memcmp(s + i, "false", 5) == 0) {
      i += 5;
      v.type = Json::Bool;
      v.b = false;
      return true;
    }
    if (c == 'n' && i + 4 <= n && std::memcmp(s + i, "null", 4) == 0) {
      i += 4;
      v.type = Json::Null;
      return true;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      char *end = nullptr;
      v.num = std::strtod(s + i, &end);
      if (end == s + i)
        return false;
      i = (size_t)(end - s);
      v.type = Json::Number;
      return true;
    }
    return false;
  }
};
} // namespace detail

inline bool parseJson(const std::string &text, Json &out) {
  detail::JsonParser p{text.data(), text.size(), 0};
  if (!p.parseValue(out))
    return false;
  p.skipWs();
  return p.i == text.size();
}

inline std::string jsonEscape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (c < 0x20) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
        out += buf;
      } else {
        out.push_back((char)c);
      }
    }
  }
  return out;
}

// ── App Config (UTF-8 JSON beside Sonance.exe) ──────────────────────────────
enum class AudioSource { SystemOnly = 0, SystemAndMic = 1, MicOnly = 2 };

struct AppConfig {
  std::string theme = "system"; // "system" | "light" | "dark"
  uint32_t hotkeyMod = MOD_CONTROL | MOD_ALT;
  uint32_t hotkeyVk = 'R';
  AudioSource source = AudioSource::SystemOnly;
  bool micDenoise = true;
  bool voiceprintEnabled = false;
  std::string lang = "zh", modelFile, voiceFile;
  std::string saveDir; // empty -> <exeDir>\recordings

  std::wstring resolvedSaveDir(const std::wstring &exeDir) const {
    if (saveDir.empty())
      return exeDir + L"\\recordings";
    return utf8ToWide(saveDir);
  }

  static AppConfig load(const std::wstring &path) {
    AppConfig c;
    std::string raw = readTextFileW(path);
    Json root;
    if (raw.empty() || !parseJson(raw, root) || root.type != Json::Object)
      return c;
    std::string th = root.getStr("theme", "system");
    if (th == "system" || th == "light" || th == "dark")
      c.theme = th;
    double mod = root.getNum("hotkey_mod", c.hotkeyMod), key = root.getNum("hotkey_vk", c.hotkeyVk);
    if (mod >= 1 && mod <= 7 && std::floor(mod) == mod && key >= 8 && key <= 254 && std::floor(key) == key &&
        !(key >= 16 && key <= 18) && !(key >= 160 && key <= 165) && key != VK_LWIN && key != VK_RWIN &&
        key != VK_F12) {
      c.hotkeyMod = uint32_t(mod);
      c.hotkeyVk = uint32_t(key);
    }
    double src = root.getNum("source", 0);
    if (src >= 0 && src <= 2 && std::floor(src) == src)
      c.source = AudioSource(int(src));
    c.voiceFile = root.getStr("voice_file", "");
    c.micDenoise = root.getBool("mic_denoise", true);
    c.voiceprintEnabled = root.getBool("voiceprint_enabled", false);
    c.modelFile = root.getStr("model_file", "");
    c.lang = root.getStr("lang", "zh");
    c.saveDir = root.getStr("save_dir", "");
    return c;
  }

  bool save(const std::wstring &path) const {
    std::ostringstream oss;
    oss << "{\n"
        << "  \"theme\": \"" << jsonEscape(theme) << "\",\n"
        << "  \"hotkey_mod\": " << hotkeyMod << ",\n"
        << "  \"hotkey_vk\": " << hotkeyVk << ",\n"
        << "  \"source\": " << (int)source << ",\n"
        << "  \"mic_denoise\": " << (micDenoise ? "true" : "false") << ",\n"
        << "  \"voiceprint_enabled\": " << (voiceprintEnabled ? "true" : "false") << ",\n"
        << "  \"voice_file\": \"" << jsonEscape(voiceFile) << "\",\n"
        << "  \"model_file\": \"" << jsonEscape(modelFile) << "\",\n"
        << "  \"lang\": \"" << jsonEscape(lang) << "\",\n"
        << "  \"save_dir\": \"" << jsonEscape(saveDir) << "\"\n"
        << "}\n";
    return writeTextFileAtomicW(path, oss.str());
  }
};

inline std::wstring formatHotkey(uint32_t mod, uint32_t vk) {
  std::wstring s;
  if (mod & MOD_CONTROL)
    s += L"Ctrl+";
  if (mod & MOD_ALT)
    s += L"Alt+";
  if (mod & MOD_SHIFT)
    s += L"Shift+";
  if (mod & MOD_WIN)
    s += L"Win+";
  if (vk >= 'A' && vk <= 'Z') {
    s.push_back((wchar_t)vk);
  } else if (vk >= '0' && vk <= '9') {
    s.push_back((wchar_t)vk);
  } else if (vk >= VK_F1 && vk <= VK_F12) {
    s += L"F" + std::to_wstring(vk - VK_F1 + 1);
  } else {
    s += L"Key" + std::to_wstring(vk);
  }
  return s;
}

// ── Streaming 16 kHz Mono 16-bit PCM WAV Writer (zero RAM buffering) ────────
// Only repair Sonance's fixed PCM layout when an interrupted recording left a marker.
inline bool recoverRecording(const std::wstring &wav) {
  auto marker = wav + L".sonance.pending";
  if (readTextFileW(marker) != "Sonance PCM16")
    return false;
  auto len = getFileSizeW(wav);
  if (len < 44 || len - 8 > UINT32_MAX)
    return false;
  uint64_t validLen = len - (len % 2);
  FILE *f = _wfopen(wav.c_str(), L"r+b");
  if (!f)
    return false;
  unsigned char h[44]{};
  const unsigned char fmt[] = {16, 0, 0, 0, 1, 0, 1, 0, 128, 62, 0, 0, 0, 125, 0, 0, 2, 0, 16, 0};
  bool ok = fread(h, 1, 44, f) == 44 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVEfmt ", 8) &&
            !memcmp(h + 16, fmt, sizeof fmt) && !memcmp(h + 36, "data", 4);
  uint32_t riff = uint32_t(validLen - 8), data = uint32_t(validLen - 44);
  if (ok)
    ok = !fseek(f, 4, SEEK_SET) && fwrite(&riff, 4, 1, f) == 1 && !fseek(f, 40, SEEK_SET) &&
         fwrite(&data, 4, 1, f) == 1 && (validLen == len || _chsize_s(_fileno(f), (long long)validLen) == 0);
  if (fclose(f))
    ok = false;
  if (ok)
    DeleteFileW(marker.c_str());
  return ok;
}

class WavWriter {
public:
  ~WavWriter() { close(); }

  bool open(const std::wstring &path, uint32_t sampleRate = 16000) {
    close();
    failed_ = false;
    file_ = _wfopen(path.c_str(), L"wbx");
    if (!file_)
      return false;
    sampleRate_ = sampleRate;
    dataBytes_ = 0;
    checkpointBytes_ = 0;
    if (!checkpoint()) {
      close();
      return false;
    }
    marker_ = path + L".sonance.pending";
    if (!writeTextFileAtomicW(marker_, "Sonance PCM16", false)) {
      marker_.clear();
      close();
      DeleteFileW(path.c_str());
      return false;
    }
    return true;
  }

  bool writeFloat(const float *samples, size_t count) {
    if (!file_ || failed_ || !samples)
      return false;
    if (count > (UINT32_MAX - 36 - dataBytes_) / 2) {
      failed_ = true;
      return false;
    }
    buf_.resize(count);
    for (size_t i = 0; i < count; ++i) {
      float x = std::clamp(samples[i], -1.0f, 1.0f);
      buf_[i] = (int16_t)std::lrintf(x * 32767.0f);
    }
    size_t written = fwrite(buf_.data(), sizeof(int16_t), count, file_);
    dataBytes_ += (uint32_t)(written * sizeof(int16_t));
    if (written != count)
      failed_ = true;
    if (!failed_ && dataBytes_ - checkpointBytes_ >= sampleRate_ * 10)
      checkpoint();
    return !failed_;
  }

  bool checkpoint() {
    if (!file_ || fflush(file_) || _fseeki64(file_, 0, SEEK_SET))
      return !(failed_ = true);
    writeHeader(dataBytes_);
    if (ferror(file_) || fflush(file_) || _fseeki64(file_, 0, SEEK_END))
      return !(failed_ = true);
    checkpointBytes_ = dataBytes_;
    return true;
  }

  bool close() {
    if (file_) {
      checkpoint();
      if (fclose(file_))
        failed_ = true;
      file_ = nullptr;
      if (!failed_ && !marker_.empty())
        DeleteFileW(marker_.c_str());
      marker_.clear();
    }
    return !failed_;
  }

  bool isOpen() const { return file_ != nullptr; }
  uint32_t dataBytes() const { return dataBytes_; }

private:
  void writeHeader(uint32_t dataSize) {
    uint32_t riffSize = 36 + dataSize;
    uint16_t audioFormat = 1;
    uint16_t numChannels = 1;
    uint32_t byteRate = sampleRate_ * 2;
    uint16_t blockAlign = 2;
    uint16_t bitsPerSample = 16;
    uint32_t fmtSize = 16;
    fwrite("RIFF", 1, 4, file_);
    fwrite(&riffSize, 4, 1, file_);
    fwrite("WAVEfmt ", 1, 8, file_);
    fwrite(&fmtSize, 4, 1, file_);
    fwrite(&audioFormat, 2, 1, file_);
    fwrite(&numChannels, 2, 1, file_);
    fwrite(&sampleRate_, 4, 1, file_);
    fwrite(&byteRate, 4, 1, file_);
    fwrite(&blockAlign, 2, 1, file_);
    fwrite(&bitsPerSample, 2, 1, file_);
    fwrite("data", 1, 4, file_);
    fwrite(&dataSize, 4, 1, file_);
  }

  FILE *file_ = nullptr;
  uint32_t sampleRate_ = 16000;
  std::wstring marker_;
  bool failed_ = false;
  uint32_t checkpointBytes_ = 0;
  uint32_t dataBytes_ = 0;
  std::vector<int16_t> buf_;
};

// ── Transcript Word & Paragraph Formatter ───────────────────────────────────
// 16 kHz PCM: accept at most 150 ms AND at most 10% missing at EOF.
inline bool usableVoiceWindow(size_t requested, size_t actual) {
  return requested <= 192000 && actual >= 6400 && actual <= requested && requested - actual <= 2400 &&
         (requested - actual) * 10 <= requested;
}

struct TimedWord {
  std::string text;
  double start = 0.0;
  double end = 0.0;
  bool join = false;
  int speakerId = 0; // 0 = unassigned, 1..N = 说话人 1..N
};

inline bool isCjkLeading(const std::string &t) {
  if (t.empty())
    return false;
  unsigned char c = (unsigned char)t[0];
  return c >= 0x80; // UTF-8 multibyte (CJK / Chinese punctuation)
}

inline bool isNoSpaceBefore(const std::string &t) {
  if (t.empty())
    return true;
  char c = t[0];
  return c == ',' || c == '.' || c == '!' || c == '?' || c == ';' || c == ':' || c == ')' || c == ']' || c == '\n' ||
         isCjkLeading(t);
}

inline std::string wordsToPlainText(const std::vector<TimedWord> &words) {
  std::string out;
  bool lastCjk = false;
  for (size_t i = 0; i < words.size(); ++i) {
    const auto &w = words[i];
    if (w.text.empty())
      continue;
    if (w.text == "\n" || w.text == "\n\n") {
      out += w.text;
      lastCjk = true;
      continue;
    }
    bool curCjk = isCjkLeading(w.text);
    if (!out.empty() && out.back() != '\n' && !w.join && !isNoSpaceBefore(w.text) && !(lastCjk && curCjk)) {
      out.push_back(' ');
    }
    out += w.text;
    lastCjk = curCjk;
  }
  return out;
}

inline bool endsParagraph(const std::string &t, size_t n) {
  return n >= 160 || (n >= 45 && (t.find("。") != std::string::npos || t.find("！") != std::string::npos ||
                                  t.find("？") != std::string::npos ||
                                  (!t.empty() && (t.back() == '.' || t.back() == '!' || t.back() == '?'))));
}

inline std::string wordsToMarkdown(const std::vector<TimedWord> &words) {
  if (words.empty())
    return {};
  std::ostringstream oss;
  std::vector<TimedWord> para;
  double paraStart = -1.0;
  int paraSpeaker = 0;

  auto flushPara = [&]() {
    if (para.empty())
      return;
    std::string text = wordsToPlainText(para);
    while (!text.empty() && (text.front() == ' ' || text.front() == '\n'))
      text.erase(text.begin());
    while (!text.empty() && (text.back() == ' ' || text.back() == '\n'))
      text.pop_back();
    if (!text.empty()) {
      oss << formatTimestamp(paraStart >= 0.0 ? paraStart : 0.0) << " ";
      if (paraSpeaker > 0)
        oss << "[说话人 " << paraSpeaker << "] ";
      oss << text << "\n\n";
    }
    para.clear();
    paraStart = -1.0;
    paraSpeaker = 0;
  };

  for (const auto &w : words) {
    if (w.text == "\n\n" || w.text == "\n") {
      flushPara();
      continue;
    }
    if (!para.empty() && w.speakerId != paraSpeaker) {
      flushPara();
    }
    if (para.empty()) {
      paraStart = w.start;
      paraSpeaker = w.speakerId;
    } else if (paraSpeaker == 0 && w.speakerId > 0) {
      paraSpeaker = w.speakerId;
    }
    para.push_back(w);
    if (endsParagraph(w.text, para.size())) {
      flushPara();
    }
  }
  flushPara();
  std::string res = oss.str();
  while (res.size() >= 2 && res.back() == '\n' && res[res.size() - 2] == '\n')
    res.pop_back();
  return res;
}

} // namespace sonance
