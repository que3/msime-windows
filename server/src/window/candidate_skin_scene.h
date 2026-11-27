#pragma once

#include "skin/candidate_skin_catalog.h"
#include "window/candidate_skin_palette.h"
#include "window/candidate_skin_tokens.h"

#include "msimeui/Controls.h"
#include "msimeui/DeviceResources.h"
#include "msimeui/Layout.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class CandidateSkinOverlay;

// 卷轴展开皮肤在候选行右端的展开按钮：收起时画“∨”，展开时画“∧”。按钮贴在槽位的右上角，
// 竖直位置由外边距对齐到首行中间。
class CandidateExpandToggle : public msimeui::Visual
{
  public:
    struct Appearance
    {
        float buttonWidth = 14.0f;
        float buttonHeight = 14.0f;
        // 折线的宽度；高度是宽度的一半。
        float glyphWidth = 8.0f;
        float strokeWidth = 1.3f;
        float cornerRadius = 3.0f;
        D2D1_COLOR_F glyphColor = D2D1::ColorF(0xE9E8E8, 0.8f);
        D2D1_COLOR_F hoverFill = D2D1::ColorF(0x414141);
        D2D1_COLOR_F pressedFill = D2D1::ColorF(0x353535);
    };

    void SetAppearance(const Appearance &appearance);
    void SetExpanded(bool expanded);
    void SetOnClick(std::function<void()> handler);
    void SetHoverEnabled(bool enabled);

    msimeui::SizeF Measure(const msimeui::SizeF &availableSize) override;
    void Arrange(const msimeui::RectF &finalRect) override;
    void Render(msimeui::DeviceResources &deviceResources) override;
    bool HitTest(const msimeui::PointF &point) const override;
    bool OnMouseDown(const POINT &point, WPARAM keyState) override;
    bool OnMouseUp(const POINT &point, WPARAM keyState) override;
    bool OnMouseMove(const POINT &point, WPARAM keyState) override;
    void OnMouseLeave() override;
    HCURSOR GetCursor() const override;

  private:
    msimeui::RectF Box() const;

    Appearance appearance_{};
    bool expanded_ = false;
    bool hoverEnabled_ = true;
    bool hovered_ = false;
    bool pressed_ = false;
    std::function<void()> onClick_;
};

// 卷轴展开皮肤滚动区里的内容：首行（当前页）在上，展开时下面接后续候选的网格，两者一起滚动。
// 收起或网格为空时只有首行。
class CandidateExpandContent : public msimeui::Panel
{
  public:
    CandidateExpandContent(std::shared_ptr<msimeui::CandidateList> list, std::shared_ptr<msimeui::CandidateList> grid);

    void SetShowGrid(bool show);
    bool ShowsGrid() const;
    void SetGap(float gap);
    float GetGap() const;
    // 最近一次测量出的首行高度。
    float GetListExtent() const;

    msimeui::SizeF Measure(const msimeui::SizeF &availableSize) override;
    void Arrange(const msimeui::RectF &finalRect) override;
    void Render(msimeui::DeviceResources &deviceResources) override;

  private:
    msimeui::CandidateList *list_ = nullptr;
    msimeui::CandidateList *grid_ = nullptr;
    bool showGrid_ = false;
    float gap_ = 2.0f;
    float listExtent_ = 0.0f;
    float gridExtent_ = 0.0f;
};

// 卷轴展开皮肤的候选区：左边是滚动区（首行加网格），右边一窄列放展开按钮，按钮不随内容滚动。
// 滚动区宽度跟首行走，展开时高度按「首行 + visibleRows 行网格」封顶，内容不足时收紧；
// 出现滚动条时再加上滚动条占的宽度，首行不会因此被挤到换行。
class CandidateExpandBody : public msimeui::Panel
{
  public:
    CandidateExpandBody(std::shared_ptr<msimeui::ScrollViewer> scroller,
                        std::shared_ptr<CandidateExpandContent> content, std::shared_ptr<msimeui::Visual> toggle);

    void SetGeometry(int visibleRows, float rowHeight, float rowGap, float scrollbarReserve);

    msimeui::SizeF Measure(const msimeui::SizeF &availableSize) override;
    void Arrange(const msimeui::RectF &finalRect) override;
    void Render(msimeui::DeviceResources &deviceResources) override;

