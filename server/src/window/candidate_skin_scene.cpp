#include "window/candidate_skin_scene.h"

#include "window/candidate_skin_layers.h"
#include "window/candidate_skin_overlay.h"

#include "msimeui/Window.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace
{
D2D1_COLOR_F WithAlpha(D2D1_COLOR_F color, float alpha)
{
    color.a *= alpha;
    return color;
}

std::wstring Widen(const std::string &text)
{
    if (text.empty())
        return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring wide(static_cast<size_t>((std::max)(length, 0)), L'\0');
    if (length > 0)
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

// 皮肤阴影档位只缩放两层阴影的不透明度，几何不变；none 由调用方直接关掉阴影。
float ShadowAlphaScale(const std::string &shadow)
{
    if (shadow == "soft")
        return 0.5f;
    if (shadow == "strong")
        return 1.6f;
    return 1.0f;
}

msimeui::NineSliceRepeat ToNineSliceRepeat(CandidateSkinCatalog::BorderImageRepeat repeat)
{
    switch (repeat)
    {
    case CandidateSkinCatalog::BorderImageRepeat::Repeat:
        return msimeui::NineSliceRepeat::Repeat;
    case CandidateSkinCatalog::BorderImageRepeat::Round:
        return msimeui::NineSliceRepeat::Round;
    case CandidateSkinCatalog::BorderImageRepeat::Space:
        return msimeui::NineSliceRepeat::Space;
    case CandidateSkinCatalog::BorderImageRepeat::Stretch:
        break;
    }
    return msimeui::NineSliceRepeat::Stretch;
}

msimeui::ImageStretch BackgroundStretch(const std::string &fit)
{
    if (fit == "contain")
        return msimeui::ImageStretch::Uniform;
    if (fit == "stretch")
        return msimeui::ImageStretch::Fill;
    return msimeui::ImageStretch::UniformToFill;
}

msimeui::HorizontalAlignment DecorationAlignment(const std::string &align)
{
    if (align == "left")
        return msimeui::HorizontalAlignment::Leading;
    if (align == "center")
        return msimeui::HorizontalAlignment::Center;
    return msimeui::HorizontalAlignment::Trailing;
}

std::vector<CandidateSkinOverlay::Item> OverlayItems(const std::vector<CandidateSkinCatalog::FreeDecoration> &layer,
                                                     const std::wstring &packageRoot)
{
    std::vector<CandidateSkinOverlay::Item> items;
    for (const CandidateSkinCatalog::FreeDecoration &dec : layer)
    {
        CandidateSkinOverlay::Item item;
        item.path = packageRoot + Widen(dec.image);
        item.anchor = dec.anchor;
        item.offsetXDip = static_cast<float>(dec.offsetXDip);
        item.offsetYDip = static_cast<float>(dec.offsetYDip);
        item.widthDip = static_cast<float>(dec.widthDip);
        item.heightDip = static_cast<float>(dec.heightDip);
        items.push_back(std::move(item));
    }
    return items;
}

msimeui::Thickness ToThickness(const CandidateSkinLayers::Edges &edges)
{
    return {static_cast<float>(edges.left), static_cast<float>(edges.top), static_cast<float>(edges.right),
            static_cast<float>(edges.bottom)};
}

// 横排且皮肤开了翻页箭头时的候选行：列表占去箭头以外的全部宽度，箭头贴在最右侧，
// 相当于在候选右边多出一列窄列；箭头的竖直位置由它自己的外边距对齐到最后一行。
class CandidateRowWithPager : public msimeui::Panel
{
  public:
    CandidateRowWithPager(std::shared_ptr<msimeui::Visual> list, std::shared_ptr<msimeui::Visual> pager)
        : list_(list.get()), pager_(pager.get())
    {
        AddChild(std::move(list));
        AddChild(std::move(pager));
    }

    msimeui::SizeF Measure(const msimeui::SizeF &availableSize) override
    {
        const msimeui::SizeF pager = pager_->MeasureInLayout(availableSize);
        const msimeui::SizeF list =
            list_->MeasureInLayout({(std::max)(availableSize.width - pager.width, 1.0f), availableSize.height});
        pagerWidth_ = pager.width;
        return {list.width + pager.width, (std::max)(list.height, pager.height)};
    }

    void Arrange(const msimeui::RectF &finalRect) override
    {
        bounds_ = finalRect;
        const float listWidth = (std::max)(finalRect.width - pagerWidth_, 0.0f);
        list_->ArrangeInLayout({finalRect.x, finalRect.y, listWidth, finalRect.height});
        pager_->ArrangeInLayout({finalRect.x + listWidth, finalRect.y, pagerWidth_, finalRect.height});
    }

    void Render(msimeui::DeviceResources &deviceResources) override
    {
        for (const auto &child : children_)
        {
            child->Render(deviceResources);
        }
    }

  private:
    msimeui::Visual *list_ = nullptr;
    msimeui::Visual *pager_ = nullptr;
    float pagerWidth_ = 0.0f;
};
} // namespace

// ---------------------------------------------------------------------------------
// CandidateExpandToggle
// ---------------------------------------------------------------------------------
void CandidateExpandToggle::SetAppearance(const Appearance &appearance)
{
    appearance_ = appearance;
    InvalidateMeasure();
    InvalidateVisual();
}

void CandidateExpandToggle::SetExpanded(bool expanded)
{
    if (expanded_ != expanded)
    {
        expanded_ = expanded;
        InvalidateVisual();
    }
}

void CandidateExpandToggle::SetOnClick(std::function<void()> handler)
{
    onClick_ = std::move(handler);
}

void CandidateExpandToggle::SetHoverEnabled(bool enabled)
{
    hoverEnabled_ = enabled;
    if (!enabled && hovered_)
    {
        hovered_ = false;
        InvalidateVisual();
    }
}

msimeui::SizeF CandidateExpandToggle::Measure(const msimeui::SizeF &)
{
    return {appearance_.buttonWidth, appearance_.buttonHeight};
}

void CandidateExpandToggle::Arrange(const msimeui::RectF &finalRect)
{
    bounds_ = finalRect;
}

void CandidateExpandToggle::Render(msimeui::DeviceResources &deviceResources)
{
    ID2D1RenderTarget *target = deviceResources.GetRenderTarget();
    const msimeui::RectF box = Box();
    if (!target || box.width <= 0.0f || box.height <= 0.0f)
    {
        return;
    }
    if (pressed_ || hovered_)
    {
        if (ID2D1SolidColorBrush *fill =
                deviceResources.GetSolidColorBrush(pressed_ ? appearance_.pressedFill : appearance_.hoverFill))
        {
            target->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(box.x, box.y, box.x + box.width, box.y + box.height),
                                  appearance_.cornerRadius, appearance_.cornerRadius),
                fill);
        }
    }
    ID2D1SolidColorBrush *brush = deviceResources.GetSolidColorBrush(appearance_.glyphColor);
    if (!brush)
    {
        return;
    }
    const float halfWidth = (std::min)(appearance_.glyphWidth, box.width) * 0.5f;
    const float halfHeight = halfWidth * 0.5f;
    const float cx = box.x + box.width * 0.5f;
    const float cy = box.y + box.height * 0.5f;
    // 展开时尖朝上（∧），收起时尖朝下（∨）。
    const float tipY = expanded_ ? cy - halfHeight : cy + halfHeight;
    const float tailY = expanded_ ? cy + halfHeight : cy - halfHeight;
    target->DrawLine(D2D1::Point2F(cx - halfWidth, tailY), D2D1::Point2F(cx, tipY), brush, appearance_.strokeWidth);
    target->DrawLine(D2D1::Point2F(cx, tipY), D2D1::Point2F(cx + halfWidth, tailY), brush, appearance_.strokeWidth);
}

bool CandidateExpandToggle::HitTest(const msimeui::PointF &point) const
{
    const msimeui::RectF box = Box();
    return point.x >= box.x && point.x < box.x + box.width && point.y >= box.y && point.y < box.y + box.height;
}

bool CandidateExpandToggle::OnMouseDown(const POINT &point, WPARAM)
{
    if (!window_ || !HitTest(window_->ClientPixelsToDips(point)))
    {
        return false;
    }
    pressed_ = true;
    InvalidateVisual();
    return true;
}

bool CandidateExpandToggle::OnMouseUp(const POINT &point, WPARAM)
{
    if (!window_ || !pressed_)
    {
        return false;
    }
    pressed_ = false;
    InvalidateVisual();
    if (HitTest(window_->ClientPixelsToDips(point)) && onClick_)
    {
        // A handler may tear down the visual that owns onClick_ while it runs.
        const auto handler = onClick_;
        handler();
    }
    return true;
}

bool CandidateExpandToggle::OnMouseMove(const POINT &point, WPARAM)
{
    if (!window_ || !hoverEnabled_)
    {
        return false;
    }
    const bool hovered = HitTest(window_->ClientPixelsToDips(point));
    if (hovered_ != hovered)
    {
        hovered_ = hovered;
        InvalidateVisual();
    }
    return hovered;
}

void CandidateExpandToggle::OnMouseLeave()
{
    if (hovered_)
    {
        hovered_ = false;
        InvalidateVisual();
    }
}

HCURSOR CandidateExpandToggle::GetCursor() const
{
    return LoadCursor(nullptr, IDC_ARROW);
}

