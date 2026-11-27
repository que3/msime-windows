#pragma once

// 条形悬浮工具栏的可复用绘制件：按钮、拖动条、分隔线，以及按钮规格与工厂。
// FloatingToolbarPresenter（真实工具栏）与离屏自检渲染共用这一份，保证两边画的是同一个东西。
#include "msimeui/Controls.h"
#include "msimeui/DeviceResources.h"
#include "msimeui/Layout.h"
#include "msimeui/Window.h"

#include <d2d1.h>
#include <functional>
#include <memory>
#include <string>

// 图标字体缺字时退回文字：Segoe Fluent Icons 只在 Win11 有，Win10 的 Segoe MDL2 Assets 也可能缺某些码点，
// DirectWrite 会悄悄替换字体画成方框，所以每个图标都带一个文字回退。
struct ToolbarIcon
{
    wchar_t codepoint;
    const wchar_t *fallbackText;
};

inline constexpr ToolbarIcon kIconCn = {0xE982, L"中"};
inline constexpr ToolbarIcon kIconEn = {0xE983, L"英"};
inline constexpr ToolbarIcon kIconHalfWidth = {0xEC46, L"半"};
inline constexpr ToolbarIcon kIconFullWidth = {0xF138, L"全"};
inline constexpr ToolbarIcon kIconPuncEn = {0xF110, L","};
inline constexpr ToolbarIcon kIconPuncCn = {0xF111, L"。"};
// 语音输入：麦克风字形（Segoe MDL2/Fluent 的 U+E720），缺字时回退「麦」。
inline constexpr ToolbarIcon kIconMic = {0xE720, L"麦"};
inline constexpr ToolbarIcon kIconKeyboard = {0xE765, L"键"};
inline constexpr ToolbarIcon kIconSettings = {0xE713, L"设"};

// 工具栏上一个图标按钮。除了原有的字形/文字、悬停与点击外，支持「点亮」状态：
// 点亮时在按钮框内画一个圆角底（active 底色），图标/文字改用 activeIcon 色；breathing 时底色缓慢呼吸。
class ToolbarIconButton : public msimeui::Visual
{
  public:
    using ClickHandler = std::function<void()>;

    ToolbarIconButton(wchar_t glyph, std::wstring glyphFamily, std::wstring text, float width, float height);

    // 皮肤单独指定的图标字号，不跟按钮框走。
    void SetGlyphSize(float size);
    // 皮肤给的按钮图，铺在按钮框里（等比）；空路径画回矢量图标。
    void SetImage(const std::wstring &path);
    // 皮肤给的按钮底图（如圆底），拉满按钮框，画在按钮图或图标下面；空路径不画。
    void SetBackground(const std::wstring &path);
    void SetOnClick(ClickHandler handler);
    void SetColors(const D2D1_COLOR_F &glyph, const D2D1_COLOR_F &hover, float hoverRadius);
    void SetUnderline(bool underline);
    // 点亮状态：lit 时画 active 底色与 activeIcon 图标色；breathing 时底色缓慢呼吸
    // （animated 为 false，即系统关闭动画效果时，固定约 70% 不透明度）。
    void SetActive(bool lit, bool breathing, bool animated);
    void SetActiveColors(const D2D1_COLOR_F &fill, const D2D1_COLOR_F &icon, float radius);

    msimeui::SizeF Measure(const msimeui::SizeF &availableSize) override;
    void Arrange(const msimeui::RectF &finalRect) override;
    void Render(msimeui::DeviceResources &deviceResources) override;
    bool HitTest(const msimeui::PointF &point) const override;
    bool OnMouseDown(const POINT &point, WPARAM keyState) override;
    bool OnMouseUp(const POINT &point, WPARAM keyState) override;
    void OnMouseEnter() override;
    void OnMouseLeave() override;

  private:
    void FillActive(msimeui::DeviceResources &deviceResources, ID2D1RenderTarget *target);
    void FillHover(msimeui::DeviceResources &deviceResources, ID2D1RenderTarget *target);

    wchar_t glyph_ = 0;
    std::wstring glyphFamily_;
    std::wstring text_;
    float width_ = 24.0f;
    float height_ = 24.0f;
    float size_ = 24.0f;
    float glyphSize_ = 24.0f;
    bool underline_ = false;
    bool hovered_ = false;
    bool pressed_ = false;
    bool active_ = false;
    bool breathing_ = false;
    bool animated_ = false;
    D2D1_COLOR_F glyphColor_ = D2D1::ColorF(0xFFFFFF);
    D2D1_COLOR_F hoverFill_ = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f);
    D2D1_COLOR_F activeFill_ = D2D1::ColorF(0x6B69D6);
    D2D1_COLOR_F activeIcon_ = D2D1::ColorF(0xFFFFFF);
    float hoverRadius_ = 6.0f;
    float activeRadius_ = 6.0f;
    ClickHandler onClick_;
    std::shared_ptr<msimeui::Image> image_;
    std::shared_ptr<msimeui::Image> background_;
};

class ToolbarDragHandle : public msimeui::Visual
{
  public:
    ToolbarDragHandle(float width, float slotHeight, float barWidth, float barHeight, D2D1_COLOR_F color);
    msimeui::SizeF Measure(const msimeui::SizeF &availableSize) override;
    void Arrange(const msimeui::RectF &finalRect) override;
    void Render(msimeui::DeviceResources &deviceResources) override;
    bool OnMouseDown(const POINT &point, WPARAM keyState) override;
    HCURSOR GetCursor() const override;

  private:
    float width_ = 10.0f;
    float slotHeight_ = 35.0f;
    float barWidth_ = 2.5f;
    float barHeight_ = 14.0f;
    D2D1_COLOR_F color_;
};

class ToolbarDivider : public msimeui::Visual
{
  public:
    ToolbarDivider(float width, float height, D2D1_COLOR_F color);
    msimeui::SizeF Measure(const msimeui::SizeF &availableSize) override;
    void Arrange(const msimeui::RectF &finalRect) override;
    void Render(msimeui::DeviceResources &deviceResources) override;

  private:
    float width_ = 1.2f;
    float height_ = 35.0f;
    D2D1_COLOR_F color_;
};

// 工具栏上的一个按钮：皮肤里的按钮键与当前状态名（见 CandidateSkinCatalog::ToolbarButtonStates），
// 以及没有贴图时画的图标。条形模式按顺序排成一行，图片模式按皮肤给的坐标摆。
struct ToolbarButtonSpec
{
    std::string key;
    std::string state;
    wchar_t codepoint = 0; // 图标字体里的字形；为 0 时画 text。
    std::wstring text;
    bool underline = false;
    // 点亮状态（会议纪要 / 语音输入按钮）。
    bool lit = false;
    bool breathing = false;
    ToolbarIconButton::ClickHandler click;
};

ToolbarButtonSpec GlyphSpec(std::string key, std::string state, const ToolbarIcon &icon,
                            ToolbarIconButton::ClickHandler click);
ToolbarButtonSpec TextSpec(std::string key, std::string state, std::wstring text, bool underline,
                           ToolbarIconButton::ClickHandler click);

// 图标字体缺字时退回文字（见 ToolbarIcon）。
std::shared_ptr<ToolbarIconButton> MakeToolbarButton(const ToolbarButtonSpec &spec, float width, float height);