  private:
    msimeui::ScrollViewer *scroller_ = nullptr;
    CandidateExpandContent *content_ = nullptr;
    msimeui::Visual *toggle_ = nullptr;
    int visibleRows_ = CandidateSkinCatalog::kDefaultExpandRows;
    float rowHeight_ = 28.0f;
    float rowGap_ = 2.0f;
    float scrollbarReserve_ = 10.0f;
    float toggleWidth_ = 0.0f;
    float viewport_ = 0.0f;
};

// 候选旁边的第二行：行首一个徽标，然后是横向排开的若干项（各带序号，一行放不下就换到下一行），行尾在放得下时
// 有一句提示；靠候选的那一边一条分隔线（通常是上沿，排在候选上方时是下沿）。有焦点时整行铺底色并描边，
// 表示数字键和空格现在选的是这一行。这一行是什么内容由调用方决定，这里只管摆放和绘制。
class CandidateSecondaryRow : public msimeui::Panel
{
  public:
    struct Appearance
    {
        // 徽标、各项、提示之间的空。
        float gap = 4.0f;
        // 分隔线到内容、内容到下沿的空。
        float topInset = 3.0f;
        float bottomInset = 0.0f;
        // 第一行的高度（与候选项等高），徽标和提示在这一行里竖直居中。
        float lineHeight = 28.0f;
        float cornerRadius = 4.0f;
        // 行尾提示离右沿的空：有焦点时右沿是描边，提示不能贴上去。
        float hintInset = 4.0f;
        float focusStrokeWidth = 1.2f;
        D2D1_COLOR_F divider = D2D1::ColorF(0xE9E8E8, 0.2f);
        D2D1_COLOR_F focusFill = D2D1::ColorF(0x6B69D6, 0.14f);
        D2D1_COLOR_F focusStroke = D2D1::ColorF(0x6B69D6, 0.9f);
    };

    CandidateSecondaryRow(std::shared_ptr<msimeui::TextBlock> badge, std::shared_ptr<msimeui::CandidateList> list,
                          std::shared_ptr<msimeui::TextBlock> hint);

    void SetAppearance(const Appearance &appearance);
    // 徽标、提示有没有内容；没有内容的那一段不占位置。
    void SetParts(bool hasBadge, bool hasHint);
    void SetFocused(bool focused);
    bool IsFocused() const;
    // 分隔线画在下沿（这一行排在候选上方时）。上下两处留白随之对调，内容离分隔线的距离不变。
    void SetDividerAtBottom(bool bottom);
    // 最近一次排版里行尾提示有没有画出来（只有各项排成一行、且后面还放得下时才画）。
    bool HintShown() const;
    // 让最宽的那一项不必在自己里面折行所需的宽度：徽标加上最宽一项的自然宽度。算一次记住，
    // 内容或外观变了（ResetWidestItemWidth、SetAppearance、SetParts）才重算。
    float WidestItemWidth();
    // 各项的文字或字体变了之后调。同时让这一行重新排版。
    void ResetWidestItemWidth();

    msimeui::SizeF Measure(const msimeui::SizeF &availableSize) override;
    void Arrange(const msimeui::RectF &finalRect) override;
    void Render(msimeui::DeviceResources &deviceResources) override;

  private:
    // 内容区上方的留白：靠分隔线的那一侧是 topInset，另一侧是 bottomInset。
    float LeadingInset() const;
    float TrailingInset() const;

    msimeui::TextBlock *badge_ = nullptr;
    msimeui::CandidateList *list_ = nullptr;
    msimeui::TextBlock *hint_ = nullptr;
    Appearance appearance_{};
    bool focused_ = false;
    bool dividerAtBottom_ = false;
    bool hasBadge_ = false;
    bool hasHint_ = false;
    bool hintShown_ = false;
    msimeui::SizeF badgeSize_{};
    msimeui::SizeF listSize_{};
    msimeui::SizeF hintSize_{};
    float measuredWidth_ = -1.0f;
    float widestItemWidth_ = -1.0f;
};