msimeui::RectF CandidateExpandToggle::Box() const
{
    const float width = (std::min)(appearance_.buttonWidth, bounds_.width);
    const float height = (std::min)(appearance_.buttonHeight, bounds_.height);
    return {bounds_.x + bounds_.width - width, bounds_.y, width, height};
}

// ---------------------------------------------------------------------------------
// CandidateExpandContent
// ---------------------------------------------------------------------------------
CandidateExpandContent::CandidateExpandContent(std::shared_ptr<msimeui::CandidateList> list,
                                               std::shared_ptr<msimeui::CandidateList> grid)
    : list_(list.get()), grid_(grid.get())
{
    AddChild(std::move(list));
    AddChild(std::move(grid));
}

void CandidateExpandContent::SetShowGrid(bool show)
{
    if (showGrid_ != show)
    {
        showGrid_ = show;
        InvalidateMeasure();
    }
}

bool CandidateExpandContent::ShowsGrid() const
{
    return showGrid_;
}

void CandidateExpandContent::SetGap(float gap)
{
    gap_ = gap;
    InvalidateMeasure();
}

float CandidateExpandContent::GetGap() const
{
    return gap_;
}

float CandidateExpandContent::GetListExtent() const
{
    return listExtent_;
}

msimeui::SizeF CandidateExpandContent::Measure(const msimeui::SizeF &availableSize)
{
    const msimeui::SizeF list = list_->MeasureInLayout({availableSize.width, 1000000.0f});
    listExtent_ = list.height;
    gridExtent_ = showGrid_ ? grid_->MeasureInLayout({availableSize.width, 1000000.0f}).height : 0.0f;
    return {list.width, showGrid_ ? listExtent_ + gap_ + gridExtent_ : listExtent_};
}

void CandidateExpandContent::Arrange(const msimeui::RectF &finalRect)
{
    bounds_ = finalRect;
    list_->ArrangeInLayout({finalRect.x, finalRect.y, finalRect.width, listExtent_});
    grid_->ArrangeInLayout({finalRect.x, finalRect.y + listExtent_ + (showGrid_ ? gap_ : 0.0f), finalRect.width,
                            showGrid_ ? gridExtent_ : 0.0f});
}

void CandidateExpandContent::Render(msimeui::DeviceResources &deviceResources)
{
    list_->Render(deviceResources);
    if (showGrid_)
    {
        grid_->Render(deviceResources);
    }
}

// ---------------------------------------------------------------------------------
// CandidateExpandBody
// ---------------------------------------------------------------------------------
CandidateExpandBody::CandidateExpandBody(std::shared_ptr<msimeui::ScrollViewer> scroller,
                                         std::shared_ptr<CandidateExpandContent> content,
                                         std::shared_ptr<msimeui::Visual> toggle)
    : scroller_(scroller.get()), content_(content.get()), toggle_(toggle.get())
{
    AddChild(std::move(scroller));
    AddChild(std::move(toggle));
}

void CandidateExpandBody::SetGeometry(int visibleRows, float rowHeight, float rowGap, float scrollbarReserve)
{
    visibleRows_ = (std::max)(visibleRows, 1);
    rowHeight_ = rowHeight;
    rowGap_ = rowGap;
    scrollbarReserve_ = scrollbarReserve;
    InvalidateMeasure();
}

msimeui::SizeF CandidateExpandBody::Measure(const msimeui::SizeF &availableSize)
{
    const msimeui::SizeF toggle = toggle_->MeasureInLayout(availableSize);
    toggleWidth_ = toggle.width;
    const float available = (std::max)(availableSize.width - toggle.width, 1.0f);
    const msimeui::SizeF natural = content_->MeasureInLayout({available, 1000000.0f});
    const float listExtent = content_->GetListExtent();
    float width = natural.width;
    viewport_ = listExtent;
    if (content_->ShowsGrid())
    {
        const float rows = static_cast<float>(visibleRows_);
        const float cap = listExtent + content_->GetGap() + rows * rowHeight_ + (rows - 1.0f) * rowGap_;
        viewport_ = (std::min)({natural.height, cap, availableSize.height});
        if (natural.height > viewport_ + 0.5f)
        {
            width = (std::min)(width + scrollbarReserve_, available);
        }
    }
    scroller_->MeasureInLayout({width, viewport_});
    return {width + toggle.width, (std::max)(viewport_, toggle.height)};
}

void CandidateExpandBody::Arrange(const msimeui::RectF &finalRect)
{
    bounds_ = finalRect;
    const float scrollerWidth = (std::max)(finalRect.width - toggleWidth_, 0.0f);
    // 卡片保留了更宽的尺寸时内容按最终宽度重排，滚动区按同一宽度重新量内容高度。
    scroller_->MeasureInLayout({scrollerWidth, viewport_});
    scroller_->ArrangeInLayout({finalRect.x, finalRect.y, scrollerWidth, viewport_});
    toggle_->ArrangeInLayout({finalRect.x + scrollerWidth, finalRect.y, toggleWidth_, finalRect.height});
}

void CandidateExpandBody::Render(msimeui::DeviceResources &deviceResources)
{
    scroller_->Render(deviceResources);
    toggle_->Render(deviceResources);
}

// ---------------------------------------------------------------------------------
// CandidateSecondaryRow
// ---------------------------------------------------------------------------------
CandidateSecondaryRow::CandidateSecondaryRow(std::shared_ptr<msimeui::TextBlock> badge,
                                             std::shared_ptr<msimeui::CandidateList> list,
                                             std::shared_ptr<msimeui::TextBlock> hint)
    : badge_(badge.get()), list_(list.get()), hint_(hint.get())
{
    AddChild(std::move(badge));
    AddChild(std::move(list));
    AddChild(std::move(hint));
}

void CandidateSecondaryRow::SetAppearance(const Appearance &appearance)
{
    appearance_ = appearance;
    ResetWidestItemWidth();
}

void CandidateSecondaryRow::SetParts(bool hasBadge, bool hasHint)
{
    if (hasBadge_ == hasBadge && hasHint_ == hasHint)
    {
        return;
    }
    hasBadge_ = hasBadge;
    hasHint_ = hasHint;
    ResetWidestItemWidth();
}

void CandidateSecondaryRow::SetFocused(bool focused)
{
    if (focused_ == focused)
    {
        return;
    }
    focused_ = focused;
    InvalidateVisual();
}

bool CandidateSecondaryRow::IsFocused() const
{
    return focused_;
}

void CandidateSecondaryRow::SetDividerAtBottom(bool bottom)
{
    if (dividerAtBottom_ == bottom)
    {
        return;
    }
    dividerAtBottom_ = bottom;
    InvalidateArrange();
    InvalidateVisual();
}

float CandidateSecondaryRow::LeadingInset() const
{
    return dividerAtBottom_ ? appearance_.bottomInset : appearance_.topInset;
}

float CandidateSecondaryRow::TrailingInset() const
{
    return dividerAtBottom_ ? appearance_.topInset : appearance_.bottomInset;
}

bool CandidateSecondaryRow::HintShown() const
{
    return hintShown_;
}

void CandidateSecondaryRow::ResetWidestItemWidth()
{
    widestItemWidth_ = -1.0f;
    InvalidateMeasure();
}

float CandidateSecondaryRow::WidestItemWidth()
{
    if (widestItemWidth_ >= 0.0f)
    {
        return widestItemWidth_;
    }
    // 下面这次不限宽度的测量会把列表排成一行。它只发生在内容或外观刚变过的时候，那时这一行本来就要
    // 重新排版（ResetWidestItemWidth 已经让它失效），紧接着的 Measure 会按真正的宽度把列表排回去。
    constexpr float kUnbounded = 1000000.0f;
    const msimeui::SizeF badge = hasBadge_ ? badge_->MeasureInLayout({kUnbounded, kUnbounded}) : msimeui::SizeF{};
    // 不限宽度量一遍，各项都是自己的自然宽度。
    list_->MeasureInLayout({kUnbounded, kUnbounded});
    float widest = 0.0f;
    for (size_t index = 0; list_->GetItem(index) != nullptr; ++index)
    {
        widest = (std::max)(widest, list_->GetItemBounds(index).width);
    }
    widestItemWidth_ = (hasBadge_ ? badge.width + appearance_.gap : 0.0f) + widest;
    return widestItemWidth_;
}

msimeui::SizeF CandidateSecondaryRow::Measure(const msimeui::SizeF &availableSize)
{
    constexpr float kUnbounded = 1000000.0f;
    const float width = (std::max)(availableSize.width, 1.0f);
    badgeSize_ = hasBadge_ ? badge_->MeasureInLayout({width, kUnbounded}) : msimeui::SizeF{};
    hintSize_ = hasHint_ ? hint_->MeasureInLayout({width, kUnbounded}) : msimeui::SizeF{};
    const float badgeAdvance = hasBadge_ ? badgeSize_.width + appearance_.gap : 0.0f;
    // 各项在徽标后面排开，放不下的换到下一行；宽度是调用方给定的，这一行不向外要更多。
    listSize_ = list_->MeasureInLayout({(std::max)(width - badgeAdvance, 1.0f), kUnbounded});
    // 提示只在各项排成一行、后面还放得下时才画，它不值得为自己多占一行。
    const bool singleLine = listSize_.height <= appearance_.lineHeight + 0.5f;
    const float withHint =
        badgeAdvance + listSize_.width + appearance_.gap * 2.0f + hintSize_.width + appearance_.hintInset;
    hintShown_ = hasHint_ && singleLine && withHint <= width + 0.01f;
    measuredWidth_ = width;
    const float contentWidth = hintShown_ ? withHint : badgeAdvance + listSize_.width;
    const float contentHeight = (std::max)(listSize_.height, appearance_.lineHeight);
    return {(std::min)(contentWidth, width), appearance_.topInset + contentHeight + appearance_.bottomInset};
}

