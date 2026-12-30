#pragma once
#include "core.hpp"
#include "icons.inc"

#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <unordered_map>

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
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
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
  std::unordered_map<std::string, ID2D1PathGeometry *> iconGeos;
  ID2D1PathGeometry *githubGeo = nullptr;

  bool init() {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &factory)))
      return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown **>(&dwFactory)))) {
      return false;
    }
    buildFluentIcons();
    return true;
  }

  std::map<std::tuple<float, int, int, bool, bool>, IDWriteTextFormat *> formats;
  void shutdown() {
    for (auto &entry : formats)
      if (entry.second)
        entry.second->Release();
    formats.clear();
    discardTarget();
    for (auto &kv : iconGeos) {
      if (kv.second)
        kv.second->Release();
    }
    iconGeos.clear();
    if (githubGeo) {
      githubGeo->Release();
      githubGeo = nullptr;
    }
    if (dwFactory) {
      dwFactory->Release();
      dwFactory = nullptr;
    }
    if (factory) {
      factory->Release();
      factory = nullptr;
    }
  }

  bool ensureTarget(HWND hwnd, UINT w, UINT h) {
    if (!factory)
      return false;
    if (!rt) {
      D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE);
      props.dpiX = 96.f;
      props.dpiY = 96.f;
      D2D1_HWND_RENDER_TARGET_PROPERTIES hprops = D2D1::HwndRenderTargetProperties(
          hwnd, D2D1::SizeU(std::max<UINT>(1, w), std::max<UINT>(1, h)), D2D1_PRESENT_OPTIONS_RETAIN_CONTENTS);
      if (FAILED(factory->CreateHwndRenderTarget(props, hprops, &rt)))
        return false;
      rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
      if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &brush))) {
        discardTarget();
        return false;
      }
    }
    return true;
  }

  void resize(UINT w, UINT h) {
    if (rt && w > 0 && h > 0)
      rt->Resize(D2D1::SizeU(w, h));
  }

  void discardTarget() {
    if (brush) {
      brush->Release();
      brush = nullptr;
    }
    if (rt) {
      rt->Release();
      rt = nullptr;
    }
  }

  void fillRR(D2D1_RECT_F rc, float r, D2D1_COLOR_F c) {
    if (!rt || !brush)
      return;
    brush->SetColor(c);
    rt->FillRoundedRectangle(D2D1::RoundedRect(rc, r, r), brush);
  }

  void drawRR(D2D1_RECT_F rc, float r, D2D1_COLOR_F c, float stroke = 1.f) {
    if (!rt || !brush)
      return;
    brush->SetColor(c);
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rc, r, r), brush, stroke);
  }

  void fillRect(D2D1_RECT_F rc, D2D1_COLOR_F c) {
    if (!rt || !brush)
      return;
    brush->SetColor(c);
    rt->FillRectangle(rc, brush);
  }

  void drawLine(float x1, float y1, float x2, float y2, D2D1_COLOR_F c, float w = 1.f) {
    if (!rt || !brush)
      return;
    brush->SetColor(c);
    rt->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), brush, w);
  }

  void fillCircle(float cx, float cy, float r, D2D1_COLOR_F c) {
    if (!rt || !brush)
      return;
    brush->SetColor(c);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush);
  }

  void drawText(const std::wstring &text, D2D1_RECT_F rc, D2D1_COLOR_F color, float size = 12.5f, int weight = 400,
                int hAlign = 0, bool mono = false, bool ellipsis = true) {
    if (!rt || !dwFactory || !brush || text.empty())
      return;
    auto &fmt = formats[std::make_tuple(size, weight, hAlign, mono, ellipsis)];
    if (!fmt) {
      const wchar_t *fontName = mono ? L"Cascadia Mono" : L"Microsoft YaHei UI";
      DWRITE_FONT_WEIGHT w = weight >= 600 ? DWRITE_FONT_WEIGHT_SEMI_BOLD
                                           : (weight >= 500 ? DWRITE_FONT_WEIGHT_MEDIUM : DWRITE_FONT_WEIGHT_NORMAL);
      if (FAILED(dwFactory->CreateTextFormat(fontName, nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &fmt))) {
        return;
      }
      fmt->SetTextAlignment(hAlign == 1
                                ? DWRITE_TEXT_ALIGNMENT_CENTER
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
    }
    brush->SetColor(color);
    rt->DrawText(text.c_str(), (UINT32)text.size(), fmt, rc, brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
  }

  float measureTextWidth(const std::wstring &text, float size = 12.f, int weight = 400, bool mono = false) {
    if (!dwFactory || text.empty())
      return 0.f;
    IDWriteTextFormat *fmt = nullptr;
    const wchar_t *fontName = mono ? L"Cascadia Mono" : L"Microsoft YaHei UI";
    DWRITE_FONT_WEIGHT w = weight >= 600 ? DWRITE_FONT_WEIGHT_SEMI_BOLD
                                         : (weight >= 500 ? DWRITE_FONT_WEIGHT_MEDIUM : DWRITE_FONT_WEIGHT_NORMAL);
    if (FAILED(dwFactory->CreateTextFormat(fontName, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                           size, L"zh-CN", &fmt)) ||
        !fmt) {
      return 0.f;
    }
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    IDWriteTextLayout *layout = nullptr;
    float width = 0.f;
    if (SUCCEEDED(dwFactory->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt, 2000.f, 100.f, &layout)) &&
        layout) {
      DWRITE_TEXT_METRICS m{};
      layout->GetMetrics(&m);
      width = m.widthIncludingTrailingWhitespace;
      layout->Release();
    }
    fmt->Release();
    return width;
  }

  void drawCenteredIconLabel(D2D1_RECT_F rc, const std::string &iconName, float iconSize, const std::wstring &label,
                             float fontSize, int weight, D2D1_COLOR_F color, float gap = 5.5f) {
    float textW = measureTextWidth(label, fontSize, weight, false);
    float totalW = iconSize + gap + textW;
    float startX = (rc.left + rc.right - totalW) * 0.5f;
    float cy = (rc.top + rc.bottom) * 0.5f;
    drawIcon(iconName, startX + iconSize * 0.5f, cy, iconSize, color);
    drawText(label, D2D1::RectF(startX + iconSize + gap, rc.top, startX + totalW + 2.f, rc.bottom), color, fontSize,
             weight, 0, false, false);
  }

  void buildFluentIcons() {
    if (!factory)
      return;
    auto P = [](short x, short y) {
      return D2D1::Point2F((float)x / (256.f * 24.f) - 0.5f, (float)y / (256.f * 24.f) - 0.5f);
    };
    for (int i = 0; i < icons::kCount; ++i) {
      ID2D1PathGeometry *geo = nullptr;
      if (FAILED(factory->CreatePathGeometry(&geo)) || !geo)
        continue;
      ID2D1GeometrySink *sink = nullptr;
      if (SUCCEEDED(geo->Open(&sink)) && sink) {
        const short *p = icons::kAll[i].data;
        bool openFig = false;
        while (*p != 0) {
          short op = *p++;
          if (op == -1) {
            sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
          } else if (op == -2) {
            sink->SetFillMode(D2D1_FILL_MODE_WINDING);
          } else if (op == 1) {
            if (openFig)
              sink->EndFigure(D2D1_FIGURE_END_OPEN);
            short x = *p++, y = *p++;
            sink->BeginFigure(P(x, y), D2D1_FIGURE_BEGIN_FILLED);
            openFig = true;
          } else if (op == 2) {
            short x = *p++, y = *p++;
            sink->AddLine(P(x, y));
          } else if (op == 3) {
            short x1 = *p++, y1 = *p++, x2 = *p++, y2 = *p++, x3 = *p++, y3 = *p++;
            sink->AddBezier(D2D1::BezierSegment(P(x1, y1), P(x2, y2), P(x3, y3)));
          } else if (op == 4) {
            if (openFig) {
              sink->EndFigure(D2D1_FIGURE_END_CLOSED);
              openFig = false;
            }
          }
        }
        if (openFig)
          sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        sink->Release();
      }
      iconGeos[icons::kAll[i].name] = geo;
    }
  }

  void drawIcon(const std::string &name, float cx, float cy, float size, D2D1_COLOR_F color) {
    if (!rt || !brush)
      return;
    auto it = iconGeos.find(name);
    if (it == iconGeos.end() || !it->second)
      return;
    brush->SetColor(color);
    D2D1_MATRIX_3X2_F old{};
    rt->GetTransform(&old);
    rt->SetTransform(D2D1::Matrix3x2F::Scale(size, size) * D2D1::Matrix3x2F::Translation(cx, cy) * old);
    rt->FillGeometry(it->second, brush);
    rt->SetTransform(old);
  }

  // Official 24x24 GitHub Octocat vector path (matching SnapKit & GestureDuo)
  void drawGitHub(float cx, float cy, float size, D2D1_COLOR_F color) {
    if (!rt || !brush || !factory)
      return;
    if (!githubGeo) {
      if (SUCCEEDED(factory->CreatePathGeometry(&githubGeo))) {
        ID2D1GeometrySink *sink = nullptr;
        if (SUCCEEDED(githubGeo->Open(&sink))) {
          auto P = [](float px, float py) { return D2D1::Point2F(px / 24.f - 0.5f, py / 24.f - 0.5f); };
          auto C = [&](float x1, float y1, float x2, float y2, float x3, float y3) {
            sink->AddBezier(D2D1::BezierSegment(P(x1, y1), P(x2, y2), P(x3, y3)));
          };
          sink->SetFillMode(D2D1_FILL_MODE_WINDING);
          sink->BeginFigure(P(12.f, 0.297f), D2D1_FIGURE_BEGIN_FILLED);
          C(5.37f, 0.297f, 0.f, 5.67f, 0.f, 12.297f);
          C(0.f, 17.6f, 3.438f, 22.097f, 8.205f, 23.682f);
          C(8.805f, 23.795f, 9.025f, 23.424f, 9.025f, 23.105f);
          C(9.025f, 22.82f, 9.015f, 22.065f, 9.01f, 21.065f);
          C(5.672f, 21.789f, 4.968f, 19.455f, 4.968f, 19.455f);
          C(4.422f, 18.07f, 3.633f, 17.7f, 3.633f, 17.7f);
          C(2.546f, 16.956f, 3.717f, 16.971f, 3.717f, 16.971f);
          C(4.922f, 17.055f, 5.555f, 18.207f, 5.555f, 18.207f);
          C(6.625f, 20.042f, 8.364f, 19.512f, 9.05f, 19.205f);
          C(9.158f, 18.429f, 9.467f, 17.9f, 9.81f, 17.6f);
          C(7.145f, 17.3f, 4.344f, 16.268f, 4.344f, 11.67f);
          C(4.344f, 10.36f, 4.809f, 9.29f, 5.579f, 8.45f);
          C(5.444f, 8.147f, 5.039f, 6.927f, 5.684f, 5.274f);
          C(5.684f, 5.274f, 6.689f, 4.952f, 8.984f, 6.504f);
          C(9.944f, 6.237f, 10.964f, 6.105f, 11.984f, 6.099f);
          C(13.004f, 6.105f, 14.024f, 6.237f, 14.984f, 6.504f);
          C(17.264f, 4.952f, 18.269f, 5.274f, 18.269f, 5.274f);
          C(18.914f, 6.927f, 18.509f, 8.147f, 18.389f, 8.45f);
          C(19.154f, 9.29f, 19.619f, 10.36f, 19.619f, 11.67f);
          C(19.619f, 16.28f, 16.814f, 17.295f, 14.144f, 17.59f);
          C(14.564f, 17.95f, 14.954f, 18.686f, 14.954f, 19.81f);
          C(14.954f, 21.416f, 14.939f, 22.706f, 14.939f, 23.096f);
          C(14.939f, 23.411f, 15.149f, 23.786f, 15.764f, 23.666f);
          C(20.565f, 22.092f, 24.f, 17.592f, 24.f, 12.297f);
          C(24.f, 5.67f, 18.627f, 0.297f, 12.f, 0.297f);
          sink->EndFigure(D2D1_FIGURE_END_CLOSED);
          sink->Close();
          sink->Release();
        }
      }
    }
    if (!githubGeo)
      return;
    brush->SetColor(color);
    D2D1_MATRIX_3X2_F old{};
    rt->GetTransform(&old);
    rt->SetTransform(D2D1::Matrix3x2F::Scale(size, size) * D2D1::Matrix3x2F::Translation(cx, cy) * old);
    rt->FillGeometry(githubGeo, brush);
    rt->SetTransform(old);
  }
};

} // namespace sonance::ui