// 卡片里的内容：body（预编辑行、候选、翻页箭头）与第二行。第二行平时在 body 下面；SetRowAbove 时在上面
// （卡片在光标上方时：卡片贴着光标那一边的是 body，第二行往远离光标的一边长，候选在屏幕上不挪）。
// 第二行不显示时量出来的尺寸就是 body 的尺寸，卡片与没有这个容器时一模一样。
// 横排：显示时只加高度。第二行按 body 的宽度（不小于卡片最小宽度留给内容的那一段）排，放不下的换行，卡片不因它
// 变宽——横排的候选、翻页箭头都按卡片宽度摆，卡片一变宽它们就会挪。
// 竖排（SetRowMayWiden）：候选靠左、每行铺满卡片宽度，卡片变宽不挪动任何候选，所以允许第二行把卡片撑到
// 「最宽的一项不必在自己里面折行」那么宽（不超过 SetRowWidthCap 给的上限）；各项仍然一行放不下就换行。
// reveal 是展开进度（0–1）：第二行始终按最终的样子排在 body 旁边，卡片按进度长大，把它露出来，没露出的部分
// 裁掉、也点不到。
class CandidateBodyWithSecondaryRow : public msimeui::Panel
{
  public:
    CandidateBodyWithSecondaryRow(std::shared_ptr<msimeui::Visual> body, std::shared_ptr<CandidateSecondaryRow> row);

    void SetRowShown(bool shown);
    bool RowShown() const;
    void SetReveal(float progress);
    float Reveal() const;
    void SetGap(float gap);
    void SetRowWidthFloor(float width);
    void SetRowMayWiden(bool mayWiden);
    // 竖排第二行最多把内容撑到多宽（0 为不另设上限）。调用方按卡片右边离屏幕边缘还有多少地方给：卡片变宽
    // 之后不必为了留在屏幕里往左挪。
    void SetRowWidthCap(float width);
    void SetRowAbove(bool above);
    bool RowAbove() const;
    // 第二行完全展开时占的高度（含它与 body 之间的行距）；没有第二行时为 0。
    float RowExtent() const;

    msimeui::SizeF Measure(const msimeui::SizeF &availableSize) override;
    void Arrange(const msimeui::RectF &finalRect) override;
    void Render(msimeui::DeviceResources &deviceResources) override;
    msimeui::Visual *FindVisualAt(const msimeui::PointF &point) override;
    msimeui::Visual *FindFocusableAt(const msimeui::PointF &point) override;

  private:
    bool RowParticipates() const;

    msimeui::Visual *body_ = nullptr;
    CandidateSecondaryRow *row_ = nullptr;
    bool rowShown_ = false;
    bool rowMayWiden_ = false;
    bool rowAbove_ = false;
    float reveal_ = 1.0f;
    float gap_ = 2.0f;
    float rowWidthFloor_ = 0.0f;
    float rowWidthCap_ = 0.0f;
    // 第二行排版用的宽度（展开途中也是最终宽度）。
    float rowWidth_ = 0.0f;
    msimeui::SizeF bodySize_{};
    msimeui::SizeF rowSize_{};
};

// 候选框的整棵 msimeui 场景与套皮肤的逻辑：外框（留给阴影与挂件的空白）→ 装饰图 + 卡片（底色、描边、阴影、
// 背景图或九宫格面板图，下层 / 上层挂件）→ 预编辑行与候选列表（翻页箭头或卷轴展开区）。
// 候选窗（CandidatePresenter）与设置页的皮肤预览共用它，所以两边画出来的一模一样；
// 这里不碰窗口、配置与全局主题，所需的一切都由 Settings 传进来。
class CandidateSkinScene
{
  public:
    // 套一次皮肤需要的全部输入。
    struct Settings
    {
        std::filesystem::path skinsRoot;
        std::string skinId;
        bool light = false;
        bool horizontal = false;
        float fontSize = 16.0f;
        float preeditFontSize = 16.0f;
        // 候选字体与回退字体（皮肤的 font_family 会排到最前）。
        std::wstring fontFamily;
        std::vector<std::wstring> fallbackFontFamilies;
        // 皮肤的 font_family 换算成可用字体名，由调用方决定怎么解析；为空时原样使用。
        std::function<std::wstring(const std::string &)> resolveFontFamily;
        // 设置里的候选文字色（auto 不覆盖）。
        std::string textColor = "auto";
        // 预编辑行隐藏（preedit_style = empty）。
        bool preeditHidden = false;
        // 设置里强制收紧宽度；皮肤自己也可以开。
        bool fitContent = false;
        int pageSize = 6;
        // 外框四周的留白：候选窗留给阴影，设置页预览不留。
        msimeui::Thickness framePadding{32.0f, 20.0f, 32.0f, 40.0f};
        // 能用系统材质（亚克力 / 云母）时为真；为假时要材质的皮肤退回不透明底色。
        bool backdropAvailable = false;
    };

    // 用户在场景里的操作，由调用方接到候选窗的消息或忽略（设置页预览）。
    struct Callbacks
    {
        std::function<void(size_t)> itemActivated;
        std::function<void(size_t, const POINT &)> itemContextMenu;
        std::function<void(bool next)> pageArrow;
        std::function<void()> expandToggle;
        std::function<void(size_t)> gridItemActivated;
        // 点了第二行里的第几项。
        std::function<void(size_t)> secondaryItemActivated;
    };