void CandidateSecondaryRow::Arrange(const msimeui::RectF &finalRect)
{
    bounds_ = finalRect;
    // 卡片比量的时候宽（最小宽度、同一输入里保留的宽度）：按最终宽度重排一次，换行与提示都以它为准。
    if (std::abs(finalRect.width - measuredWidth_) > 0.5f)
    {
        Measure({finalRect.width, 1000000.0f});
    }
    const float top = finalRect.y + LeadingInset();
    const float badgeAdvance = hasBadge_ ? badgeSize_.width + appearance_.gap : 0.0f;
    const auto centered = [&](const msimeui::SizeF &size) {
        return top + (std::max)(0.0f, (appearance_.lineHeight - size.height) * 0.5f);
    };
    badge_->ArrangeInLayout({finalRect.x, centered(badgeSize_), badgeSize_.width, badgeSize_.height});
    // 列表按量出来的尺寸放：给它别的宽度它会自己重排一遍。
    list_->ArrangeInLayout({finalRect.x + badgeAdvance, top, listSize_.width, listSize_.height});
    const float hintWidth = hintShown_ ? hintSize_.width : 0.0f;
    hint_->ArrangeInLayout({finalRect.x + finalRect.width - hintWidth - appearance_.hintInset, centered(hintSize_),
                            hintWidth, hintShown_ ? hintSize_.height : 0.0f});
}

void CandidateSecondaryRow::Render(msimeui::DeviceResources &deviceResources)
{
    ID2D1RenderTarget *target = deviceResources.GetRenderTarget();
    if (!target || bounds_.width <= 0.0f || bounds_.height <= 0.0f)
    {
        return;
    }
    const float contentTop = bounds_.y + LeadingInset();
    const float contentBottom = bounds_.y + bounds_.height - TrailingInset();
    if (focused_)
    {
        // 焦点在这一行：整行铺一层强调色的淡底，再描一圈强调色。底色淡到不抢当前项的高亮，
        // 描边在任何皮肤的底色上都看得出来。
        const float inset = appearance_.focusStrokeWidth * 0.5f;
        const D2D1_ROUNDED_RECT band =
            D2D1::RoundedRect(D2D1::RectF(bounds_.x + inset, contentTop + inset, bounds_.x + bounds_.width - inset,
                                          contentBottom - inset),
                              appearance_.cornerRadius, appearance_.cornerRadius);
        if (ID2D1SolidColorBrush *fill = deviceResources.GetSolidColorBrush(appearance_.focusFill))
        {
            target->FillRoundedRectangle(band, fill);
        }
        if (ID2D1SolidColorBrush *stroke = deviceResources.GetSolidColorBrush(appearance_.focusStroke))
        {
            target->DrawRoundedRectangle(band, stroke, appearance_.focusStrokeWidth);
        }
    }
    else if (appearance_.divider.a > 0.001f)
    {
        // 靠候选那一边的分隔线（平时是上沿，排在候选上方时是下沿）：落在整像素上，粗细至少一个物理像素。
        FLOAT dpiX = 96.0f;
        FLOAT dpiY = 96.0f;
        target->GetDpi(&dpiX, &dpiY);
        const float scale = dpiY > 0.0f ? dpiY / 96.0f : 1.0f;
        const float thickness = (std::max)(1.0f, std::round(scale)) / scale;
        const float y = dividerAtBottom_ ? std::round((bounds_.y + bounds_.height) * scale) / scale - thickness
                                         : std::round(bounds_.y * scale) / scale;
        if (ID2D1SolidColorBrush *brush = deviceResources.GetSolidColorBrush(appearance_.divider))
        {
            target->FillRectangle(D2D1::RectF(bounds_.x, y, bounds_.x + bounds_.width, y + thickness), brush);
        }
    }
    if (hasBadge_)
    {
        badge_->Render(deviceResources);
    }
    list_->Render(deviceResources);
    if (hintShown_)
    {
        hint_->Render(deviceResources);
    }
}

// ---------------------------------------------------------------------------------
// CandidateBodyWithSecondaryRow
// ---------------------------------------------------------------------------------
CandidateBodyWithSecondaryRow::CandidateBodyWithSecondaryRow(std::shared_ptr<msimeui::Visual> body,
                                                             std::shared_ptr<CandidateSecondaryRow> row)
    : body_(body.get()), row_(row.get())
{
    AddChild(std::move(body));
    AddChild(std::move(row));
}

void CandidateBodyWithSecondaryRow::SetRowShown(bool shown)
{
    if (rowShown_ == shown)
    {
        return;
    }
    rowShown_ = shown;
    InvalidateMeasure();
}

bool CandidateBodyWithSecondaryRow::RowShown() const
{
    return rowShown_;
}

void CandidateBodyWithSecondaryRow::SetReveal(float progress)
{
    progress = (std::clamp)(progress, 0.0f, 1.0f);
    if (reveal_ == progress)
    {
        return;
    }
    reveal_ = progress;
    InvalidateMeasure();
}

float CandidateBodyWithSecondaryRow::Reveal() const
{
    return reveal_;
}

void CandidateBodyWithSecondaryRow::SetGap(float gap)
{
    if (gap_ == gap)
    {
        return;
    }
    gap_ = gap;
    InvalidateMeasure();
}

void CandidateBodyWithSecondaryRow::SetRowWidthFloor(float width)
{
    width = (std::max)(width, 0.0f);
    if (rowWidthFloor_ == width)
    {
        return;
    }
    rowWidthFloor_ = width;
    InvalidateMeasure();
}

void CandidateBodyWithSecondaryRow::SetRowMayWiden(bool mayWiden)
{
    if (rowMayWiden_ == mayWiden)
    {
        return;
    }
    rowMayWiden_ = mayWiden;
    InvalidateMeasure();
}

void CandidateBodyWithSecondaryRow::SetRowWidthCap(float width)
{
    width = (std::max)(width, 0.0f);
    if (rowWidthCap_ == width)
    {
        return;
    }
    rowWidthCap_ = width;
    InvalidateMeasure();
}

void CandidateBodyWithSecondaryRow::SetRowAbove(bool above)
{
    if (rowAbove_ == above)
    {
        return;
    }
    rowAbove_ = above;
    row_->SetDividerAtBottom(above);
    InvalidateArrange();
    InvalidateVisual();
}

bool CandidateBodyWithSecondaryRow::RowAbove() const
{
    return rowAbove_;
}

float CandidateBodyWithSecondaryRow::RowExtent() const
{
    return RowParticipates() ? gap_ + rowSize_.height : 0.0f;
}

bool CandidateBodyWithSecondaryRow::RowParticipates() const
{
    return rowShown_ && reveal_ > 0.0f;
}

msimeui::SizeF CandidateBodyWithSecondaryRow::Measure(const msimeui::SizeF &availableSize)
{
    bodySize_ = body_->MeasureInLayout(availableSize);
    rowSize_ = {};
    if (!RowParticipates())
    {
        return bodySize_;
    }
    // 第二行排在 body 的宽度里（卡片有最小宽度时取两者中大的）：横排只让卡片变高，不让它变宽。
    // 竖排再放宽到最宽一项的自然宽度，免得一条建议在自己里面折成两行。
    const float limit = (std::max)(availableSize.width, 1.0f);
    const float base = (std::min)((std::max)(bodySize_.width, rowWidthFloor_), limit);
    float rowWidth = base;
    if (rowMayWiden_)
    {
        // 上限只限制第二行自己撑出来的那一段，不会让它比 body 还窄。
        const float cap = rowWidthCap_ > 0.0f ? (std::max)(rowWidthCap_, base) : limit;
        rowWidth = (std::min)((std::max)(rowWidth, row_->WidestItemWidth()), (std::min)(limit, cap));
    }
    rowWidth_ = (std::max)(rowWidth, 1.0f);
    rowSize_ = row_->MeasureInLayout({rowWidth_, 1000000.0f});
    // 宽度超出 base 的那一段是第二行撑出来的，随展开进度长出来；base 以内的由 body 和卡片最小宽度决定。
    const float width = (std::max)(bodySize_.width, base + (rowWidth_ - base) * reveal_);
    return {width, bodySize_.height + (gap_ + rowSize_.height) * reveal_};
}

void CandidateBodyWithSecondaryRow::Arrange(const msimeui::RectF &finalRect)
{
    bounds_ = finalRect;
    if (!RowParticipates())
    {
        body_->ArrangeInLayout(finalRect);
        return;
    }
    // 展开途中第二行也按最终宽度、紧挨着 body 排好，露出多少由本容器的大小（也就是卡片）决定。
    const float rowWidth = (std::max)(finalRect.width, rowWidth_);
    if (rowAbove_)
    {
        // 在上方：body 往下让出已经展开的那一段，第二行贴在 body 上面，还没露出的部分落在本容器上沿之外。
        const float revealed = (gap_ + rowSize_.height) * reveal_;
        body_->ArrangeInLayout({finalRect.x, finalRect.y + revealed, finalRect.width, bodySize_.height});
        row_->ArrangeInLayout(
            {finalRect.x, finalRect.y + revealed - gap_ - rowSize_.height, rowWidth, rowSize_.height});
        return;
    }
    body_->ArrangeInLayout({finalRect.x, finalRect.y, finalRect.width, bodySize_.height});
    row_->ArrangeInLayout({finalRect.x, finalRect.y + bodySize_.height + gap_, rowWidth, rowSize_.height});
}

