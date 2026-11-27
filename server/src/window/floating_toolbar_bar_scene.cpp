#include "window/floating_toolbar_bar_scene.h"

#include "msimeui/Controls.h"
#include "msimeui/Fonts.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <dwrite.h>
#include <wrl/client.h>

using msimeui::PointF;
using msimeui::RectF;
using msimeui::SizeF;

namespace
{
constexpr float kToolbarGlyphFontSizeFactor = 0.82f;
constexpr float kToolbarUnderlinedTextFontSizeFactor = 0.58f;
// 呼吸周期（整理阶段），缓出的明暗来回。
constexpr double kBreathPeriodMs = 1800.0;

// 整理阶段按钮底色的不透明度：开着动画效果时在 0.45–1.0 间缓慢呼吸，关闭时固定 0.7。
float BreathingOpacity(bool animated)
{
    if (!animated)
    {
        return 0.7f;
    }
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const double ms = std::chrono::duration<double, std::milli>(now).count();
    const double phase = std::fmod(ms, kBreathPeriodMs) / kBreathPeriodMs; // 0..1
    const double wave = 0.5 - 0.5 * std::cos(phase * 2.0 * 3.14159265358979323846);
    return static_cast<float>(0.45 + 0.55 * wave);
}
} // namespace

ToolbarIconButton::ToolbarIconButton(wchar_t glyph, std::wstring glyphFamily, std::wstring text, float width,
                                     float height)
    : glyph_(glyph), glyphFamily_(std::move(glyphFamily)), text_(std::move(text)), width_(width), height_(height),
      size_((std::min)(width, height)), glyphSize_(size_ * kToolbarGlyphFontSizeFactor)
{
    SetWidth(width_);
    SetHeight(height_);
}

void ToolbarIconButton::SetGlyphSize(float size)
{
    glyphSize_ = size;
    InvalidateVisual();
}

void ToolbarIconButton::SetImage(const std::wstring &path)
{
    image_.reset();
    if (!path.empty())
    {
        image_ = std::make_shared<msimeui::Image>(path);
        image_->SetStretch(msimeui::ImageStretch::Uniform);
    }
    InvalidateVisual();
}

void ToolbarIconButton::SetBackground(const std::wstring &path)
{
    background_.reset();
    if (!path.empty())
    {
        background_ = std::make_shared<msimeui::Image>(path);
        background_->SetStretch(msimeui::ImageStretch::Fill);
    }
    InvalidateVisual();
}

void ToolbarIconButton::SetOnClick(ClickHandler handler)
{
    onClick_ = std::move(handler);
}

void ToolbarIconButton::SetColors(const D2D1_COLOR_F &glyph, const D2D1_COLOR_F &hover, float hoverRadius)
{
    glyphColor_ = glyph;
    hoverFill_ = hover;
    hoverRadius_ = hoverRadius;
    InvalidateVisual();
}

void ToolbarIconButton::SetUnderline(bool underline)
{
    underline_ = underline;
    InvalidateVisual();
}

void ToolbarIconButton::SetActive(bool lit, bool breathing, bool animated)
{
    active_ = lit;
    breathing_ = breathing;
    animated_ = animated;
    InvalidateVisual();
}

void ToolbarIconButton::SetActiveColors(const D2D1_COLOR_F &fill, const D2D1_COLOR_F &icon, float radius)
{
    activeFill_ = fill;
    activeIcon_ = icon;
    activeRadius_ = radius;
    InvalidateVisual();
}

SizeF ToolbarIconButton::Measure(const SizeF &availableSize)
{
    (void)availableSize;
    return {width_, height_};
}

void ToolbarIconButton::Arrange(const msimeui::RectF &finalRect)
{
    bounds_ = finalRect;
    for (const auto &layer : {background_, image_})
    {
        if (layer)
        {
            layer->Arrange(finalRect);
        }
    }
}