    // 套完皮肤后调用方要知道的结果。
    struct Result
    {
        // 场景结构变了（排列方式、翻页箭头、卷轴展开），控件都是新建的。
        bool rebuilt = false;
        CandSkinTokens tokens;
        CandidateSkinPalette palette{};
        bool skinAnimates = false;
        bool wantsBackdrop = false;
        bool backdropActive = false;
        msimeui::BackdropMaterial backdropMaterial;
        float cardMinWidthDip = 160.0f;
        bool fitContent = false;
        int expandRows = CandidateSkinCatalog::kDefaultExpandRows;
        float expandRowStepDip = 30.0f;
    };

    // 当前页的一个候选：词本身与后面的标注（如整句模型名）。
    struct PageWord
    {
        std::wstring text;
        std::wstring badge;
    };

    // 候选下方的第二行（候选窗用它放 AI 建议）。items 为空就是不显示，场景与没有这一行时完全相同。
    struct SecondaryRow
    {
        std::wstring badge;
        std::vector<std::wstring> items;
        std::wstring hint;
        // 焦点在这一行：整行高亮、第一项是当前项，候选行的高亮减弱。
        bool focused = false;
    };

    explicit CandidateSkinScene(Callbacks callbacks = {});

    Result Apply(const Settings &settings);
    // 皮肤开了 candidate_overlay 时，按它指定的第几个候选从当前页取词画到装饰图上，太宽就缩字号；
    // 其余皮肤什么也不画。selectedIndex 是当前页高亮的候选。
    void SetDecorationCandidates(const std::vector<PageWord> &page, size_t selectedIndex);

    // 换第二行的内容与焦点；皮肤或排列方式变了之后（Apply）内容保留。
    void SetSecondaryRow(const SecondaryRow &row);
    // 第二行的展开进度（0–1），调用方做动画时逐帧设置；1 是完全展开。
    void SetSecondaryRowReveal(float progress);
    // 卡片的最小宽度。调用方要改它（同一输入里卡片只增不减）时走这里，第二行按同一宽度排。
    void SetCardMinWidth(float minWidthDip);
    // 第二行排在候选上方（卡片在光标上方时）还是下方。换皮肤之后保留。
    void SetSecondaryRowAbove(bool above);
    // 竖排时第二行最多把卡片撑到多宽（DIP，0 为不另设上限）。换皮肤之后保留。
    void SetSecondaryRowCardWidthCap(float cardWidthDip);
    // 卡片上方额外留出的透明空白（DIP）。第二行在上方展开时，调用方用它让宿主窗口在动画途中不必挪动：
    // 空白与展开出来的高度此消彼长，卡片的下沿与候选在屏幕上始终不动。
    // 返回空白有没有变；变了要重新排版。
    bool SetLeadingSpace(float dip);
    // 第二行完全展开、只占一行时会让卡片多出的高度。调用方据此提前决定卡片放在光标哪一边。
    float SecondaryRowSingleLineExtent() const;
    // 第二行完全展开时让卡片多出的高度（按最近一次排版）；没有第二行时为 0。
    float SecondaryRowExtent() const;
    bool HasSecondaryRow() const
    {
        return !secondaryRowData_.items.empty();
    }
    const std::shared_ptr<CandidateSecondaryRow> &SecondaryRowVisual() const
    {
        return secondaryRow_;
    }
    const std::shared_ptr<msimeui::CandidateList> &SecondaryList() const
    {
        return secondaryList_;
    }

    // 场景的根（外框所在的竖排面板）；第一次 Apply 之前为空。
    const std::shared_ptr<msimeui::StackPanel> &Root() const
    {
        return root_;
    }
    const std::shared_ptr<msimeui::Card> &CardVisual() const
    {
        return card_;
    }
    const std::shared_ptr<msimeui::TextBlock> &Preedit() const
    {
        return preedit_;
    }
    const std::shared_ptr<msimeui::CandidateList> &List() const
    {
        return list_;
    }
    const std::shared_ptr<msimeui::PagerArrows> &Pager() const
    {
        return pager_;
    }
    const std::shared_ptr<CandidateExpandToggle> &ExpandToggle() const
    {
        return expandToggle_;
    }
    const std::shared_ptr<msimeui::CandidateList> &ExpandGrid() const
    {
        return expandGrid_;
    }
    const std::shared_ptr<CandidateExpandContent> &ExpandContent() const
    {
        return expandContent_;
    }
    const std::shared_ptr<msimeui::ScrollViewer> &ExpandScroller() const
    {
        return expandScroller_;
    }
    const std::shared_ptr<CandidateExpandBody> &ExpandBody() const
    {
        return expandBody_;
    }