void CandidateBodyWithSecondaryRow::Render(msimeui::DeviceResources &deviceResources)
{
    body_->Render(deviceResources);
    if (!RowParticipates())
    {
        return;
    }
    // 只画已经露出来的那一段：在下方时是 body 下沿到本容器下沿，在上方时是本容器上沿到 body 上沿。
    const msimeui::RectF body = body_->GetBounds();
    const float top = rowAbove_ ? bounds_.y : body.y + body.height;
    const float bottom = rowAbove_ ? body.y : bounds_.y + bounds_.height;
    if (bottom - top <= 0.0f)
    {
        return;
    }
    // 左右各放宽一点，描边不被裁。
    deviceResources.PushClip({bounds_.x - 2.0f, top, bounds_.width + 4.0f, bottom - top});
    row_->Render(deviceResources);
    deviceResources.PopClip();
}

msimeui::Visual *CandidateBodyWithSecondaryRow::FindVisualAt(const msimeui::PointF &point)
{
    // 还没露出来的那部分第二行在本容器之外，点不到。
    if (!HitTest(point))
    {
        return nullptr;
    }
    if (RowParticipates())
    {
        if (msimeui::Visual *hit = row_->FindVisualAt(point))
        {
            return hit;
        }
    }
    if (msimeui::Visual *hit = body_->FindVisualAt(point))
    {
        return hit;
    }
    return this;
}

msimeui::Visual *CandidateBodyWithSecondaryRow::FindFocusableAt(const msimeui::PointF &point)
{
    if (!HitTest(point))
    {
        return nullptr;
    }
    if (RowParticipates())
    {
        if (msimeui::Visual *hit = row_->FindFocusableAt(point))
        {
            return hit;
        }
    }
    return body_->FindFocusableAt(point);
}

// ---------------------------------------------------------------------------------
// CandidateSkinScene
// ---------------------------------------------------------------------------------
CandidateSkinScene::CandidateSkinScene(Callbacks callbacks) : callbacks_(std::move(callbacks))
{
}

void CandidateSkinScene::Build(bool horizontal, bool pageArrows, bool expandPanel)
{
    built_ = true;
    horizontal_ = horizontal;
    pageArrows_ = pageArrows;
    expandPanel_ = expandPanel;
    root_ = std::make_shared<msimeui::StackPanel>(0.0f);
    decoration_ = std::make_shared<msimeui::Image>(L"");
    decoration_->SetStretch(msimeui::ImageStretch::Uniform);
    decorationWord_ = std::make_shared<msimeui::TextBlock>(L"", 16.0f, D2D1::ColorF(D2D1::ColorF::White));
    decorationWord_->SetTextLayoutPadding({0.0f, 0.0f, 0.0f, 0.0f});
    decorationBox_ = std::make_shared<msimeui::OverlayPanel>();
    decorationBox_->SetHorizontalAlignment(msimeui::HorizontalAlignment::Trailing);
    decorationBox_->AddChildAt(decoration_, 0.0f, 0.0f);
    decorationBox_->AddChildAt(decorationWord_, 0.0f, 0.0f);
    decorationWordShown_.clear();
    preedit_ = std::make_shared<msimeui::TextBlock>(L"", 14.0f, D2D1::ColorF(0xF5F5F5));
    preedit_->SetTextLayoutPadding({0.0f, 1.0f, 0.0f, 1.0f});
    preedit_->SetHorizontalAlignment(msimeui::HorizontalAlignment::Leading);
    list_ = std::make_shared<msimeui::CandidateList>(28.0f);
    list_->SetOnItemActivated([this](size_t index) {
        if (callbacks_.itemActivated)
            callbacks_.itemActivated(index);
    });
    list_->SetOnContextMenu([this](size_t index, const POINT &clientPoint) {
        if (callbacks_.itemContextMenu)
            callbacks_.itemContextMenu(index, clientPoint);
    });
    body_ = std::make_shared<msimeui::StackPanel>(kCandidateBodyRowSpacingDip);
    body_->SetPadding({0.0f, 0.0f, 0.0f, 0.0f});
    body_->AddChild(preedit_);
    pager_.reset();
    expandToggle_.reset();
    expandGrid_.reset();
    expandContent_.reset();
    expandScroller_.reset();
    expandBody_.reset();
    if (expandPanel)
    {
        expandToggle_ = std::make_shared<CandidateExpandToggle>();
        expandToggle_->SetOnClick([this]() {
            if (callbacks_.expandToggle)
                callbacks_.expandToggle();
        });
        expandGrid_ = std::make_shared<msimeui::CandidateList>(28.0f);
        expandGrid_->SetOrientation(msimeui::CandidateList::Orientation::Horizontal);
        expandGrid_->SetOnItemActivated([this](size_t index) {
            if (callbacks_.gridItemActivated)
                callbacks_.gridItemActivated(index);
        });
        expandContent_ = std::make_shared<CandidateExpandContent>(list_, expandGrid_);
        expandScroller_ = std::make_shared<msimeui::ScrollViewer>(expandContent_);
        expandBody_ = std::make_shared<CandidateExpandBody>(expandScroller_, expandContent_, expandToggle_);
        body_->AddChild(expandBody_);
    }
    else if (pageArrows)
    {
        pager_ = std::make_shared<msimeui::PagerArrows>();
        // 箭头在自己的槽位里贴右下角，槽位铺满即可（竖排是整行宽，横排是列表的整个高度）。
        pager_->SetVerticalAlignment(msimeui::VerticalAlignment::Stretch);
        pager_->SetOnClick([this](msimeui::PagerArrows::Part part) {
            if (callbacks_.pageArrow)
                callbacks_.pageArrow(part == msimeui::PagerArrows::Part::Next);
        });
    }
    if (expandBody_)
    {
        // 候选行已经放在展开区里了。
    }
    else if (pager_ && horizontal)
    {
        body_->AddChild(std::make_shared<CandidateRowWithPager>(list_, pager_));
    }
    else
    {
        // 竖排时箭头是列表下方单独的一矮行，靠右。
        body_->AddChild(list_);
        if (pager_)
            body_->AddChild(pager_);
    }
    msimeui::Brush brush;
    brush.fill = D2D1::ColorF(0x202020);
    brush.stroke = D2D1::ColorF(0x9B9B9B, 0x2E / 255.0f);
    brush.strokeWidth = 1.5f;
    brush.radiusX = 6.0f;
    brush.radiusY = 6.0f;
    card_ = std::make_shared<msimeui::Card>(brush, 5.0f);
    card_->SetHorizontalAlignment(msimeui::HorizontalAlignment::Leading);
    // 候选下方的第二行。平时不显示，body 外面这层容器量出来的就是 body 自己。
    secondaryBadge_ = std::make_shared<msimeui::TextBlock>(L"", 14.0f, D2D1::ColorF(0xE9E8E8));
    secondaryBadge_->SetTextLayoutPadding({0.0f, 0.0f, 0.0f, 0.0f});
    secondaryHint_ = std::make_shared<msimeui::TextBlock>(L"", 12.0f, D2D1::ColorF(0xE9E8E8));
    secondaryHint_->SetTextLayoutPadding({0.0f, 0.0f, 0.0f, 0.0f});
    secondaryList_ = std::make_shared<msimeui::CandidateList>(28.0f);
    secondaryList_->SetOrientation(msimeui::CandidateList::Orientation::Horizontal);
    secondaryList_->SetOnItemActivated([this](size_t index) {
        if (callbacks_.secondaryItemActivated)
            callbacks_.secondaryItemActivated(index);
    });
    secondaryRow_ = std::make_shared<CandidateSecondaryRow>(secondaryBadge_, secondaryList_, secondaryHint_);
    bodyHost_ = std::make_shared<CandidateBodyWithSecondaryRow>(body_, secondaryRow_);
    secondaryFocusApplied_ = false;
    card_->AddChild(bodyHost_);
    root_->SetHorizontalContentAlignment(msimeui::HorizontalAlignment::Leading);
    overlayGrid_ = std::make_shared<msimeui::Grid>();
    overlayGrid_->AddRow(msimeui::GridLength{msimeui::GridUnitType::Auto, 1.0f});
    overlayGrid_->AddColumn(msimeui::GridLength{msimeui::GridUnitType::Auto, 1.0f});
    for (auto *overlay : {&skinOverlayBack_, &skinOverlayFront_})
    {
        *overlay = std::make_shared<CandidateSkinOverlay>();
        (*overlay)->SetHorizontalAlignment(msimeui::HorizontalAlignment::Stretch);
        (*overlay)->SetVerticalAlignment(msimeui::VerticalAlignment::Stretch);
    }
    overlayGrid_->AddChild(skinOverlayBack_, 0, 0);
    overlayGrid_->AddChild(card_, 0, 0);
    overlayGrid_->AddChild(skinOverlayFront_, 0, 0);
    cardColumn_ = std::make_shared<msimeui::StackPanel>(0.0f);
    cardColumn_->SetHorizontalAlignment(msimeui::HorizontalAlignment::Leading);
    cardColumn_->SetHorizontalContentAlignment(msimeui::HorizontalAlignment::Stretch);
    cardColumn_->AddChild(decorationBox_);
    cardColumn_->AddChild(overlayGrid_);
    frame_ = std::make_shared<msimeui::Container>();
    frame_->SetChild(cardColumn_);
    root_->AddChild(frame_);
}