void ToolbarIconButton::Render(msimeui::DeviceResources &deviceResources)
{
    ID2D1RenderTarget *target = deviceResources.GetRenderTarget();
    if (!target)
    {
        return;
    }
    // 点亮底画在最底层（按钮底图之下也行，这里放在底图之上、图标之下）。
    if (background_)
    {
        background_->Render(deviceResources);
    }
    FillActive(deviceResources, target);
    if (image_)
    {
        image_->Render(deviceResources);
        FillHover(deviceResources, target);
        return;
    }
    FillHover(deviceResources, target);

    IDWriteFactory *factory = deviceResources.GetDWriteFactory();
    const D2D1_COLOR_F &color = active_ ? activeIcon_ : glyphColor_;
    ID2D1SolidColorBrush *brush = deviceResources.GetSolidColorBrush(color);
    if (!factory || !brush)
    {
        return;
    }

    const bool useGlyph = glyph_ != 0 && !glyphFamily_.empty();
    const std::wstring family = useGlyph ? glyphFamily_ : std::wstring(msimeui::UiFontFamily());
    const float fontSize =
        underline_ ? glyphSize_ * (kToolbarUnderlinedTextFontSizeFactor / kToolbarGlyphFontSizeFactor) : glyphSize_;
    IDWriteTextFormat *format =
        deviceResources.GetTextFormat(family, fontSize, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER,
                                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER, DWRITE_WORD_WRAPPING_NO_WRAP);
    if (!format)
    {
        return;
    }

    wchar_t glyphText[2] = {glyph_, L'\0'};
    const wchar_t *drawText = useGlyph ? glyphText : text_.c_str();
    const UINT32 length = useGlyph ? 1u : static_cast<UINT32>(text_.size());
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (FAILED(factory->CreateTextLayout(drawText, length, format, bounds_.width, bounds_.height, &layout)))
    {
        return;
    }
    target->DrawTextLayout(D2D1::Point2F(bounds_.x, bounds_.y), layout.Get(), brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);

    if (underline_ && bounds_.width > 4.0f)
    {
        const float inset = bounds_.width * 0.08f;
        const float y = bounds_.y + bounds_.height - std::max(2.0f, size_ * 0.12f);
        target->DrawLine(D2D1::Point2F(bounds_.x + inset, y), D2D1::Point2F(bounds_.x + bounds_.width - inset, y),
                         brush, std::max(1.0f, size_ * 0.06f));
    }
}

bool ToolbarIconButton::HitTest(const msimeui::PointF &point) const
{
    return point.x >= bounds_.x && point.x < bounds_.x + bounds_.width && point.y >= bounds_.y &&
           point.y < bounds_.y + bounds_.height;
}

bool ToolbarIconButton::OnMouseDown(const POINT &point, WPARAM keyState)
{
    (void)keyState;
    if (!window_)
    {
        return false;
    }
    pressed_ = HitTest(window_->ClientPixelsToDips(point));
    InvalidateVisual();
    return pressed_;
}

bool ToolbarIconButton::OnMouseUp(const POINT &point, WPARAM keyState)
{
    (void)keyState;
    if (!window_ || !pressed_)
    {
        return false;
    }
    const bool shouldClick = HitTest(window_->ClientPixelsToDips(point));
    pressed_ = false;
    InvalidateVisual();
    if (shouldClick && onClick_)
    {
        // A handler may tear down the visual that owns onClick_ while it runs.
        const auto handler = onClick_;
        handler();
    }
    return true;
}

void ToolbarIconButton::OnMouseEnter()
{
    hovered_ = true;
    InvalidateVisual();
}

void ToolbarIconButton::OnMouseLeave()
{
    hovered_ = false;
    pressed_ = false;
    InvalidateVisual();
}

void ToolbarIconButton::FillActive(msimeui::DeviceResources &deviceResources, ID2D1RenderTarget *target)
{
    if (!active_)
    {
        return;
    }
    D2D1_COLOR_F fill = activeFill_;
    if (breathing_)
    {
        fill.a *= BreathingOpacity(animated_);
    }
    if (ID2D1SolidColorBrush *brush = deviceResources.GetSolidColorBrush(fill))
    {
        const float radius = std::min(activeRadius_, size_ * 0.5f);
        const auto rounded = D2D1::RoundedRect(
            D2D1::RectF(bounds_.x, bounds_.y, bounds_.x + bounds_.width, bounds_.y + bounds_.height), radius, radius);
        target->FillRoundedRectangle(rounded, brush);
    }
}