  private:
    void Build(bool horizontal, bool pageArrows, bool expandPanel);
    void FillSecondaryRow();
    void ApplySecondaryRowFocus(bool force);

    Callbacks callbacks_;
    bool built_ = false;
    bool horizontal_ = false;
    bool pageArrows_ = false;
    bool expandPanel_ = false;
    std::shared_ptr<msimeui::StackPanel> root_;
    // 装饰框：装饰图铺满，叠加的候选词按皮肤的对齐与偏移摆在上面。
    std::shared_ptr<msimeui::OverlayPanel> decorationBox_;
    std::shared_ptr<msimeui::Image> decoration_;
    std::shared_ptr<msimeui::TextBlock> decorationWord_;
    // 当前皮肤的叠加设置；皮肤没装饰图或没开 candidate_overlay 时为空。
    std::optional<CandidateSkinCatalog::DecorationCandidate> decorationCandidate_;
    float decorationBoxWidthDip_ = 0.0f;
    float decorationBoxHeightDip_ = 0.0f;
    // 正画着的词：同一个词不再重新量字号。
    std::wstring decorationWordShown_;
    std::shared_ptr<msimeui::Card> card_;
    // 卡片与 v2 挂件层放在同一格里：挂件层测量为 0，格子仍由卡片决定，挂件按 anchor 画到卡片外沿。
    // 网格按子元素顺序绘制：下层挂件、卡片、上层挂件。
    std::shared_ptr<msimeui::Grid> overlayGrid_;
    std::shared_ptr<CandidateSkinOverlay> skinOverlayBack_;
    std::shared_ptr<CandidateSkinOverlay> skinOverlayFront_;
    // 装饰图与卡片同列：列宽即卡片宽，装饰图在列内按 align 对齐。
    std::shared_ptr<msimeui::StackPanel> cardColumn_;
    std::shared_ptr<msimeui::Container> frame_;
    std::shared_ptr<msimeui::StackPanel> body_;
    std::shared_ptr<msimeui::TextBlock> preedit_;
    std::shared_ptr<msimeui::CandidateList> list_;
    std::shared_ptr<msimeui::PagerArrows> pager_;
    std::shared_ptr<CandidateExpandToggle> expandToggle_;
    std::shared_ptr<msimeui::CandidateList> expandGrid_;
    std::shared_ptr<CandidateExpandContent> expandContent_;
    std::shared_ptr<msimeui::ScrollViewer> expandScroller_;
    std::shared_ptr<CandidateExpandBody> expandBody_;
    // 第二行：徽标、列表、提示，以及把它接在 body 下面的容器。
    std::shared_ptr<msimeui::TextBlock> secondaryBadge_;
    std::shared_ptr<msimeui::CandidateList> secondaryList_;
    std::shared_ptr<msimeui::TextBlock> secondaryHint_;
    std::shared_ptr<CandidateSecondaryRow> secondaryRow_;
    std::shared_ptr<CandidateBodyWithSecondaryRow> bodyHost_;
    SecondaryRow secondaryRowData_;
    float secondaryRowReveal_ = 1.0f;
    bool secondaryRowAbove_ = false;
    float secondaryRowCardWidthCap_ = 0.0f;
    float leadingSpace_ = 0.0f;
    CandidateSecondaryRow::Appearance secondaryRowAppearance_{};
    // 候选列表与第二行列表在「焦点在候选行」时的外观；焦点换到第二行时从它们派生。
    msimeui::CandidateList::Appearance listAppearance_{};
    msimeui::CandidateList::Appearance secondaryListAppearance_{};
    bool secondaryFocusApplied_ = false;
    // 卡片左右内边距之和：卡片最小宽度减去它是内容的最小宽度。
    float cardPaddingX_ = 0.0f;
};

// body（预编辑行、候选列表、竖排翻页行）各行之间的固定行距。
inline constexpr float kCandidateBodyRowSpacingDip = 2.0f;
// 卡片默认的最小宽度；皮肤的 min_width_dip 与装饰图宽度可以把它撑大，fit_content 时没有。
inline constexpr float kCandidateMinWidthDip = 160.0f;