CandidateSkinScene::Result CandidateSkinScene::Apply(const Settings &settings)
{
    Result result;
    const std::filesystem::path &skinsRoot = settings.skinsRoot;
    const std::string &skinId = settings.skinId;
    const bool candLight = settings.light;
    const bool horizontalLayout = settings.horizontal;
    const CandidateSkinLayers::CandidateLayout skinLayout = horizontalLayout
                                                                ? CandidateSkinLayers::CandidateLayout::Horizontal
                                                                : CandidateSkinLayers::CandidateLayout::Vertical;
    // 外部皮肤用声明支持当前布局与主题的那一份；不支持或读不出来就回退 fluent。
    std::optional<CandidateSkinCatalog::Package> package;
    if (!CandidateSkinCatalog::IsBuiltIn(skinId))
    {
        package = CandidateSkinCatalog::LoadSupported(skinsRoot, skinId, horizontalLayout ? "horizontal" : "vertical",
                                                      candLight ? "light" : "dark");
    }
    const CandidateSkinCatalog::Package *packagePtr = package ? &*package : nullptr;
    // 自定义包的外观取自它的 base 皮肤；随后由包覆盖自己写了的键。
    const std::string baseSkin =
        package ? package->base : (CandidateSkinCatalog::IsBuiltIn(skinId) ? skinId : std::string("fluent"));
    // 翻页箭头与卷轴展开改变的是场景结构（竖排多一行、横排多一列或一块展开区），开关或排列方式变了就整棵重建，
    // 再往下套用配色与尺寸。卷轴展开只做横排；开了它就不再放翻页箭头。
    const bool expandPanel =
        horizontalLayout && CandidateSkinCatalog::ResolveExpandPanel(skinsRoot, skinId, packagePtr);
    const bool pageArrows =
        !expandPanel && CandidateSkinCatalog::ResolvePageArrows(skinsRoot, skinId, packagePtr, horizontalLayout);
    if (!built_ || pageArrows != pageArrows_ || horizontalLayout != horizontal_ || expandPanel != expandPanel_)
    {
        Build(horizontalLayout, pageArrows, expandPanel);
        result.rebuilt = true;
    }
    const bool fitContent =
        settings.fitContent || CandidateSkinCatalog::ResolveFitContent(skinsRoot, skinId, packagePtr, horizontalLayout);
    result.fitContent = fitContent;
    const float fontSize = settings.fontSize;
    // 基底的外观来自它的皮肤清单（出厂清单叠上数据目录里那份），外部皮肤再覆盖自己写了的键。
    const CandidateSkinCatalog::Package baseLook = CandidateSkinCatalog::ResolveBuiltInLook(skinsRoot, baseSkin);
    result.expandRows = package && package->expandRows
                            ? *package->expandRows
                            : baseLook.expandRows.value_or(CandidateSkinCatalog::kDefaultExpandRows);
    CandSkinTokens tokens = ResolveCandidateSkinTokens(baseLook, packagePtr, candLight, horizontalLayout, fontSize);
    const CandidateSkinCatalog::CandidateColors *packageColors =
        package ? &(candLight ? package->light : package->dark) : nullptr;
    const CandidateSkinPalette palette =
        ResolveCandidateSkinPalette(baseLook, candLight, settings.textColor, packageColors);
    tokens.surface = palette.surface;
    tokens.border = palette.border;
    tokens.text = palette.text;
    // v2 面板贴图：有它时卡片自己的底色、描边、圆角和阴影都让给贴图（同 CSS border-image）。
    const bool panelImage =
        package && package->schemaVersion >= 2 && package->borderImage && !package->borderImage->source.empty();
    result.skinAnimates = package && package->schemaVersion >= 2;
    // 面板贴图盖住整张卡片，垫系统材质没有意义。
    result.wantsBackdrop = package && !package->backdrop.empty() && package->backdrop != "none" && !panelImage;
    result.backdropActive = result.wantsBackdrop && settings.backdropAvailable;
    if (result.backdropActive)
    {
        // 色调由合成层按 Fluent 材质配方画（模糊 → 亮度层 → 色调），D2D 卡片底色此时留空。
        const bool mica = package->backdrop == "mica";
        const CandidateSkinCatalog::CandidateColors &themeColors = candLight ? package->light : package->dark;
        msimeui::BackdropMaterial &material = result.backdropMaterial;
        material.source =
            mica ? msimeui::BackdropMaterial::Source::Wallpaper : msimeui::BackdropMaterial::Source::WindowsBehind;
        material.tint = tokens.surface;
        material.tintOpacity = static_cast<float>(themeColors.backdropOpacity.value_or(tokens.surface.a));
        material.luminosityOpacity = static_cast<float>(themeColors.backdropLuminosity.value_or(mica ? 1.0 : 0.85));
    }
    {
        // 阴影跟皮肤走：light `8px 10px 24px rgba(0,0,0,.18), 2px 3px 8px rgba(0,0,0,.10)`，dark α .34/.22；
        // σ = blur ÷ 2。外部皮肤没写阴影就用基底清单的（canvas 的是 none，皮肤写了 soft / strong 才有）；
        // 面板贴图在时一律不画。
        const std::string shadow = ResolveCandidateSkinShadow(baseLook, packagePtr);
        if (shadow != "none" && !panelImage)
        {
            const float scale = ShadowAlphaScale(shadow);
            const auto alpha = [scale](float value) { return (std::min)(value * scale, 1.0f); };
            card_->SetShadowEnabled(true);
            card_->SetShadowPasses({
                {12.0f, alpha(candLight ? 0.18f : 0.34f), 8.0f, 10.0f},
                {4.0f, alpha(candLight ? 0.10f : 0.22f), 2.0f, 3.0f},
            });
            // 卡片底色半透明时阴影会透上来把毛玻璃压暗，只画在卡片外面。
            card_->SetShadowOutsideOnly(result.backdropActive);
        }
        else
        {
            card_->SetShadowEnabled(false);
        }
    }

    msimeui::CandidateList::Appearance appearance;
    appearance.fontFamily = settings.fontFamily;
    // 皮肤的 font_family 排在最前，用户配置的字体整体退为回退。
    if (package && !package->fontFamily.empty())
    {
        appearance.fallbackFontFamilies.push_back(appearance.fontFamily);
        appearance.fontFamily =
            settings.resolveFontFamily ? settings.resolveFontFamily(package->fontFamily) : Widen(package->fontFamily);
    }
    for (const auto &font : settings.fallbackFontFamilies)
        appearance.fallbackFontFamilies.push_back(font);
    appearance.itemHeight = fontSize * 1.35f + tokens.itemExtraHeight;
    appearance.itemGap = tokens.itemGap;
    appearance.fontSize = fontSize;
    appearance.labelFontSize = fontSize * tokens.labelScale;
    appearance.annotationFontSize = fontSize;
    appearance.contentPadLeft = tokens.itemPadLeft;
    appearance.contentPadRight = tokens.itemPadRight;
    // itemExtraHeight 上下各半：横排翻译换到第二行时从下半段内边距上方开始，内边距留在翻译下面。
    appearance.contentPadBottom = tokens.itemExtraHeight * 0.5f;
    appearance.textPadLeft = kCandidateNumberTextPad;
    appearance.labelGap = tokens.labelGap;
    appearance.minItemWidth = tokens.minItemWidth;
    // 收紧宽度时右侧留白与序号左侧的留白相同，卡片两边对称。
    appearance.fitContent = fitContent;
    if (fitContent)
        appearance.contentPadRight = appearance.contentPadLeft + appearance.textPadLeft;
    appearance.selectedBarWidth = tokens.selectedBarWidth;
    appearance.selectedBarHeight = fontSize * tokens.selectedBarHeightEm;
    appearance.selectedBarInside = tokens.selectedBarInside;
    appearance.showSelectedBar = tokens.showSelectedBar;
    appearance.selectedBarColor = tokens.selectedBar.a > 0.001f ? tokens.selectedBar : tokens.accent;
    appearance.cornerRadius = tokens.itemRadius;
    // 预编辑行隐藏时列表顶边才贴着卡片顶边。
    const bool preeditHidden = settings.preeditHidden;
    appearance.outerCornerRadius = tokens.outerItemRadius;
    appearance.outerTopCornersEnabled = preeditHidden;
    appearance.justifyHorizontalRows = tokens.justifyRows;
    // 隐藏的预编辑行高度为 0，但 body 仍在它和列表之间留 2px 行距；贴角皮肤把它抵掉，
    // 让首项贴着卡片的内容顶边。
    if (preeditHidden)
    {
        preedit_->SetMargin(
            {0.0f, 0.0f, 0.0f,
             tokens.outerItemRadius > 0.0f || tokens.trimHiddenPreeditGap ? -kCandidateBodyRowSpacingDip : 0.0f});
    }
    else
    {
        msimeui::Thickness preeditMargin{tokens.preeditMargin.left, tokens.preeditMargin.top,
                                         tokens.preeditMargin.right, tokens.preeditMargin.bottom};
        // v2 的 line_gap_dip 只是预编辑行与候选之间的距离，列表与翻页箭头之间仍是 body 的 2 DIP 行距，
        // 所以落在预编辑行的下外边距上，再抵掉那 2 DIP。皮肤按排布写了 preedit_margin_dip 时以它为准，
        // line_gap_dip 不再覆盖下边距（否则勾选「行距」会把皮肤调好的位置顶回去）。
        const bool skinSetPreeditMargin = package && (package->geometry.preeditMarginDip ||
                                                      (horizontalLayout ? package->horizontalGeometry.preeditMarginDip
                                                                        : package->verticalGeometry.preeditMarginDip));
        if (package && package->schemaVersion >= 2 && package->lineGapDip && !skinSetPreeditMargin)
            preeditMargin.bottom = static_cast<float>(*package->lineGapDip) - kCandidateBodyRowSpacingDip;
        preedit_->SetMargin(preeditMargin);
    }
    appearance.textColor = palette.candidateText;
    appearance.labelColor = tokens.number;
    appearance.annotationColor = palette.candidateText;
    appearance.translationColor = tokens.translation;
    appearance.rowTranslationSelected = tokens.rowTranslationSelected;
    appearance.translationSecondaryColor = tokens.translationPos;
    appearance.translationDelimiterColor = tokens.translationSeparator;
    appearance.rowTranslationSecondarySelected = tokens.rowTranslationPosSelected;
    appearance.rowTranslationDelimiterSelected = tokens.rowTranslationSeparatorSelected;
    appearance.rowFillSelected = tokens.selected;
    appearance.rowFillHover = tokens.hover;
    appearance.rowFillPressed = tokens.selected;
    appearance.rowTextSelected = tokens.rowTextSelected;
    appearance.rowLabelSelected = tokens.rowLabelSelected;
    list_->SetAppearance(appearance);
    list_->SetOrientation(horizontalLayout ? msimeui::CandidateList::Orientation::Horizontal
                                           : msimeui::CandidateList::Orientation::Vertical);
    listAppearance_ = appearance;
    {
        // 第二行的各项沿用候选的字体、行高与配色，但总是横向排开、按内容收紧，没有选中条；
        // 焦点不在这一行时也没有选中项，只有悬停与按下的底色。
        msimeui::CandidateList::Appearance rowList = appearance;
        rowList.fitContent = true;
        rowList.contentPadRight = rowList.contentPadLeft + rowList.textPadLeft;
        rowList.minItemWidth = 0.0f;
        rowList.gridColumns = 0;
        rowList.justifyHorizontalRows = false;
        rowList.outerCornerRadius = 0.0f;
        rowList.showSelectedBar = false;
        rowList.selectable = false;
        rowList.rowFillPressed = tokens.selected.a > 0.001f ? tokens.selected : tokens.hover;
        secondaryListAppearance_ = rowList;

        const D2D1_COLOR_F accent = tokens.selectedBar.a > 0.001f ? tokens.selectedBar : tokens.accent;
        CandidateSecondaryRow::Appearance rowAppearance;
        rowAppearance.gap = std::round(fontSize * 0.25f);
        rowAppearance.lineHeight = appearance.itemHeight;
        // 贴角皮肤的卡片没有内边距，这一行的下面两个角就是卡片的角，焦点框跟卡片同圆角才不会顶出去。
        rowAppearance.cornerRadius = (std::max)(tokens.itemRadius, tokens.outerItemRadius);
        rowAppearance.divider = WithAlpha(tokens.number, 0.3f);
        rowAppearance.focusFill = D2D1::ColorF(accent.r, accent.g, accent.b, 0.16f);
        rowAppearance.focusStroke = D2D1::ColorF(accent.r, accent.g, accent.b, 0.95f);
        secondaryRow_->SetAppearance(rowAppearance);
        secondaryRowAppearance_ = rowAppearance;
        for (msimeui::TextBlock *label : {secondaryBadge_.get(), secondaryHint_.get()})
        {
            label->SetFontFamily(appearance.fontFamily);
            label->SetFallbackFontFamilies(appearance.fallbackFontFamilies);
        }
        // 徽标比候选字略小；提示用序号的颜色和差不多的字号，是这一行里最不抢眼的东西。
        secondaryBadge_->SetFontSize(fontSize * 0.9f);
        secondaryBadge_->SetColor(tokens.number);
        secondaryHint_->SetFontSize((std::max)(10.0f, fontSize * 0.72f));
        secondaryHint_->SetColor(tokens.number);
        bodyHost_->SetGap(kCandidateBodyRowSpacingDip);
        bodyHost_->SetRowMayWiden(!horizontalLayout);
        bodyHost_->SetReveal(secondaryRowReveal_);
        bodyHost_->SetRowAbove(secondaryRowAbove_);
        // 场景重建或换皮肤之后把内容与焦点状态放回去。
        FillSecondaryRow();
        ApplySecondaryRowFocus(/*force=*/true);
    }
    if (pager_)
    {
        // 箭头跟着候选字号缩放，与序号差不多大；颜色用序号色，悬停底色沿用候选项的悬停色。
        msimeui::PagerArrows::Appearance pagerAppearance;
        pagerAppearance.buttonWidth = std::round(fontSize * 0.72f);
        pagerAppearance.buttonHeight = std::round(fontSize * 0.9f);
        pagerAppearance.gap = 1.0f;
        pagerAppearance.glyphSize = fontSize * 0.5f;
        pagerAppearance.strokeWidth = (std::max)(1.2f, fontSize / 13.0f);
        pagerAppearance.cornerRadius = (std::min)(3.0f, tokens.itemRadius);
        pagerAppearance.glyphColor = tokens.number;
        pagerAppearance.disabledGlyphColor = WithAlpha(tokens.number, 0.3f);
        pagerAppearance.hoverFill = tokens.hover;
        pagerAppearance.pressedFill = tokens.selected.a > 0.001f ? tokens.selected : tokens.hover;
        if (tokens.trianglePager)
        {
            // 微软拼音式：候选文字色的实心三角，按钮与候选行等高。横排时按钮更宽，前面隔一条分隔线。
            pagerAppearance.glyph = msimeui::PagerArrows::Glyph::Triangle;
            // 高 0.52em、宽 0.44em，三个角各圆掉高度的八分之三，尖端是钝的。
            pagerAppearance.glyphSize = fontSize * 0.52f;
            pagerAppearance.strokeWidth = pagerAppearance.glyphSize * 0.375f;
            pagerAppearance.cornerRadius = tokens.itemRadius;
            pagerAppearance.gap = 0.0f;
            pagerAppearance.glyphColor = palette.candidateText;
            pagerAppearance.disabledGlyphColor = WithAlpha(palette.candidateText, 0.25f);
            pagerAppearance.buttonHeight = std::round(appearance.itemHeight);
            if (horizontalLayout)
            {
                pagerAppearance.buttonWidth = std::round(fontSize * 0.96f);
                pagerAppearance.dividerWidth = 1.0f;
                pagerAppearance.dividerGap = std::round(fontSize * 0.12f);
                pagerAppearance.dividerColor = tokens.pagerDivider;
            }
            else
            {
                pagerAppearance.buttonWidth = std::round(fontSize * 0.81f);
                pagerAppearance.buttonHeight = std::round(fontSize * 1.2f);
            }
        }
        pager_->SetAppearance(pagerAppearance);
        if (horizontalLayout && tokens.trianglePager)
        {
            // 与最后一项隔 0.3em，按钮与行等高，不用再抬。
            pager_->SetMargin({std::round(fontSize * 0.3f), 0.0f, 0.0f, 0.0f});
        }
        else if (horizontalLayout)
        {
            // 横排：窄列与候选之间留一点空，箭头竖直居中在最后一行上。
            const float lift = (std::max)(0.0f, (appearance.itemHeight - pagerAppearance.buttonHeight) * 0.5f);
            pager_->SetMargin({2.0f, 0.0f, 1.0f, lift});
        }
        else
        {
            // 竖排：矮行抵掉 body 的 2px 行距，贴着最后一个候选、靠左，“‹”的左端与序号左端对齐。
            // 序号从候选行的 contentPadLeft + textPadLeft 处开始；箭头在按钮里居中，要减去它左侧的留白。
            pager_->SetHorizontalAlignment(msimeui::HorizontalAlignment::Leading);
            const float labelLeft = appearance.contentPadLeft + appearance.textPadLeft;
            const float glyphInset = (pagerAppearance.buttonWidth - pagerAppearance.GlyphWidth()) * 0.5f;
            pager_->SetMargin({labelLeft - glyphInset, -1.0f, 0.0f, 1.0f});
        }
    }
    if (expandBody_)
    {
        // 展开按钮与翻页箭头同样跟着候选字号缩放、用序号色，竖直居中在首行上。
        CandidateExpandToggle::Appearance toggleAppearance;
        toggleAppearance.buttonWidth = std::round(fontSize * 1.1f);
        toggleAppearance.buttonHeight = std::round(fontSize * 1.1f);
        toggleAppearance.glyphWidth = std::round(fontSize * 0.6f);
        toggleAppearance.strokeWidth = (std::max)(1.2f, fontSize / 13.0f);
        toggleAppearance.cornerRadius = (std::min)(4.0f, tokens.itemRadius);
        toggleAppearance.glyphColor = tokens.number;
        toggleAppearance.hoverFill = tokens.hover;
        toggleAppearance.pressedFill = tokens.selected.a > 0.001f ? tokens.selected : tokens.hover;
        expandToggle_->SetAppearance(toggleAppearance);
        expandToggle_->SetMargin(
            {2.0f, (std::max)(0.0f, (appearance.itemHeight - toggleAppearance.buttonHeight) * 0.5f), 1.0f, 0.0f});

        // 网格沿用首行的字体与行高，但没有序号、没有选中态，按等宽列排开；点中即上屏。
        msimeui::CandidateList::Appearance gridAppearance = appearance;
        // 网格没有选中项：列表内部的选中下标总落在某一格上，不关掉的话那一格（通常是第一格）
        // 永远按选中态画，悬停高亮就出不来。
        gridAppearance.selectable = false;
        gridAppearance.rowFillPressed = tokens.hover;
        gridAppearance.showSelectedBar = false;
        gridAppearance.outerCornerRadius = 0.0f;
        gridAppearance.justifyHorizontalRows = false;
        gridAppearance.fitContent = false;
        gridAppearance.minItemWidth = std::round(fontSize * 2.6f);
        gridAppearance.gridColumns = (std::max)(1, settings.pageSize);
        expandGrid_->SetAppearance(gridAppearance);

        // 细滚动条：只画滑块，不画轨道；命中区比滑块宽，好抓。
        msimeui::ScrollViewer::Appearance scrollAppearance;
        scrollAppearance.reservedWidth = 10.0f;
        scrollAppearance.trackWidth = 10.0f;
        scrollAppearance.thumbWidth = 4.0f;
        scrollAppearance.thumbInset = 2.0f;
        scrollAppearance.thumbRightInset = 2.0f;
        scrollAppearance.thumbMinLength = 20.0f;
        scrollAppearance.cornerRadius = 2.0f;
        scrollAppearance.drawTrack = false;
        scrollAppearance.thumbColor = WithAlpha(tokens.number, 0.45f);
        scrollAppearance.thumbHoverColor = WithAlpha(tokens.number, 0.85f);
        expandScroller_->SetAppearance(scrollAppearance);

        expandContent_->SetGap(appearance.itemGap);
        expandBody_->SetGeometry(result.expandRows, appearance.itemHeight, appearance.itemGap,
                                 scrollAppearance.reservedWidth);
        result.expandRowStepDip = appearance.itemHeight + appearance.itemGap;
    }
    preedit_->SetFontFamily(appearance.fontFamily);
    preedit_->SetFallbackFontFamilies(appearance.fallbackFontFamilies);
    preedit_->SetFontSize(settings.preeditFontSize);
    preedit_->SetColor(palette.preeditText);
    preedit_->SetCaretColor(tokens.preeditCaret.a > 0.001f ? tokens.preeditCaret : tokens.accent);
    preedit_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    preedit_->SetTextLayoutPadding({5.0f, 0.0f, 5.0f, 0.0f});
    // 预编辑背景与分隔线：底色带与高亮同圆角，分隔线固定 1px；有其一时预编辑行横向铺满，否则底色只包住文字。
    preedit_->SetBackground(tokens.preeditBackground, tokens.itemRadius);
    preedit_->SetBottomRule(tokens.preeditDivider, 1.0f);
    preedit_->SetHorizontalAlignment(tokens.preeditBackground.a > 0.001f || tokens.preeditDivider.a > 0.001f
                                         ? msimeui::HorizontalAlignment::Stretch
                                         : msimeui::HorizontalAlignment::Leading);

    // 装饰图是宽 width_dip、高 top_inset_dip 的盒子，底边贴着卡片顶边、不与卡片重叠，
    // 按 align 贴卡片左/中/右，图片在盒内等比居中（contain）。
    float cardMinWidthDip = fitContent ? 0.0f : kCandidateMinWidthDip;
    float decorationTopDip = 0.0f;
    std::wstring decorationPath;
    std::wstring backgroundPath;
    const std::wstring packageRoot =
        package ? (skinsRoot / std::filesystem::u8path(package->id)).wstring() + L"\\" : std::wstring();
    bool decorationShown = false;
    if (package)
    {
        decorationTopDip = static_cast<float>(package->decorationTopDip);
        if (!package->decorationImage.empty())
            decorationPath = packageRoot + Widen(package->decorationImage);
        if (!package->backgroundImage.empty())
            backgroundPath = packageRoot + Widen(package->backgroundImage);
        // 老式装饰图也支持 layouts：没写的横竖都画，写了的只在对应排布里出现。
        const bool decorationMatchesLayout = CandidateSkinLayers::MatchesLayout(package->decorationLayouts, skinLayout);
        decorationShown = !decorationPath.empty() && decorationTopDip > 0.0f && decorationMatchesLayout;
        cardMinWidthDip = (std::max)(cardMinWidthDip, static_cast<float>(package->minWidthDip));
        cardMinWidthDip = (std::max)(cardMinWidthDip, static_cast<float>(tokens.minWidthDip));
        // 这张装饰图不在当前排布里时不占最小宽度。
        if (decorationShown)
            cardMinWidthDip = (std::max)(cardMinWidthDip, static_cast<float>(package->decorationWidthDip));
    }
    result.cardMinWidthDip = cardMinWidthDip;
    // 外框上方留给阴影的空白与装饰盒重叠，装饰盒高过它时不再额外留白。
    msimeui::Thickness framePad = settings.framePadding;
    decorationCandidate_.reset();
    decorationWordShown_.clear();
    decorationWord_->SetText(L"");
    if (!decorationShown)
    {
        decorationBoxWidthDip_ = 0.0f;
        decorationBoxHeightDip_ = 0.0f;
        decorationBox_->SetHeight(0.0f);
        decorationBox_->SetWidth(0.0f);
        decoration_->SetHeight(0.0f);
        decoration_->ClearWidth();
        decoration_->SetSource(L"");
    }
    else
    {
        decorationBoxWidthDip_ = static_cast<float>(package->decorationWidthDip);
        decorationBoxHeightDip_ = decorationTopDip;
        decoration_->SetSource(decorationPath);
        decoration_->SetHeight(decorationBoxHeightDip_);
        decoration_->SetWidth(decorationBoxWidthDip_);
        decorationBox_->SetHeight(decorationBoxHeightDip_);
        decorationBox_->SetWidth(decorationBoxWidthDip_);
        decorationBox_->SetHorizontalAlignment(DecorationAlignment(package->decorationAlign));
        framePad.top = (std::max)(0.0f, framePad.top - decorationTopDip);
        decorationCandidate_ = package->decorationCandidate;
        if (decorationCandidate_)
        {
            decorationWord_->SetFontFamily(appearance.fontFamily);
            decorationWord_->SetFallbackFontFamilies(appearance.fallbackFontFamilies);
            decorationWord_->SetColor(
                ParseCandidateCssColor(decorationCandidate_->color, D2D1::ColorF(D2D1::ColorF::White)));
        }
    }
    // v2 挂件挂在卡片外沿，要按 outer_insets_dip 往四边多留出空白，否则立绘被裁掉。
    const CandidateSkinCatalog::InsetsDip *outerInsets =
        package ? CandidateSkinLayers::ResolveOuterInsets(*package, skinLayout) : nullptr;
    if (outerInsets)
    {
        const CandidateSkinCatalog::InsetsDip &outer = *outerInsets;
        framePad.left += static_cast<float>(outer.left);
        framePad.right += static_cast<float>(outer.right);
        framePad.top += static_cast<float>(outer.top);
        framePad.bottom += static_cast<float>(outer.bottom);
    }
    frame_->SetPadding(framePad);

    // v2 自由挂件交给两层 overlay 绘制，都测量为 0、不参与卡片布局：z_index 低于 kDecorationFrontZIndex 的
    // 在卡片之前绘制（面板之下），其余在卡片之后（面板与文字之上）。同层按 z_index、再按声明顺序叠放。
    {
        CandidateSkinLayers::Layers layers;
        if (package && package->schemaVersion >= 2)
        {
            // 挂件可以声明 layouts，横竖各用自己那一套；没声明的横竖都画。
            layers = CandidateSkinLayers::SplitDecorations(package->freeDecorations, skinLayout);
        }
        skinOverlayBack_->SetItems(OverlayItems(layers.below, packageRoot));
        skinOverlayFront_->SetItems(OverlayItems(layers.above, packageRoot));
    }

    msimeui::Brush brush;
    brush.fill = tokens.surface;
    // 有系统材质时色调已经画在合成层里，卡片不再叠底色；皮肤要材质却用不上（透明效果关闭或系统不支持）时
    // 把半透明底色补成不透明，免得直接透出后面的窗口。
    if (result.backdropActive)
        brush.fill.a = 0.0f;
    else if (result.wantsBackdrop)
        brush.fill.a = 1.0f;
    brush.stroke = tokens.border;
    brush.strokeWidth = tokens.borderWidth;
    brush.radiusX = tokens.radius;
    brush.radiusY = tokens.radius;
    if (panelImage)
    {
        brush.fill = D2D1::ColorF(0, 0.0f);
        brush.stroke = D2D1::ColorF(0, 0.0f);
        brush.strokeWidth = 0.0f;
        brush.radiusX = 0.0f;
        brush.radiusY = 0.0f;
    }
    card_->SetBrush(brush);
    if (package && package->schemaVersion >= 2)
    {
        // 内容从面板外缘量起：content_insets_dip，或九宫格边宽加基底内边距，不会压到边框贴图上。
        const msimeui::Thickness contentPadding =
            ToThickness(CandidateSkinLayers::ResolveContentPadding(*package, tokens.containerPad, skinLayout));
        card_->SetPadding(contentPadding);
        cardPaddingX_ = contentPadding.left + contentPadding.right;
    }
    else
    {
        card_->SetPadding(tokens.containerPad);
        cardPaddingX_ = tokens.containerPad * 2.0f;
    }
    SetCardMinWidth(cardMinWidthDip);
    SetSecondaryRowCardWidthCap(secondaryRowCardWidthCap_);
    if (frame_)
    {
        msimeui::Thickness margin = frame_->GetMargin();
        margin.top = leadingSpace_;
        frame_->SetMargin(margin);
    }
    if (panelImage)
    {
        // CSS border-image 语义：切片以源图像素计，边宽以 DIP 计，fill 决定是否画中心块，
        // repeat 决定中段是拉伸还是平铺（stretch / repeat / round / space）。横排、竖排各有自己的
        // 覆盖子表时换那张图和它自己的几何；浅色主题有 light_source 时再换主题图。
        const CandidateSkinCatalog::BorderImage *borderImage =
            CandidateSkinLayers::ResolveBorderImage(*package, skinLayout);
        const CandidateSkinLayers::NineSlice nine = CandidateSkinLayers::ResolveNineSlice(*borderImage);
        card_->SetBackgroundNineSlice(
            packageRoot + Widen(CandidateSkinCatalog::BorderImageSource(*borderImage, candLight)),
            msimeui::NineSlice{ToThickness(nine.slice), ToThickness(nine.width), nine.fill,
                               ToNineSliceRepeat(nine.repeatX), ToNineSliceRepeat(nine.repeatY)},
            1.0f);
    }
    else
    {
        card_->SetBackgroundImage(backgroundPath, BackgroundStretch(package ? package->backgroundFit : ""),
                                  package ? static_cast<float>(package->backgroundOpacity) : 1.0f);
    }
    result.tokens = tokens;
    result.palette = palette;
    return result;
}