void ToolbarIconButton::FillHover(msimeui::DeviceResources &deviceResources, ID2D1RenderTarget *target)
{
    if (!hovered_ && !pressed_)
    {
        return;
    }
    if (ID2D1SolidColorBrush *hover = deviceResources.GetSolidColorBrush(hoverFill_))
    {
        const float radius = std::min(hoverRadius_, size_ * 0.5f);
        const auto rounded = D2D1::RoundedRect(
            D2D1::RectF(bounds_.x, bounds_.y, bounds_.x + bounds_.width, bounds_.y + bounds_.height), radius, radius);
        target->FillRoundedRectangle(rounded, hover);
    }
}

ToolbarDragHandle::ToolbarDragHandle(float width, float slotHeight, float barWidth, float barHeight, D2D1_COLOR_F color)
    : width_(width), slotHeight_(slotHeight), barWidth_(barWidth), barHeight_(barHeight), color_(color)
{
    SetWidth(width_);
}

SizeF ToolbarDragHandle::Measure(const SizeF &availableSize)
{
    (void)availableSize;
    return {width_, slotHeight_};
}

void ToolbarDragHandle::Arrange(const msimeui::RectF &finalRect)
{
    bounds_ = finalRect;
}

void ToolbarDragHandle::Render(msimeui::DeviceResources &deviceResources)
{
    ID2D1RenderTarget *target = deviceResources.GetRenderTarget();
    ID2D1SolidColorBrush *brush = deviceResources.GetSolidColorBrush(color_);
    if (!target || !brush)
    {
        return;
    }
    const float x = bounds_.x + (bounds_.width - barWidth_) * 0.5f;
    const float y = bounds_.y + (bounds_.height - barHeight_) * 0.5f;
    const float radius = std::max(1.0f, barWidth_ * 0.8f);
    const auto rounded = D2D1::RoundedRect(D2D1::RectF(x, y, x + barWidth_, y + barHeight_), radius, radius);
    target->FillRoundedRectangle(rounded, brush);
}

bool ToolbarDragHandle::OnMouseDown(const POINT &point, WPARAM keyState)
{
    (void)point;
    (void)keyState;
    return false;
}

HCURSOR ToolbarDragHandle::GetCursor() const
{
    return LoadCursor(nullptr, IDC_SIZEALL);
}

ToolbarDivider::ToolbarDivider(float width, float height, D2D1_COLOR_F color)
    : width_(width), height_(height), color_(color)
{
    SetWidth(width_);
}

SizeF ToolbarDivider::Measure(const SizeF &availableSize)
{
    (void)availableSize;
    return {width_, height_};
}

void ToolbarDivider::Arrange(const msimeui::RectF &finalRect)
{
    bounds_ = finalRect;
}

void ToolbarDivider::Render(msimeui::DeviceResources &deviceResources)
{
    ID2D1RenderTarget *target = deviceResources.GetRenderTarget();
    ID2D1SolidColorBrush *brush = deviceResources.GetSolidColorBrush(color_);
    if (!target || !brush || bounds_.height <= 0.0f)
    {
        return;
    }
    target->FillRectangle(D2D1::RectF(bounds_.x, bounds_.y, bounds_.x + bounds_.width, bounds_.y + bounds_.height),
                          brush);
}

ToolbarButtonSpec GlyphSpec(std::string key, std::string state, const ToolbarIcon &icon,
                            ToolbarIconButton::ClickHandler click)
{
    ToolbarButtonSpec spec;
    spec.key = std::move(key);
    spec.state = std::move(state);
    spec.codepoint = icon.codepoint;
    spec.text = icon.fallbackText;
    spec.click = std::move(click);
    return spec;
}

ToolbarButtonSpec TextSpec(std::string key, std::string state, std::wstring text, bool underline,
                           ToolbarIconButton::ClickHandler click)
{
    ToolbarButtonSpec spec;
    spec.key = std::move(key);
    spec.state = std::move(state);
    spec.codepoint = 0;
    spec.text = std::move(text);
    spec.underline = underline;
    spec.click = std::move(click);
    return spec;
}

std::shared_ptr<ToolbarIconButton> MakeToolbarButton(const ToolbarButtonSpec &spec, float width, float height)
{
    if (spec.codepoint != 0)
    {
        const msimeui::IconGlyph resolved = msimeui::ResolveIconGlyph(spec.codepoint);
        if (resolved.family)
        {
            return std::make_shared<ToolbarIconButton>(resolved.codepoint, resolved.family, L"", width, height);
        }
    }
    auto button = std::make_shared<ToolbarIconButton>(0, L"", spec.text, width, height);
    button->SetUnderline(spec.underline);
    return button;
}
