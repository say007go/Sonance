#pragma once
#include "core.hpp"

#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>

namespace sonance::ui {

struct Theme {
  bool dark = false;
  D2D1_COLOR_F surfaceBase;
  D2D1_COLOR_F surfaceCard;
  D2D1_COLOR_F surfaceCardHover;
  D2D1_COLOR_F surfaceCardActive;
  D2D1_COLOR_F surfaceInput;
  D2D1_COLOR_F surfaceLive;
  D2D1_COLOR_F surfaceToast;
  D2D1_COLOR_F strokeSubtle;
  D2D1_COLOR_F strokeStrong;
  D2D1_COLOR_F textPrimary;
  D2D1_COLOR_F textSecondary;
  D2D1_COLOR_F textDisabled;
  D2D1_COLOR_F accent;
  D2D1_COLOR_F accentHover;
  D2D1_COLOR_F accentSoft;
  D2D1_COLOR_F accentText;
  D2D1_COLOR_F danger;
  D2D1_COLOR_F dangerHover;
  D2D1_COLOR_F dangerSoft;
  D2D1_COLOR_F dangerText;
  D2D1_COLOR_F success;
};

inline D2D1_COLOR_F rgba(uint8_t r, uint8_t g, uint8_t b, float a = 1.f) {
  return D2D1::ColorF(r / 255.f, g / 255.f, b / 255.f, a);
}

inline Theme makeTheme(bool dark) {
  Theme t{};
  t.dark = dark;
  if (!dark) {
    t.surfaceBase = rgba(243, 243, 243, 1.0f);
    t.surfaceCard = rgba(255, 255, 255, 1.0f);
    t.surfaceCardHover = rgba(250, 250, 250, 1.0f);
    t.surfaceCardActive = rgba(238, 238, 238, 1.0f);
    t.surfaceInput = rgba(255, 255, 255, 1.0f);
    t.surfaceLive = rgba(248, 250, 252, 1.0f);
    t.surfaceToast = rgba(252, 252, 252, 0.98f);
    t.strokeSubtle = rgba(0, 0, 0, 0.08f);
    t.strokeStrong = rgba(0, 0, 0, 0.16f);
    t.textPrimary = rgba(0, 0, 0, 0.895f);
    t.textSecondary = rgba(0, 0, 0, 0.606f);
    t.textDisabled = rgba(0, 0, 0, 0.36f);
    t.accent = rgba(0, 95, 184, 1.0f);
    t.accentHover = rgba(0, 84, 166, 1.0f);
    t.accentSoft = rgba(0, 95, 184, 0.10f);
    t.accentText = rgba(255, 255, 255, 1.0f);
    t.danger = rgba(196, 43, 28, 1.0f);
    t.dangerHover = rgba(169, 36, 23, 1.0f);
    t.dangerSoft = rgba(196, 43, 28, 0.10f);
    t.dangerText = rgba(255, 255, 255, 1.0f);
    t.success = rgba(16, 124, 16, 1.0f);
  } else {
    t.surfaceBase = rgba(32, 32, 32, 1.0f);
    t.surfaceCard = rgba(43, 43, 43, 1.0f);
    t.surfaceCardHover = rgba(52, 52, 52, 1.0f);
    t.surfaceCardActive = rgba(37, 37, 37, 1.0f);
    t.surfaceInput = rgba(38, 38, 38, 1.0f);
    t.surfaceLive = rgba(36, 40, 46, 1.0f);
    t.surfaceToast = rgba(48, 48, 48, 0.98f);
    t.strokeSubtle = rgba(255, 255, 255, 0.08f);
    t.strokeStrong = rgba(255, 255, 255, 0.16f);
    t.textPrimary = rgba(255, 255, 255, 0.96f);
    t.textSecondary = rgba(255, 255, 255, 0.66f);
    t.textDisabled = rgba(255, 255, 255, 0.36f);
    t.accent = rgba(96, 205, 255, 1.0f);
    t.accentHover = rgba(119, 212, 255, 1.0f);
    t.accentSoft = rgba(96, 205, 255, 0.14f);
    t.accentText = rgba(0, 0, 0, 1.0f);
    t.danger = rgba(255, 153, 164, 1.0f);
    t.dangerHover = rgba(255, 176, 185, 1.0f);
    t.dangerSoft = rgba(255, 153, 164, 0.14f);
    t.dangerText = rgba(26, 6, 8, 1.0f);
    t.success = rgba(108, 203, 95, 1.0f);
  }
  return t;
}

inline bool isSystemDarkTheme() {
  DWORD val = 1;
  DWORD sz = sizeof(val);
  if (RegGetValueW(HKEY_CURRENT_USER,
                   L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                   L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
    return val == 0;
  }
  return false;
}

struct HitItem {
  D2D1_RECT_F rc;
  std::string id;
  bool enabled = true;
};

class D2DRenderer {
public:
  ID2D1Factory *factory = nullptr;
  IDWriteFactory *dwFactory = nullptr;
  ID2D1HwndRenderTarget *rt = nullptr;
  ID2D1SolidColorBrush *brush = nullptr;

  bool init() {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &factory))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown **>(&dwFactory)))) {
      return false;
    }
    return true;
  }

  void shutdown() {
    discardTarget();
    if (dwFactory) { dwFactory->Release(); dwFactory = nullptr; }
    if (factory) { factory->Release(); factory = nullptr; }
  }

  bool ensureTarget(HWND hwnd, UINT w, UINT h) {
    if (!factory) return false;
    if (!rt) {
      D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE);
      props.dpiX = 96.f;
      props.dpiY = 96.f;
      D2D1_HWND_RENDER_TARGET_PROPERTIES hprops =
          D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(std::max<UINT>(1, w), std::max<UINT>(1, h)));
      if (FAILED(factory->CreateHwndRenderTarget(props, hprops, &rt))) return false;
      rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
      if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &brush))) {
        discardTarget();
        return false;
      }
    }
    return true;
  }

  void resize(UINT w, UINT h) {
    if (rt && w > 0 && h > 0) rt->Resize(D2D1::SizeU(w, h));
  }

  void discardTarget() {
    if (brush) { brush->Release(); brush = nullptr; }
    if (rt) { rt->Release(); rt = nullptr; }
  }

  void fillRR(D2D1_RECT_F rc, float r, D2D1_COLOR_F c) {
    if (!rt || !brush) return;
    brush->SetColor(c);
    rt->FillRoundedRectangle(D2D1::RoundedRect(rc, r, r), brush);
  }

  void drawRR(D2D1_RECT_F rc, float r, D2D1_COLOR_F c, float stroke = 1.f) {
    if (!rt || !brush) return;
    brush->SetColor(c);
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rc, r, r), brush, stroke);
  }

  void fillRect(D2D1_RECT_F rc, D2D1_COLOR_F c) {
    if (!rt || !brush) return;
    brush->SetColor(c);
    rt->FillRectangle(rc, brush);
  }

  void drawLine(float x1, float y1, float x2, float y2, D2D1_COLOR_F c, float w = 1.f) {
    if (!rt || !brush) return;
    brush->SetColor(c);
    rt->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), brush, w);
  }

  void fillCircle(float cx, float cy, float r, D2D1_COLOR_F c) {
    if (!rt || !brush) return;
    brush->SetColor(c);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush);
  }

  void drawText(const std::wstring &text, D2D1_RECT_F rc, D2D1_COLOR_F color,
                float size = 12.5f, int weight = 400, int hAlign = 0, bool mono = false,
                bool ellipsis = true) {
    if (!rt || !dwFactory || !brush || text.empty()) return;
    IDWriteTextFormat *fmt = nullptr;
    const wchar_t *fontName = mono ? L"Cascadia Mono" : L"Microsoft YaHei UI";
    DWRITE_FONT_WEIGHT w = weight >= 600 ? DWRITE_FONT_WEIGHT_SEMI_BOLD
                         : (weight >= 500 ? DWRITE_FONT_WEIGHT_MEDIUM : DWRITE_FONT_WEIGHT_NORMAL);
    if (FAILED(dwFactory->CreateTextFormat(fontName, nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                           DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &fmt))) {
      return;
    }
    fmt->SetTextAlignment(hAlign == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER
                        : (hAlign == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING));
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fmt->SetWordWrapping(ellipsis ? DWRITE_WORD_WRAPPING_NO_WRAP : DWRITE_WORD_WRAPPING_WRAP);
    if (ellipsis) {
      IDWriteInlineObject *trim = nullptr;
      if (SUCCEEDED(dwFactory->CreateEllipsisTrimmingSign(fmt, &trim)) && trim) {
        DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        fmt->SetTrimming(&tr, trim);
        trim->Release();
      }
    }
    brush->SetColor(color);
    rt->DrawText(text.c_str(), (UINT32)text.size(), fmt, rc, brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    fmt->Release();
  }

  // Standard Fluent Gear Icon (unmistakably Settings, not a sun)
  void drawGear(float cx, float cy, float r, D2D1_COLOR_F color) {
    if (!rt || !brush) return;
    brush->SetColor(color);
    // Outer toothed ring (6 teeth + solid ring)
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.62f, r * 0.62f), brush, r * 0.30f);
    for (int i = 0; i < 6; ++i) {
      float ang = i * 3.14159265f / 3.0f;
      float x1 = cx + std::cos(ang) * r * 0.72f;
      float y1 = cy + std::sin(ang) * r * 0.72f;
      float x2 = cx + std::cos(ang) * r * 1.02f;
      float y2 = cy + std::sin(ang) * r * 1.02f;
      rt->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), brush, r * 0.36f);
    }
  }

  // Crisp Upload / Import Audio Icon
  void drawImportIcon(float cx, float cy, float s, D2D1_COLOR_F color) {
    if (!rt || !brush) return;
    brush->SetColor(color);
    float h = s * 0.5f;
    rt->DrawLine(D2D1::Point2F(cx, cy + h * 0.35f), D2D1::Point2F(cx, cy - h * 0.75f), brush, 1.5f);
    rt->DrawLine(D2D1::Point2F(cx - h * 0.55f, cy - h * 0.25f), D2D1::Point2F(cx, cy - h * 0.78f), brush, 1.5f);
    rt->DrawLine(D2D1::Point2F(cx + h * 0.55f, cy - h * 0.25f), D2D1::Point2F(cx, cy - h * 0.78f), brush, 1.5f);
    rt->DrawLine(D2D1::Point2F(cx - h * 0.8f, cy + h * 0.75f), D2D1::Point2F(cx + h * 0.8f, cy + h * 0.75f), brush, 1.5f);
    rt->DrawLine(D2D1::Point2F(cx - h * 0.8f, cy + h * 0.35f), D2D1::Point2F(cx - h * 0.8f, cy + h * 0.75f), brush, 1.5f);
    rt->DrawLine(D2D1::Point2F(cx + h * 0.8f, cy + h * 0.35f), D2D1::Point2F(cx + h * 0.8f, cy + h * 0.75f), brush, 1.5f);
  }

  // GitHub Octocat mark (minimal geometric silhouette matching SnapKit/GestureDuo)
  void drawGitHub(float cx, float cy, float size, D2D1_COLOR_F color) {
    if (!rt || !brush) return;
    brush->SetColor(color);
    float r = size * 0.48f;
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush, 1.6f);
    // Simplified clean inner cat silhouette (head + ears + body)
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - r * 0.05f), r * 0.46f, r * 0.38f), brush);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - r * 0.30f, cy - r * 0.40f), r * 0.16f, r * 0.18f), brush);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + r * 0.30f, cy - r * 0.40f), r * 0.16f, r * 0.18f), brush);
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - r * 0.28f, cy + r * 0.25f, cx + r * 0.28f, cy + r * 0.92f), 2.f, 2.f), brush);
  }
};

} // namespace sonance::ui