void CandidateSkinScene::SetCardMinWidth(float minWidthDip)
{
    if (!card_)
        return;
    card_->SetMinWidth(minWidthDip);
    if (bodyHost_)
        bodyHost_->SetRowWidthFloor(minWidthDip - cardPaddingX_);
}

void CandidateSkinScene::SetSecondaryRowAbove(bool above)
{
    secondaryRowAbove_ = above;
    if (bodyHost_)
        bodyHost_->SetRowAbove(above);
}

void CandidateSkinScene::SetSecondaryRowCardWidthCap(float cardWidthDip)
{
    secondaryRowCardWidthCap_ = (std::max)(cardWidthDip, 0.0f);
    if (bodyHost_)
        bodyHost_->SetRowWidthCap(
            secondaryRowCardWidthCap_ > 0.0f ? (std::max)(secondaryRowCardWidthCap_ - cardPaddingX_, 1.0f) : 0.0f);
}

bool CandidateSkinScene::SetLeadingSpace(float dip)
{
    dip = (std::max)(dip, 0.0f);
    if (std::fabs(leadingSpace_ - dip) < 0.01f)
        return false;
    leadingSpace_ = dip;
    if (frame_)
    {
        msimeui::Thickness margin = frame_->GetMargin();
        margin.top = leadingSpace_;
        frame_->SetMargin(margin);
    }
    return true;
}

float CandidateSkinScene::SecondaryRowSingleLineExtent() const
{
    if (!secondaryRow_)
        return 0.0f;
    return kCandidateBodyRowSpacingDip + secondaryRowAppearance_.topInset + secondaryRowAppearance_.lineHeight +
           secondaryRowAppearance_.bottomInset;
}

float CandidateSkinScene::SecondaryRowExtent() const
{
    return bodyHost_ ? bodyHost_->RowExtent() : 0.0f;
}

void CandidateSkinScene::SetSecondaryRow(const SecondaryRow &row)
{
    secondaryRowData_ = row;
    FillSecondaryRow();
    ApplySecondaryRowFocus(/*force=*/false);
}

void CandidateSkinScene::SetSecondaryRowReveal(float progress)
{
    secondaryRowReveal_ = (std::clamp)(progress, 0.0f, 1.0f);
    if (bodyHost_)
        bodyHost_->SetReveal(secondaryRowReveal_);
}

void CandidateSkinScene::FillSecondaryRow()
{
    if (!secondaryRow_)
        return;
    const SecondaryRow &row = secondaryRowData_;
    secondaryBadge_->SetText(row.badge);
    secondaryHint_->SetText(row.hint);
    std::vector<msimeui::CandidateList::Item> items;
    items.reserve(row.items.size());
    for (size_t i = 0; i < row.items.size(); ++i)
    {
        msimeui::CandidateList::Item item;
        item.label = std::to_wstring(i + 1);
        item.text = row.items[i];
        items.push_back(std::move(item));
    }
    secondaryList_->SetItems(std::move(items));
    // 焦点在这一行时第一项是当前项（空格选它）。
    secondaryList_->SetSelectedIndex(0);
    secondaryRow_->SetParts(!row.badge.empty(), !row.hint.empty());
    secondaryRow_->ResetWidestItemWidth();
    bodyHost_->SetRowShown(!row.items.empty());
    bodyHost_->InvalidateMeasure();
}

void CandidateSkinScene::ApplySecondaryRowFocus(bool force)
{
    if (!secondaryRow_ || !list_)
        return;
    const bool focused = secondaryRowData_.focused && !secondaryRowData_.items.empty();
    if (!force && focused == secondaryFocusApplied_)
        return;
    // Apply 刚给候选列表设过完整外观；焦点没在第二行时不必再设一遍（SetAppearance 会清掉文字缓存）。
    if (focused || secondaryFocusApplied_)
    {
        msimeui::CandidateList::Appearance candidates = listAppearance_;
        if (focused)
        {
            // 候选行的高亮减弱：底色变淡、不用选中行的文字色、去掉选中条。尺寸不变，候选不会挪动。
            candidates.rowFillSelected.a *= 0.4f;
            candidates.rowTextSelected.a = 0.0f;
            candidates.rowLabelSelected.a = 0.0f;
            candidates.rowTranslationSelected.a = 0.0f;
            candidates.showSelectedBar = false;
        }
        list_->SetAppearance(candidates);
    }
    secondaryFocusApplied_ = focused;
    msimeui::CandidateList::Appearance rowList = secondaryListAppearance_;
    rowList.selectable = focused;
    secondaryList_->SetAppearance(rowList);
    // 列表换了外观会自己重排；这一行跟着重排一次，两边的排版状态才一致。
    secondaryRow_->ResetWidestItemWidth();
    secondaryRow_->SetFocused(focused);
}

void CandidateSkinScene::SetDecorationCandidates(const std::vector<PageWord> &page, size_t selectedIndex)
{
    if (!decorationWord_)
        return;
    std::wstring word;
    if (decorationCandidate_)
    {
        const size_t index =
            decorationCandidate_->index == 0 ? selectedIndex : static_cast<size_t>(decorationCandidate_->index - 1);
        if (index < page.size())
            word = decorationCandidate_->stripBadge ? page[index].text : page[index].text + page[index].badge;
    }
    if (word == decorationWordShown_)
        return;
    decorationWordShown_ = word;
    decorationWord_->SetText(word);
    if (word.empty())
        return;
    const CandidateSkinCatalog::DecorationCandidate &style = *decorationCandidate_;
    // 先按皮肤字号量出一行的宽度，宽过上限就按比例缩小字号，最小到 min_font_size_dip。
    const msimeui::SizeF unbounded = {10000.0f, 10000.0f};
    float fontSize = static_cast<float>(style.fontSizeDip);
    decorationWord_->ClearWidth();
    decorationWord_->ClearHeight();
    decorationWord_->SetFontSize(fontSize);
    msimeui::SizeF size = decorationWord_->MeasureInLayout(unbounded);
    const float limit = style.maxWidthDip > 0.0 ? static_cast<float>(style.maxWidthDip) : decorationBoxWidthDip_;
    const float minFontSize = (std::min)(fontSize, static_cast<float>(style.minFontSizeDip));
    if (size.width > limit && size.width > 0.0f && fontSize > minFontSize)
    {
        fontSize = (std::max)(minFontSize, fontSize * limit / size.width);
        decorationWord_->SetFontSize(fontSize);
        size = decorationWord_->MeasureInLayout(unbounded);
    }
    // 定死量出来的尺寸：装饰框比词窄时词照样画成一行（超出框的部分照画），不在框宽处折行。
    decorationWord_->SetWidth(std::ceil(size.width));
    decorationWord_->SetHeight(std::ceil(size.height));
    float x = static_cast<float>(style.offsetXDip);
    if (style.alignH == "center")
        x += (decorationBoxWidthDip_ - size.width) * 0.5f;
    else if (style.alignH == "right")
        x += decorationBoxWidthDip_ - size.width;
    float y = static_cast<float>(style.offsetYDip);
    if (style.alignV == "center")
        y += (decorationBoxHeightDip_ - size.height) * 0.5f;
    else if (style.alignV == "bottom")
        y += decorationBoxHeightDip_ - size.height;
    decorationBox_->SetChildPosition(decorationWord_.get(), x, y);
}
