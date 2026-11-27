#include "window/candidate_presenter.h"

#include "config/ime_config.h"
#include "defines/defines.h"
#include "defines/globals.h"
#include "global/globals.h"
#include "ipc/event_listener.h"
#include "ipc/ipc.h"
#include "log/candidate_diag_log.h"
#include "skin/candidate_skin_catalog.h"
#include "window/candidate_skin_layers.h"
#include "window/candidate_menu_placement.h"
#include "window/candidate_skin_overlay.h"
#include "utils/common_utils.h"
#include "utils/dr_dict_lookup.h"
#include "utils/ime_utils.h"
#include "utils/window_utils.h"
#include "window/small_windows.h"
#include "window/candidate_skin_palette.h"
#include "window/candidate_skin_scene.h"
#include "window/candidate_skin_tokens.h"
#include "window/candidate_secondary_row_placement.h"
#include "window/candidate_wheel_paging.h"
#include "window/ime_windows.h"

#include "msimeui/Animation.h"
#include "msimeui/Controls.h"
#include "msimeui/DeviceResources.h"
#include "msimeui/Layout.h"
#include "msimeui/Scene.h"
#include "msimeui/Theme.h"
#include "msimeui/Window.h"

#include "engine/common/helpcode_utils.h"
#include "engine/core/scheme_type.h"
#include "engine/core/word_item.h"

#include <d2d1.h>
#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <new>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace
{
D2D1_COLOR_F ColorFromRgb(UINT rgb, float alpha = 1.0f)
{
    return CandidateColorFromRgb(rgb, alpha);
}

D2D1_COLOR_F ParseCssColor(const std::string &text, D2D1_COLOR_F fallback)
{
    return ParseCandidateCssColor(text, fallback);
}

int AlignHostPixels(int value)
{
    constexpr int kBucket = 64;
    if (value < 1)
    {
        value = 1;
    }
    return ((value + kBucket - 1) / kBucket) * kBucket;
}

// Recompute half-screen DIP limits against `scale` when it differs from the
// monitor-derived scale, so clamping and window sizing stay on one scale.
// 横排强制单行时宽度上限放开到整个屏幕宽度，横排列表只在超出屏幕时才换行。
HalfScreenDipLimits ApplyScaleToHalfScreenLimits(POINT pt, FLOAT scale)
{
    HalfScreenDipLimits limits = QueryHalfScreenDipLimitsForPoint(pt);
    const double widthFraction =
        GetConfiguredCandidateWindowSingleLine() && GetConfiguredCandidateWindowLayout() == "horizontal" ? 1.0 : 0.5;
    const double monitorWidthPx = static_cast<double>((std::max)(1, limits.monitor.right - limits.monitor.left));
    if (scale > 0.0f)
    {
        const double monitorHeightPx = static_cast<double>((std::max)(1, limits.monitor.bottom - limits.monitor.top));
        limits.scale = scale;
        limits.maxHeightDip = (monitorHeightPx * 0.5) / static_cast<double>(scale);
    }
    limits.maxWidthDip = (monitorWidthPx * widthFraction) / static_cast<double>(limits.scale);
    return limits;
}

std::wstring AssetRoot()
{
    return CommonUtils::get_ime_data_path_w();
}

constexpr float kShadowPadLeft = 32.0f;
constexpr float kShadowPadTop = 20.0f;
constexpr float kShadowPadRight = 32.0f;
constexpr float kShadowPadBottom = 40.0f;
// Below this fraction of the kept extent, the page really got smaller (fewer or
// shorter candidates) and the card follows it; above it, the difference is a
// late addition coming or going and the card keeps its size.
constexpr float kStickyCardShrinkRatio = 0.7f;

float StickyCardExtent(float kept, float natural)
{
    return natural >= kept || natural < kept * kStickyCardShrinkRatio ? natural : kept;
}

// 候选窗 HWND 上的动图帧定时器。宿主自己的定时器编号见 ime_windows_internal.h（2–14），这里避开它们。
constexpr UINT_PTR kCandidateAnimationTimerId = 0x0A11;
// 第二行展开动画的帧定时器：约 120ms 走完，缓出。每帧重排一次、重画一次。
constexpr UINT_PTR kCandidateRowRevealTimerId = 0x0A12;
constexpr double kRowRevealDurationMs = 120.0;
constexpr UINT kRowRevealFrameMs = 12;

} // namespace

struct CandidatePresenter::Impl
{
    msimeui::DeviceResources resources;
    std::unique_ptr<msimeui::Window> window;
    // 整棵候选框场景与套皮肤的逻辑（与设置页的皮肤预览共用）。下面几个是它里面的控件，候选窗要直接摆弄；
    // 场景结构（排列方式、翻页箭头、卷轴展开）变了它们就换成新建的那一批（见 RebuildScene）。
    CandidateSkinScene scene;
    std::shared_ptr<msimeui::StackPanel> root;
    std::shared_ptr<msimeui::Card> card;
    std::shared_ptr<msimeui::TextBlock> preedit;
    std::shared_ptr<msimeui::CandidateList> list;
    // 皮肤关掉翻页箭头时为空。
    std::shared_ptr<msimeui::PagerArrows> pager;
    // 卷轴展开皮肤（横排）才有这几样，其余皮肤为空。开了展开就不放翻页箭头。
    std::shared_ptr<CandidateExpandToggle> expandToggle;
    std::shared_ptr<msimeui::CandidateList> expandGrid;
    std::shared_ptr<CandidateExpandContent> expandContent;
    std::shared_ptr<msimeui::ScrollViewer> expandScroller;
    std::shared_ptr<CandidateExpandBody> expandBody;
    std::shared_ptr<msimeui::Popup> contextMenu;
    std::shared_ptr<msimeui::Popup> contextSubmenu;
    std::shared_ptr<msimeui::MenuFlyoutItem> fixPositionItem;
    D2D1_COLOR_F menuFill = D2D1::ColorF(0x2D2D2D);
    D2D1_COLOR_F menuBorder = ParseCssColor("#9b9b9b2e", D2D1::ColorF(0x3A3A3A, 0.18f));
    D2D1_COLOR_F menuText = D2D1::ColorF(0xE9E8E8);
    D2D1_COLOR_F menuHover = D2D1::ColorF(0x414141);
    RECT hostRectBeforeMenu{};
    POINT menuClient{};
    // ExpandHostForMenu 给场景设的根偏移（DIP）。菜单开着时布局尺寸要把它算进去。
    msimeui::PointF menuContentOffsetDip{};
    float contextSubmenuWidthDip = 0.0f;
    bool contextMenuOpen = false;
    bool contextSubmenuOpen = false;
    bool contextSubmenuLeft = false;
    bool contextSubmenuAbove = false;
    bool hostExpandedForMenu = false;
    size_t contextMenuPageIndex = 0;
};

CandidatePresenter::CandidatePresenter() = default;

CandidatePresenter &CandidatePresenter::Instance()
{
    static CandidatePresenter instance;
    return instance;
}

bool CandidatePresenter::IsBound() const
{
    return bound_;
}

bool CandidatePresenter::Bind(HWND hwnd)
{
    hwnd_ = hwnd;
    if (!hwnd)
    {
        bound_ = false;
        impl_.reset();
        return false;
    }
    impl_ = std::make_unique<Impl>();
    // 场景里的点击都投递回候选窗的窗口过程，由宿主转给工作线程，不在鼠标分发途中改动状态。
    CandidateSkinScene::Callbacks callbacks;
    callbacks.itemActivated = [this](size_t index) { CommitItem(index); };
    callbacks.itemContextMenu = [this](size_t index, const POINT &clientPoint) {
        ShowItemContextMenu(index, clientPoint);
    };
    callbacks.pageArrow = [this](bool next) {
        if (hwnd_)
        {
            PostMessageW(hwnd_, WM_PAGE_CANDIDATE_ARROW, next ? CANDIDATE_PAGE_NEXT : CANDIDATE_PAGE_PREVIOUS, 1);
        }
    };
    callbacks.expandToggle = [this]() {
        if (hwnd_)
        {
            PostMessageW(hwnd_, WM_TOGGLE_CANDIDATE_EXPAND, 0, 0);
        }
    };
    callbacks.gridItemActivated = [this](size_t index) { CommitExpandedItem(index); };
    callbacks.secondaryItemActivated = [this](size_t index) { CommitSecondaryItem(index); };
    impl_->scene = CandidateSkinScene(std::move(callbacks));
    impl_->window = std::make_unique<msimeui::Window>(L"metasequoiaime_windows", L"cand", 1, 1);
    impl_->window->AdoptExistingHwnd(hwnd);
    impl_->window->SetStealFocusOnClick(false);
    bound_ = impl_->resources.EnsureForComposition(hwnd);
    // 先按当前皮肤搭好场景，第一次显示之前窗口就有内容可画。
    ApplySkin();
    CAND_DIAG_LOGF(L"candidate-d2d bind hwnd={:#x} composition={}", reinterpret_cast<uintptr_t>(hwnd), bound_ ? 1 : 0);
    return bound_;
}

void CandidatePresenter::RebuildScene()
{
    if (!impl_ || !impl_->window || !impl_->scene.Root())
    {
        return;
    }
    // 场景由 CandidateSkinScene 搭（设置页的皮肤预览用的是同一份），这里只留下候选窗要直接摆弄的控件。
    impl_->root = impl_->scene.Root();
    impl_->card = impl_->scene.CardVisual();
    impl_->preedit = impl_->scene.Preedit();
    impl_->list = impl_->scene.List();
    impl_->pager = impl_->scene.Pager();
    impl_->expandToggle = impl_->scene.ExpandToggle();
    impl_->expandGrid = impl_->scene.ExpandGrid();
    impl_->expandContent = impl_->scene.ExpandContent();
    impl_->expandScroller = impl_->scene.ExpandScroller();
    impl_->expandBody = impl_->scene.ExpandBody();
    auto scene = std::make_unique<msimeui::Scene>();
    scene->SetRoot(impl_->root);
    impl_->window->SetScene(std::move(scene));
}

void CandidatePresenter::ApplySkin()
{
    if (!impl_ || !impl_->window)
    {
        return;
    }
    const std::string skinId = GetConfiguredCandidateSkin();
    // Resolve the effective light/dark mode before the cache check: with
    // theme_cand = "follow" the raw setting is unchanged when theme_mode or
    // the Windows theme flips, but the resolved colors are what we render
    // with, so the resolved mode must participate in the fingerprint.
    const bool candLight = ResolveConfiguredTheme(GetConfiguredThemeCand()) == "light";
    std::ostringstream fingerprint;
    fingerprint << skinId << '|' << GetConfiguredThemeCand() << '|' << (candLight ? 'L' : 'D') << '|'
                << GetConfiguredCandidateFont() << '|' << GetConfiguredCandidateFontSize() << '|'
                << GetConfiguredCandidateWindowPreeditFontSize() << '|' << GetConfiguredCandidateWindowLayout() << '|'
                << GetConfiguredCandidateTextColor() << '|' << GetConfiguredCandidateWindowPreeditStyle();
    fingerprint << '|' << GetConfiguredCandidateEnglishFont() << '|' << GetConfiguredCandidateWindowFitContent();
    // 卷轴展开网格的列数上限跟每页候选数走。
    fingerprint << '|' << GetConfiguredCandidatePageSize();
    // 同一个外部皮肤的 skin.toml 或图片改了，只有强制重载能看出来；带上重载代数让 D2D 也重读 manifest。
    fingerprint << '|' << GetCandidateSkinReloadRevision();
    // 亚克力皮肤在透明效果开关切换后要换底色和合成方式。
    fingerprint << '|' << (SystemTransparencyEnabled() ? 'T' : 't') << (backdropUnavailable_ ? 'U' : 'u');
    for (const auto &font : GetConfiguredCandidateFallbackFonts())
        fingerprint << '|' << font.size() << ':' << font;
    const std::string skinKey = fingerprint.str();
    if (skinKey == lastSkinFingerprint_ && impl_->card)
    {
        return;
    }
    lastSkinFingerprint_ = skinKey;
    // 皮肤、字号、排列方式变了，见过的第二行高度不再作数。
    tallestRowExtentDip_ = 0.0f;
    // 换了皮肤：旧皮肤的动图不再续帧，新皮肤的动画从这一次显示重新起算。强制重载（重载代数变了）
    // 也走到这里，丢掉已解码的图片，皮肤目录里换过的图才会重新读取。
    StopAnimationFrames();
    animationClockRunning_ = false;
    impl_->resources.ClearImageCaches();

    CandidateSkinScene::Settings settings;
    settings.skinsRoot = std::filesystem::path(AssetRoot()) / L"skins";
    settings.skinId = skinId;
    settings.light = candLight;
    settings.horizontal = GetConfiguredCandidateWindowLayout() == "horizontal";
    settings.fontSize = static_cast<float>((std::max)(12, GetConfiguredCandidateFontSize()));
    settings.preeditFontSize = static_cast<float>((std::max)(12, GetConfiguredCandidateWindowPreeditFontSize()));
    settings.fontFamily = string_to_wstring(ResolveSystemFontFamilyForCss(GetConfiguredCandidateEnglishFont()));
    settings.resolveFontFamily = [](const std::string &family) {
        return string_to_wstring(ResolveSystemFontFamilyForCss(family));
    };
    for (const auto &font : GetConfiguredCandidateFallbackFontFamilies())
        settings.fallbackFontFamilies.push_back(string_to_wstring(font));
    settings.textColor = GetConfiguredCandidateTextColor();
    settings.preeditHidden = GetConfiguredCandidateWindowPreeditStyle() == "empty";
    settings.fitContent = GetConfiguredCandidateWindowFitContent();
    settings.pageSize = GetConfiguredCandidatePageSize();
    settings.framePadding = {kShadowPadLeft, kShadowPadTop, kShadowPadRight, kShadowPadBottom};
    settings.backdropAvailable = !backdropUnavailable_ && SystemTransparencyEnabled();
    const CandidateSkinScene::Result result = impl_->scene.Apply(settings);
    if (result.rebuilt)
    {
        // 旧场景的展开面板随场景一起丢掉，界面与工作线程都回到收起状态。
        SetExpanded(false);
        RebuildScene();
        lastSkinFingerprint_ = skinKey;
    }
    const CandSkinTokens &tokens = result.tokens;
    expandRows_ = result.expandRows;
    expandRowStepDip_ = result.expandRowStepDip;
    fitContent_ = result.fitContent;
    cardMinWidthDip_ = result.cardMinWidthDip;
    skinAnimates_ = result.skinAnimates;
    backdropActive_ = result.backdropActive;
    backdropRadiusDip_ = tokens.radius;
    if (backdropActive_)
    {
        impl_->resources.SetBackdropMaterial(result.backdropMaterial);
    }
    impl_->resources.SetBackdropComposition(backdropActive_);
    impl_->menuFill = tokens.menuFill;
    impl_->menuBorder = tokens.menuBorder;
    impl_->menuText = tokens.menuText;
    impl_->menuHover = tokens.menuHover;

    msimeui::Theme theme = msimeui::ThemeManager::GetCurrent();
    theme.textInputFontFamily = string_to_wstring(GetConfiguredCandidateFont());
    if (theme.textInputFontFamily.empty())
    {
        theme.textInputFontFamily = L"Microsoft YaHei UI";
    }
    theme.uiFontFamily = theme.textInputFontFamily;
    theme.surface = tokens.surface;
    theme.border = tokens.border;
    theme.textPrimary = result.palette.text;
    theme.textSecondary = tokens.number;
    theme.primary = tokens.accent;
    theme.windowBackground = D2D1::ColorF(0, 0.0f);
    msimeui::ThemeManager::SetCurrent(theme);
}

std::uint64_t CandidatePresenter::FillItemsFromUi()
{
    const Global::CandidatePageSnapshotPtr page = Global::LoadCandidatePageSnapshot();
    std::vector<msimeui::CandidateList::Item> items;
    items.reserve(page->page_views.size());
    std::vector<CandidateSkinScene::PageWord> words;
    words.reserve(page->page_views.size());
    for (size_t i = 0; i < page->page_views.size(); ++i)
    {
        const auto &view = page->page_views[i];
        words.push_back({string_to_wstring(view.text), string_to_wstring(view.badge)});
        msimeui::CandidateList::Item item;
        item.label = std::to_wstring(i + 1);
        item.text = words.back().text + words.back().badge;
        item.annotation = string_to_wstring(view.annotation);
        items.push_back(std::move(item));
    }
    ignoreSelectionCallback_ = true;
    impl_->list->SetItems(std::move(items));
    impl_->list->SetSelectedIndex(static_cast<size_t>((std::max)(0, page->selected_index_in_page)));
    ignoreSelectionCallback_ = false;
    impl_->scene.SetDecorationCandidates(words, static_cast<size_t>((std::max)(0, page->selected_index_in_page)));
    // 候选下方的第二行（AI 行）：内容、焦点都取自同一份候选页快照；没有就是空，场景回到单行。
    CandidateSkinScene::SecondaryRow row;
    row.items = page->ai_row_words;
    if (!row.items.empty())
    {
        row.badge = page->ai_row_badge;
        row.hint = page->ai_row_hint;
        row.focused = page->ai_row_focused;
    }
    impl_->scene.SetSecondaryRow(row);
    rowWords_ = page->ai_row_words;
    pendingRowSerial_ = rowWords_.empty() ? 0 : page->ai_row_serial;
    rowMayAppear_ = page->ai_row_possible;
    if (impl_->pager)
    {
        impl_->pager->SetEnabled(page->has_previous_page, page->has_next_page);
    }
    if (impl_->expandBody)
    {
        std::vector<msimeui::CandidateList::Item> gridItems;
        if (expanded_)
        {
            // 换了一批后续候选（新的一页或别的输入）就回到顶部；只是往后追加了候选则保持滚动位置。
            const bool sameContent = page->expanded_start == expandedStart_ && !expandedWords_.empty() &&
                                     !page->expanded_words.empty() &&
                                     page->expanded_words.front() == expandedWords_.front();
            if (!sameContent)
            {
                impl_->expandScroller->SetScrollOffset(0.0f);
                // 新的一批还没请求过「再展开」。
                expandRequestedCount_ = static_cast<size_t>(-1);
            }
            expandedStart_ = page->expanded_start;
            expandedWords_ = page->expanded_words;
            gridItems.reserve(expandedWords_.size());
            for (const auto &word : expandedWords_)
            {
                msimeui::CandidateList::Item item;
                item.text = word;
                gridItems.push_back(std::move(item));
            }
        }
        const bool showGrid = !gridItems.empty();
        impl_->expandGrid->SetItems(std::move(gridItems));
        impl_->expandContent->SetShowGrid(showGrid);
        impl_->expandToggle->SetExpanded(expanded_);
    }
    return page->generation;
}

void CandidatePresenter::CommitItem(size_t pageIndex)
{
    if (!hwnd_)
    {
        return;
    }
    PostMessageW(hwnd_, WM_COMMIT_CANDIDATE, static_cast<WPARAM>(pageIndex + 1), 0);
}

void CandidatePresenter::CommitSecondaryItem(size_t index)
{
    if (!hwnd_ || index >= rowWords_.size())
    {
        return;
    }
    // 文字随消息交给宿主窗口过程，由它释放；任务线程拿它核对点的还是不是这一行。
    auto *text = new (std::nothrow) std::wstring(rowWords_[index]);
    if (text && !PostMessageW(hwnd_, WM_COMMIT_AI_ROW_ITEM, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text)))
    {
        delete text;
    }
}

void CandidatePresenter::CommitExpandedItem(size_t gridIndex)
{
    if (!hwnd_ || gridIndex >= expandedWords_.size())
    {
        return;
    }
    // 文字随消息交给宿主窗口过程，由它释放。
    auto *text = new (std::nothrow) std::wstring(expandedWords_[gridIndex]);
    if (text && !PostMessageW(hwnd_, WM_COMMIT_CANDIDATE_AT,
                              static_cast<WPARAM>(static_cast<size_t>(expandedStart_) + gridIndex),
                              reinterpret_cast<LPARAM>(text)))
    {
        delete text;
    }
}

void CandidatePresenter::SetExpanded(bool expanded)
{
    expanded_ = expanded;
    Global::candidate_expand_panel_open.store(expanded, std::memory_order_release);
    if (!expanded)
    {
        expandedWords_.clear();
        expandedStart_ = 0;
        expandRequestedCount_ = 0;
    }
    if (!impl_ || !impl_->expandBody)
    {
        return;
    }
    impl_->expandToggle->SetExpanded(expanded);
    if (!expanded)
    {
        impl_->expandGrid->SetItems({});
        impl_->expandContent->SetShowGrid(false);
        impl_->expandScroller->SetScrollOffset(0.0f);
    }
}

void CandidatePresenter::ToggleExpanded()
{
    if (!impl_ || !impl_->expandBody || !::is_global_wnd_cand_shown)
    {
        return;
    }
    if (expanded_)
    {
        SetExpanded(false);
    }
    else
    {
        SetExpanded(true);
        // 后续候选由工作线程展开一批后随候选页一起发布过来，再刷新一次界面。
        expandRequestedCount_ = static_cast<size_t>(-1);
        PostMessageW(hwnd_, WM_EXPAND_CANDIDATES, 0, 0);
    }
    ShowFromGlobalState();
}

void CandidatePresenter::RequestMoreExpandedIfNearEnd()
{
    if (!expanded_ || !impl_ || !impl_->expandScroller || !hwnd_)
    {
        return;
    }
    // 滚到最后一行附近、且这一批候选还没请求过时，再要一批；工作线程展开不出新的就不会变，也就不再请求。
    const float remaining = impl_->expandScroller->GetMaxScrollOffset() - impl_->expandScroller->GetScrollOffset();
    if (remaining > expandRowStepDip_ * 1.5f || expandedWords_.size() == expandRequestedCount_)
    {
        return;
    }
    expandRequestedCount_ = expandedWords_.size();
    PostMessageW(hwnd_, WM_EXPAND_CANDIDATES, 0, 0);
}

void CandidatePresenter::ScrollExpanded(short delta)
{
    if (!expanded_ || !impl_ || !impl_->expandScroller)
    {
        return;
    }
    // 首行与网格一起滚，一格滚一行；高精度滚轮按比例滚。滚到顶或底就停住，展开与收起只认按钮。
    const float offset = impl_->expandScroller->GetScrollOffset();
    impl_->expandScroller->SetScrollOffset(offset - static_cast<float>(delta) / static_cast<float>(WHEEL_DELTA) *
                                                        expandRowStepDip_);
    RequestMoreExpandedIfNearEnd();
    Present();
    ValidateRect(hwnd_, nullptr);
}

namespace
{
constexpr float kContextMenuWidthDip = 108.0f;
constexpr float kContextSubmenuWidthDip = 96.0f;

void StyleContextPopup(msimeui::Popup &popup, const D2D1_COLOR_F &fill, const D2D1_COLOR_F &border, float width)
{
    popup.SetMatchAnchorWidth(false);
    popup.SetWidth(width);
    popup.SetPadding({2.0f, 2.0f, 2.0f, 2.0f});
    popup.SetBackgroundFill(fill);
    popup.SetBorderColor(border);
    popup.SetCornerRadius(6.0f);
    popup.SetShadowEnabled(true);
    popup.SetOffset(0.0f, 0.0f);
    popup.SetConstrainToViewport(true);
}
} // namespace

void CandidatePresenter::ShowItemContextMenu(size_t pageIndex, POINT clientPoint)
{
    if (!hwnd_ || !impl_ || !impl_->list || !impl_->window)
    {
        return;
    }

    // Resolve the click on screen first: when a menu is already open the host is
    // grown (possibly left/up), and CloseContextMenu below moves it back, so the
    // client point would no longer map to where the cursor is.
    POINT clickScreen = clientPoint;
    ClientToScreen(hwnd_, &clickScreen);
    CloseContextMenu(true);
    impl_->contextMenuPageIndex = pageIndex;

    // A mouse callback has no posted-message handoff at all, so it must not walk the worker's live page either.
    const Global::CandidatePageSnapshotPtr page = Global::LoadCandidatePageSnapshot();
    // 冻结的是用户右键时看见的那一页：已发布但还没画出来的一页不算。
    FanyNamedPipe::NoteCandidateUiInteraction(
        Global::rendered_candidate_page_generation.load(std::memory_order_acquire));
    std::wstring word;
    if (pageIndex < page->page_words.size())
    {
        word = page->page_words[pageIndex];
    }
    size_t codePoints = 0;
    for (size_t i = 0; i < word.size(); ++i)
    {
        ++codePoints;
        if (i + 1 < word.size() && IS_HIGH_SURROGATE(word[i]) && IS_LOW_SURROGATE(word[i + 1]))
        {
            ++i;
        }
    }
    const bool showDelete = codePoints != 1;
    const WPARAM oneBased = static_cast<WPARAM>(pageIndex + 1);

    auto makeItem = [this](const std::wstring &text, bool hasSubmenu, std::function<void()> onClick) {
        auto item = std::make_shared<msimeui::MenuFlyoutItem>(text, hasSubmenu);
        item->SetColors(impl_->menuText, impl_->menuHover);
        if (onClick)
        {
            item->SetOnClick(std::move(onClick));
        }
        return item;
    };

    auto stack = std::make_shared<msimeui::StackPanel>(0.0f);
    auto pin = makeItem(L"置顶", false, [this, oneBased]() {
        CloseContextMenu(true);
        PostMessageW(hwnd_, WM_PIN_TO_TOP_CANDIDATE, oneBased, 0);
    });
    pin->SetOnHover([this](bool hovered) {
        if (hovered)
        {
            CloseFixSubmenu();
        }
    });
    impl_->fixPositionItem = makeItem(L"固定排位", true, {});
    impl_->fixPositionItem->SetOnHover([this](bool hovered) {
        if (hovered)
        {
            OpenFixSubmenu();
        }
    });
    stack->AddChild(pin);
    stack->AddChild(impl_->fixPositionItem);
    if (showDelete)
    {
        auto del = makeItem(L"删除", false, [this, oneBased]() {
            CloseContextMenu(true);
            PostMessageW(hwnd_, WM_DELETE_CANDIDATE, oneBased, 0);
        });
        del->SetOnHover([this](bool hovered) {
            if (hovered)
            {
                CloseFixSubmenu();
            }
        });
        stack->AddChild(del);
    }
    // DR Dict 词典联动：查的是右键时看见的这个候选。点击点就是鼠标位置，弹窗开在它旁边。
    if (GetConfiguredDrDictEnabled() && !word.empty())
    {
        auto lookup = makeItem(L"查词典", false, [this, word]() {
            POINT at{};
            GetCursorPos(&at);
            // 关菜单会销毁这一项连同这个 lambda，先把要用的值拷出来。
            std::wstring target = word;
            CloseContextMenu(true);
            DrDictLookup::LookupAtPointer(std::move(target), at);
        });
        lookup->SetOnHover([this](bool hovered) {
            if (hovered)
            {
                CloseFixSubmenu();
            }
        });
        stack->AddChild(lookup);
    }

    auto subStack = std::make_shared<msimeui::StackPanel>(0.0f);
    for (int position = 1; position <= 5; ++position)
    {
        const std::wstring label = L"第 " + std::to_wstring(position) + L" 位";
        subStack->AddChild(makeItem(label, false, [this, oneBased, position]() {
            CloseContextMenu(true);
            PostMessageW(hwnd_, WM_FIX_CANDIDATE_POSITION, oneBased, position);
        }));
    }
    auto separator = std::make_shared<msimeui::MenuSeparator>();
    separator->SetColor(D2D1::ColorF(impl_->menuText.r, impl_->menuText.g, impl_->menuText.b, 0.125f));
    subStack->AddChild(separator);
    subStack->AddChild(makeItem(L"取消固定", false, [this, oneBased]() {
        CloseContextMenu(true);
        PostMessageW(hwnd_, WM_CLEAR_CANDIDATE_POSITION, oneBased, 0);
    }));

    impl_->contextMenu = std::make_shared<msimeui::Popup>(stack);
    StyleContextPopup(*impl_->contextMenu, impl_->menuFill, impl_->menuBorder, kContextMenuWidthDip);
    impl_->contextSubmenu = std::make_shared<msimeui::Popup>(subStack);
    StyleContextPopup(*impl_->contextSubmenu, impl_->menuFill, impl_->menuBorder, kContextSubmenuWidthDip);

    // Measure before placing: the menu height depends on how many items the
    // candidate allows (a single-character word has no delete item). Lay the
    // menu out once at the origin so the plan reads the real bounds of the item
    // the submenu hangs off instead of assuming a padding and a row height.
    const msimeui::SizeF menuSize = impl_->contextMenu->MeasureInLayout({kContextMenuWidthDip, 4096.0f});
    impl_->contextMenu->ArrangeInLayout({0.0f, 0.0f, menuSize.width, menuSize.height});
    const msimeui::RectF item = impl_->fixPositionItem->GetBounds();
    const msimeui::SizeF submenuSize = impl_->contextSubmenu->MeasureInLayout({kContextSubmenuWidthDip, 4096.0f});
    impl_->contextSubmenuWidthDip = submenuSize.width;

    FanyImeUi::CandidateMenuMetrics metrics{};
    metrics.menuWidthDip = menuSize.width;
    metrics.menuHeightDip = menuSize.height;
    metrics.submenuWidthDip = submenuSize.width;
    metrics.submenuHeightDip = submenuSize.height;
    metrics.submenuItemLeftDip = item.x;
    metrics.submenuItemTopDip = item.y;
    metrics.submenuItemWidthDip = item.width;
    metrics.submenuItemHeightDip = item.height;
    ExpandHostForMenu(clickScreen, metrics);

    // The plan already placed the menu inside the grown host, so it opens from
    // its planned top-left corner and the popup has nothing left to clamp.
    const msimeui::PointF origin = impl_->window->ClientPixelsToDips(impl_->menuClient);
    impl_->contextMenu->SetAnchorRect({origin.x, origin.y, 1.0f, 0.0f});
    impl_->contextMenu->SetPlacement(msimeui::PopupPlacement::BelowLeading);

    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        scene->AddPopup(impl_->contextMenu, [this]() { CloseContextMenu(true); });
        impl_->contextMenuOpen = true;
    }
    Present();
    // The resize above was done without presenting; this frame is current.
    ValidateRect(hwnd_, nullptr);
}

void CandidatePresenter::CloseContextMenu(bool restoreHost)
{
    if (!impl_ || !impl_->window)
    {
        return;
    }

    // ShowFromGlobalState and Hide call this on every keystroke, so the hover
    // teardown and the repaint below only run when a menu is actually up.
    const bool hadPopup = impl_->contextMenu || impl_->contextSubmenu;
    if (hadPopup)
    {
        // Window caches the hovered and focused Visual as raw pointers. They
        // point into the popup destroyed a few lines below, so they have to be
        // dropped first or the next mouse message dispatches through a dangling
        // pointer.
        impl_->window->DispatchImportedMessage(WM_MOUSELEAVE, 0, 0);
        impl_->window->FocusVisual(nullptr);
    }

    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        if (impl_->contextSubmenu)
        {
            scene->RemovePopup(impl_->contextSubmenu.get(), false);
        }
        if (impl_->contextMenu)
        {
            scene->RemovePopup(impl_->contextMenu.get(), false);
        }
    }
    impl_->contextMenuOpen = false;
    impl_->contextSubmenuOpen = false;
    impl_->fixPositionItem.reset();
    impl_->contextMenu.reset();
    impl_->contextSubmenu.reset();
    // Move the host back before dropping the content offset, and present only
    // once both are in place: a frame drawn with the offset cleared but the host
    // still grown left/up (or the reverse) shows the card shifted.
    const bool hostMoved = restoreHost && RestoreHostAfterMenu();
    if (!restoreHost)
    {
        impl_->hostExpandedForMenu = false;
    }
    impl_->menuContentOffsetDip = {};
    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        scene->SetRootOffset({0.0f, 0.0f});
    }
    if (hadPopup || hostMoved)
    {
        Present();
        ValidateRect(hwnd_, nullptr);
    }
}

void CandidatePresenter::OpenFixSubmenu()
{
    if (!impl_ || !impl_->window || !impl_->contextSubmenu || !impl_->fixPositionItem || impl_->contextSubmenuOpen)
    {
        return;
    }
    const msimeui::RectF anchor = impl_->fixPositionItem->GetBounds();
    if (anchor.width < 1.0f || anchor.height < 1.0f)
    {
        return;
    }
    impl_->contextSubmenu->SetAnchorRect(anchor);
    // AboveLeading still ends level with the item: the offset carries its
    // height, so only the placement side has to change.
    impl_->contextSubmenu->SetPlacement(impl_->contextSubmenuAbove ? msimeui::PopupPlacement::AboveLeading
                                                                   : msimeui::PopupPlacement::BelowLeading);
    // Same overlap and measured width the placement plan reserved room for.
    constexpr float overlap = FanyImeUi::kCandidateSubmenuOverlapDip;
    const float submenuWidth =
        impl_->contextSubmenuWidthDip > 0.0f ? impl_->contextSubmenuWidthDip : kContextSubmenuWidthDip;
    impl_->contextSubmenu->SetOffset(impl_->contextSubmenuLeft ? overlap - submenuWidth : anchor.width - overlap,
                                     -anchor.height);
    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        scene->AddPopup(impl_->contextSubmenu, [this]() { impl_->contextSubmenuOpen = false; });
        impl_->contextSubmenuOpen = true;
    }
}

void CandidatePresenter::CloseFixSubmenu()
{
    if (!impl_ || !impl_->window || !impl_->contextSubmenu || !impl_->contextSubmenuOpen)
    {
        return;
    }
    // The submenu visual outlives this call (contextSubmenu keeps it alive for
    // a later reopen), but it leaves the scene here, so the cached hover has to
    // go with it. Focus stays where it is: the parent menu is still open.
    impl_->window->DispatchImportedMessage(WM_MOUSELEAVE, 0, 0);
    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        scene->RemovePopup(impl_->contextSubmenu.get(), false);
    }
    impl_->contextSubmenuOpen = false;
    Present();
}

void CandidatePresenter::ExpandHostForMenu(POINT clickScreen, const FanyImeUi::CandidateMenuMetrics &metrics)
{
    if (!hwnd_ || !impl_ || !impl_->window)
    {
        return;
    }
    RECT windowRect{};
    GetWindowRect(hwnd_, &windowRect);
    if (!impl_->hostExpandedForMenu)
    {
        impl_->hostRectBeforeMenu = windowRect;
        impl_->hostExpandedForMenu = true;
    }

    const float dpi = impl_->window->GetDpi();
    const FanyImeUi::CandidateMenuPlacement plan = FanyImeUi::PlanCandidateMenuPlacement(
        windowRect, clickScreen, GetMonitorCoordinatesFromPoint(clickScreen), dpi / 96.0f, metrics);

    impl_->contextSubmenuLeft = plan.submenuLeft;
    impl_->contextSubmenuAbove = plan.submenuAbove;
    impl_->menuClient = plan.menuClient;

    // Growing left/up would drag the card with the window; shift the scene back
    // by the same amount so only the popup gets the extra room. The offset is
    // set before the move and the WM_SIZE of the move does not present (same
    // guard as PlaceAndShow), so no frame pairs the moved origin with an
    // unshifted card. The caller presents once everything is in place.
    impl_->menuContentOffsetDip = {plan.contentOffsetXDip, plan.contentOffsetYDip};
    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        scene->SetRootOffset(impl_->menuContentOffsetDip);
    }
    const bool resized = plan.host.left != windowRect.left || plan.host.top != windowRect.top ||
                         plan.host.right != windowRect.right || plan.host.bottom != windowRect.bottom;
    if (resized)
    {
        placingHost_ = true;
        SetWindowPos(hwnd_, HWND_TOPMOST, plan.host.left, plan.host.top, plan.host.right - plan.host.left,
                     plan.host.bottom - plan.host.top, SWP_NOACTIVATE | SWP_NOZORDER);
        placingHost_ = false;
    }
}

bool CandidatePresenter::RestoreHostAfterMenu()
{
    if (!hwnd_ || !impl_ || !impl_->hostExpandedForMenu)
    {
        return false;
    }
    const RECT &rc = impl_->hostRectBeforeMenu;
    // The caller clears the content offset and presents right after; a present
    // from this WM_SIZE would draw the still-offset card at the restored origin.
    placingHost_ = true;
    SetWindowPos(hwnd_, nullptr, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                 SWP_NOACTIVATE | SWP_NOZORDER);
    placingHost_ = false;
    impl_->hostExpandedForMenu = false;
    return true;
}

void CandidatePresenter::PlaceAndShow(POINT caret, float widthDip, float heightDip, float cardLeftDip, float cardTopDip,
                                      const ResolvedCandidateScale &resolved)
{
    FLOAT scale = resolved.scale;
    CandidateScaleSource scaleSource = resolved.source;
    if (scale <= 0.0f)
    {
        const ResolvedCandidateScale now = ResolveCandidateScaleForCaret(caret);
        scale = now.scale;
        scaleSource = now.source;
    }
    if (scale <= 0.0f)
    {
        scale = 1.0f;
        scaleSource = CandidateScaleSource::Monitor;
    }
    const HalfScreenDipLimits limits = ApplyScaleToHalfScreenLimits(caret, scale);
    widthDip = static_cast<float>(ClampWidthDipToHalfScreen(widthDip, limits));
    heightDip = static_cast<float>(ClampHeightDipToHalfScreen(heightDip, limits));
    lastLayoutWidthDip_ = widthDip;
    lastLayoutHeightDip_ = heightDip;
    cardLeftDip = (std::max)(0.0f, cardLeftDip);
    cardTopDip = (std::max)(0.0f, (std::min)(cardTopDip, heightDip));
    float cardWidthDip = (std::max)(widthDip - cardLeftDip - kShadowPadRight, 1.0f);
    float cardHeightDip = (std::max)(heightDip - cardTopDip - kShadowPadBottom, 1.0f);
    if (impl_->card)
    {
        const msimeui::RectF card = impl_->card->GetBounds();
        if (card.width > 1.0f)
        {
            cardWidthDip = card.width;
        }
        if (card.height > 1.0f)
        {
            cardHeightDip = card.height;
        }
    }
    auto properPos = std::make_shared<std::pair<int, int>>();
    // Position the opaque card, not the decoration or drop shadow around it.
    // 放在光标下方还是上方（规则见 CandidateSecondaryRowPlacement::DecisionHeight）：展开途中按展开完的高度，
    // 第二行可能出现而还没来时按多一行的高度。宿主在展开途中也按展开完的尺寸留地方，不必中途改大小。
    const float decisionCardHeightDip = CandidateSecondaryRowPlacement::DecisionHeight(
        rowRevealRunning_, rowRevealCardHeightDip_, rowMayAppear_, impl_->scene.HasSecondaryRow(), cardHeightDip,
        (std::max)(impl_->scene.SecondaryRowSingleLineExtent(), tallestRowExtentDip_));
    // 竖排时第二行还可能把卡片撑宽：靠近屏幕右边时按展开完的宽度让位，卡片不会一边展开一边往左挪。
    const float placementCardWidthDip =
        rowRevealRunning_ ? (std::max)(cardWidthDip, rowRevealCardWidthDip_) : cardWidthDip;
    AdjustCandidateWindowPosition(&caret, {cardWidthDip, cardHeightDip}, properPos, scale, placementCardWidthDip,
                                  decisionCardHeightDip);
    // 卡片放到了光标上方（AdjustCandidateWindowPosition 翻上去时它的上沿在光标之上）。新到的第二行据此决定
    // 往哪一边长。
    lastPlacedAboveCaret_ = !cardOriginPinned_ && properPos->second < caret.y;
    const float hostWidthDip = rowRevealRunning_ ? (std::max)(widthDip, rowRevealHostWidthDip_) : widthDip;
    const float hostHeightDip = rowRevealRunning_ ? (std::max)(heightDip, rowRevealHostHeightDip_) : heightDip;
    int widthPx = AlignHostPixels((std::max)(1, static_cast<int>(std::ceil(hostWidthDip * scale))));
    int heightPx = AlignHostPixels((std::max)(1, static_cast<int>(std::ceil(hostHeightDip * scale))));
    widthPx = (std::max)(widthPx, lastHostWidthPx_);
    heightPx = (std::max)(heightPx, lastHostHeightPx_);
    lastHostWidthPx_ = widthPx;
    lastHostHeightPx_ = heightPx;
    const int cardLeftPx = static_cast<int>(std::lround(cardLeftDip * scale));
    const int cardTopPx = static_cast<int>(std::lround(cardTopDip * scale));
    const int cardHeightPx = static_cast<int>(std::lround(cardHeightDip * scale));
    int x = properPos->first - cardLeftPx;
    int y = properPos->second - cardTopPx;
    const MonitorCoordinates monitor = GetMonitorCoordinatesFromPoint(caret);
    // Clamp the opaque card, not the host window — same rule the vertical branch
    // below already follows. The host carries transparent shadow padding, is
    // rounded up to a 64px bucket and only ever grows while typing, so clamping
    // *its* right edge shoved the card left by all of that slack. AdjustCandidate-
    // WindowPosition had already parked the card flush against the screen edge;
    // deleting a character kept the stale (larger) host width, so the card's left
    // edge froze and its right edge drifted further from the edge on every delete.
    const int cardWidthPx = (std::max)(1, static_cast<int>(std::ceil(cardWidthDip * scale)));
    if (x + cardLeftPx + cardWidthPx > monitor.right)
    {
        x = monitor.right - cardLeftPx - cardWidthPx - 2;
    }
    if (x + cardLeftPx < monitor.left)
    {
        x = monitor.left + 2 - cardLeftPx;
    }
    const int cardBottom = y + cardTopPx + cardHeightPx;
    if (cardBottom > monitor.bottom)
    {
        y = monitor.bottom - cardTopPx - cardHeightPx - 2;
    }
    // Allow the mascot to clip above the work area so the card stays on the caret.
    if (y + cardTopPx < monitor.top)
    {
        y = monitor.top + 2 - cardTopPx;
    }
    if (cardOriginPinned_)
    {
        x = pinnedCardOrigin_.x - cardLeftPx;
        y = pinnedCardOrigin_.y - cardTopPx;
    }
    // 卡片左沿到屏幕右边还有多宽：竖排的第二行最多把卡片撑到这么宽，卡片不必为了留在屏幕里往左挪。
    // 与 AdjustCandidateWindowPosition 留同样的边距，再少算一个像素抵掉它把宽度向上取整的那一点。
    const int edgePadPx = static_cast<int>(std::lround(2.0 * scale));
    lastCardRoomRightDip_ = static_cast<float>(monitor.right - edgePadPx - 1 - (x + cardLeftPx)) / scale;
    // Rendering must use the same scale the window is sized with: the ui
    // override replaces GetDpiForWindow (144 inside RDP) so DIPs map exactly
    // onto the pixels computed above. Must land before EnsureForComposition —
    // a freshly created target reads it through DpiForHwnd() — and before the
    // resize below, whose WM_SIZE already presents.
    const FLOAT dpiOverride = scale * 96.0f;
    impl_->window->SetDpiOverride(dpiOverride);
    impl_->resources.SetDpiOverride(dpiOverride);
    // The card is clamped to the work area, but the host around it carries the
    // shadow padding and the 64px bucket slack, so near the right or bottom edge
    // it reached onto the neighbouring monitor. DWM applies a window move and a
    // swap-chain present independently and in no guaranteed order, so a frame
    // can pair either card with either host origin; whatever it put past the
    // card then flashed on the next screen. Cut the host at the work-area edge:
    // nothing can be drawn outside the caret's monitor, whatever DWM pairs up.
    // The card still fits (it was clamped above); only its shadow is trimmed.
    const int hostWidthPx = (std::max)(1, (std::min)(widthPx, monitor.right - x));
    const int hostHeightPx = (std::max)(1, (std::min)(heightPx, monitor.bottom - y));
    // Submission order still decides which stale pairing is likelier. Moving a
    // host left/up before the present, and right/down after it, keeps the
    // stale frame on the side of the card that is already on screen.
    RECT current{};
    DWORD cloaked = 0;
    const bool onScreen =
        IsWindowVisible(hwnd_) && GetWindowRect(hwnd_, &current) && current.top != Global::INVALID_Y &&
        SUCCEEDED(DwmGetWindowAttribute(hwnd_, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked == 0;
    const int firstX = onScreen && x > current.left ? current.left : x;
    const int firstY = onScreen && y > current.top ? current.top : y;
    // WM_SIZE from this resize would present the frame once more right before
    // the explicit Present below; let it only resize the swap chain.
    placingHost_ = true;
    SetWindowPos(hwnd_, HWND_TOPMOST, firstX, firstY, hostWidthPx, hostHeightPx, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    placingHost_ = false;
    impl_->resources.EnsureForComposition(hwnd_);
    Present();
    // Every setter above invalidated the window, which queued a WM_PAINT that
    // would render the whole card (shadow blur included) a second time. The
    // frame just presented is already current.
    ValidateRect(hwnd_, nullptr);
    if (firstX != x || firstY != y)
    {
        SetWindowPos(hwnd_, nullptr, x, y, 0, 0, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSIZE);
    }
    SetCandidateHostCloaked(false);
    // Acceptance trace for the RDP candidate-scale fix: which scale authority
    // won, and the system's own (potentially diverging) DPI values. Coordinates
    // and DPI only — never user input, per the diagnostic logging red lines.
    CAND_DIAG_LOGF(
        L"candidate-d2d place source={} scale={:.3f} hwnd_dpi={} system_dpi={} remote={} caret=({},{}) "
        L"size_px=({},{}) host=({},{}) first=({},{}) on_screen={} card_px=({},{} {}w) monitor=({},{})-({},{})",
        scaleSource == CandidateScaleSource::RdpForeground ? L"rdp-foreground" : L"monitor", scale,
        GetDpiForWindow(hwnd_), GetDpiForSystem(), GetSystemMetrics(SM_REMOTESESSION) ? 1 : 0, caret.x, caret.y,
        hostWidthPx, hostHeightPx, x, y, firstX, firstY, onScreen, x + cardLeftPx, y + cardTopPx, cardWidthPx,
        monitor.left, monitor.top, monitor.right, monitor.bottom);
}

void CandidatePresenter::ShowFromGlobalState()
{
    ShowFromGlobalState(POINT{Global::Point[0], Global::Point[1]});
}

void CandidatePresenter::ShowFromGlobalState(POINT caret)
{
    if (!bound_ || !hwnd_ || !impl_ || !impl_->root)
    {
        return;
    }
    // A composition can start before the host reports a usable text extent
    // (first focus, or resuming after a long idle). The caret then arrives as
    // (0, INVALID_Y), which placement would clamp into the monitor's work area.
    // Hide even an already-visible host until a real anchor arrives. Preserve
    // the show request so MoveCandidate / the settle timer can place it later.
    if (caret.y == Global::INVALID_Y)
    {
        CloseContextMenu(false);
        StopAnimationFrames();
        // 展开动画的帧会按上一次的光标重新摆放并显示宿主，这里没有可用的光标，不能让它再走。
        StopRowReveal();
        SetCandidateHostCloaked(true);
        ::is_global_wnd_cand_shown = true;
        FanyNamedPipe::NoteCandidatePageVisibility(true);
        CAND_DIAG_LOGF(L"candidate-d2d show deferred: no usable caret anchor ({},{})", caret.x, caret.y);
        return;
    }
    CloseContextMenu(false);
    ApplySkin();
    // 减少动画的系统开关可能随时改，每次显示都重读；v1 皮肤从不播放。动画从候选窗出现时起算，
    // 同一次显示里的按键不会让它重头开始。
    impl_->resources.SetAnimationsEnabled(skinAnimates_ && SystemAnimationsEnabled());
    if (!animationClockRunning_)
    {
        impl_->resources.SetAnimationEpoch(msimeui::DeviceResources::AnimationClock::now());
        animationClockRunning_ = true;
    }
    std::wstring preedit;
    size_t caretIndex = 0;
    if (GetConfiguredCandidateWindowPreeditStyle() != "empty")
    {
        preedit = GetPreeditWithCaretMarker();
        const size_t marker = preedit.find(L'\uE000');
        if (marker != std::wstring::npos)
        {
            caretIndex = marker;
            preedit.erase(marker, 1);
        }
        else
        {
            caretIndex = preedit.size();
        }
    }
    impl_->preedit->SetText(preedit);
    if (preedit.empty() && GetConfiguredCandidateWindowPreeditStyle() == "empty")
    {
        impl_->preedit->ClearCaret();
        impl_->preedit->SetHeight(0.0f);
    }
    else
    {
        impl_->preedit->ClearHeight();
        impl_->preedit->SetCaretIndex(caretIndex);
    }
    // 这一帧之前候选窗是不是已经画在屏幕上：是的话，新到的第二行用动画展开；候选窗这一帧才出现时直接到位。
    const bool windowWasShown =
        ::is_global_wnd_cand_shown && Global::candidate_window_rendered_visible.load(std::memory_order_acquire);
    const std::uint64_t renderedGeneration = FillItemsFromUi();
    impl_->list->SetHoverEnabled(hoverArmed_);
    if (const auto &secondaryList = impl_->scene.SecondaryList())
    {
        secondaryList->SetHoverEnabled(hoverArmed_);
    }
    if (impl_->pager)
    {
        impl_->pager->SetHoverEnabled(hoverArmed_);
    }
    if (impl_->expandBody)
    {
        impl_->expandGrid->SetHoverEnabled(hoverArmed_);
        impl_->expandToggle->SetHoverEnabled(hoverArmed_);
    }
    // Resolve the scale once per show and thread it through measure, clamping,
    // window sizing and rendering DPI — a foreground window changing mid-show
    // must not split measure (clamped at one scale) from placement (another).
    const ResolvedCandidateScale scale = ResolveCandidateScaleForCaret(caret);
    const HalfScreenDipLimits limits = ApplyScaleToHalfScreenLimits(caret, scale.scale);
    const float maxW = limits.maxWidthDip > 1.0 ? static_cast<float>(limits.maxWidthDip) : 480.0f;
    const float maxH = limits.maxHeightDip > 1.0 ? static_cast<float>(limits.maxHeightDip) : 640.0f;
    lastShowCaret_ = caret;
    lastShowScale_ = scale;
    UpdateRowReveal(windowWasShown, maxW, maxH);
    hoverArmed_ = false;
    if (!GetCursorPos(&hoverBaseline_))
    {
        hoverBaseline_ = {};
    }
    LayoutPlaceAndPresent(caret, scale, maxW, maxH);
    ::is_global_wnd_cand_shown = true;
    FanyNamedPipe::NoteCandidatePageVisibility(true);
    // 后续候选不够填满一屏时，不用等滚动就再要一批。
    RequestMoreExpandedIfNearEnd();
    // PlaceAndShow presented while the host was still being placed; it is placed and shown only now.
    ScheduleAnimationFrame();
    if (rowRevealRunning_)
    {
        SetTimer(hwnd_, kCandidateRowRevealTimerId, kRowRevealFrameMs, nullptr);
    }
    // PlaceAndShow paints synchronously, so the page is on screen now. Echo the generation of the
    // snapshot that was actually rendered (not the latest published one) so a pending digit/space
    // selection can settle against the same page the user is looking at.
    FanyNamedPipe::NoteCandidatePagePainted(renderedGeneration, true);
    // 同一帧里画没画第二行、画的是哪一行，也回显给按键侧：Tab 只在用户看得见这一行时才切到它。
    Global::rendered_ai_row_serial.store(pendingRowSerial_, std::memory_order_release);
}

void CandidatePresenter::LayoutScene(float maxW, float maxH, float &widthDip, float &heightDip)
{
    auto layoutRoot = [&]() {
        impl_->root->InvalidateMeasure();
        const msimeui::SizeF measured = impl_->root->MeasureInLayout({maxW, maxH});
        widthDip = (std::max)(measured.width, cardMinWidthDip_ + kShadowPadLeft + kShadowPadRight);
        heightDip = (std::max)(measured.height, 36.0f);
        impl_->root->InvalidateArrange();
        impl_->root->ArrangeInLayout({0.0f, 0.0f, widthDip, heightDip});
    };
    // Late additions to the page (English / mixed merges) change
    // the card's size between two frames of the same input, and the eye reads
    // that as flicker even though every frame is complete. For one input
    // (preedit + caret + page) the card therefore only grows; it shrinks back
    // only when the natural size falls well below the kept one (a page that
    // really got smaller). Another keystroke, caret move or page turn is a
    // different page and starts from its natural size, as does Hide();
    // carrying the old size over leaves blank rows at the bottom.
    if (impl_->card)
    {
        impl_->scene.SetCardMinWidth(cardMinWidthDip_);
        impl_->card->ClearMinHeight();
    }
    layoutRoot();
    if (impl_->card)
    {
        std::wstring stickyKey = GetPreeditWithCaretMarker();
        stickyKey += L'#';
        stickyKey += std::to_wstring(Global::candidate_ui.page_index);
        // 展开与收起是两种尺寸，不能互相撑住。
        if (expanded_)
            stickyKey += L"#expanded";
        const bool hasRow = impl_->scene.HasSecondaryRow();
        if (stickyKey != stickyCardKey_)
        {
            stickyCardKey_ = std::move(stickyKey);
            stickyCardWidthDip_ = 0.0f;
            stickyCardHeightDip_ = 0.0f;
        }
        else if (stickyHadRow_ && !hasRow)
        {
            // 同一输入里第二行没了：卡片缩回没有它时的大小，不留它占过的那块空白。
            stickyCardWidthDip_ = 0.0f;
            stickyCardHeightDip_ = 0.0f;
        }
        stickyHadRow_ = hasRow;
        const msimeui::RectF natural = impl_->card->GetBounds();
        const float maxCardWidthDip = (std::max)(cardMinWidthDip_, maxW - kShadowPadLeft - kShadowPadRight);
        // fit_content 的卡片严格跟随文字宽度，只保留高度的只增不减。
        stickyCardWidthDip_ = fitContent_
                                  ? natural.width
                                  : (std::min)(StickyCardExtent(stickyCardWidthDip_, natural.width), maxCardWidthDip);
        // 第二行展开途中每一帧量出来的尺寸都比上一帧大，「只增不减」正好跟着它走。
        stickyCardHeightDip_ = StickyCardExtent(stickyCardHeightDip_, natural.height);
        if (stickyCardWidthDip_ > natural.width + 0.5f || stickyCardHeightDip_ > natural.height + 0.5f)
        {
            impl_->scene.SetCardMinWidth((std::max)(cardMinWidthDip_, stickyCardWidthDip_));
            impl_->card->SetMinHeight(stickyCardHeightDip_);
            layoutRoot();
        }
    }
}

void CandidatePresenter::LayoutPlaceAndPresent(POINT caret, const ResolvedCandidateScale &scale, float maxW, float maxH)
{
    float widthDip = 0.0f;
    float heightDip = 0.0f;
    LayoutScene(maxW, maxH, widthDip, heightDip);
    // 记住见过的最高的第二行（换了行的更高），之后决定放在光标哪一边时按它预留。
    tallestRowExtentDip_ = (std::max)(tallestRowExtentDip_, impl_->scene.SecondaryRowExtent());
    // 第二行在卡片上方展开时，卡片上面先垫一块透明空白，空白与已经展开的高度此消彼长：宿主窗口从第一帧起就在
    // 展开完的位置上不动，卡片的下沿与候选在屏幕上也一直不动，只有卡片上沿往上长。
    const float leadingSpaceDip = CandidateSecondaryRowPlacement::LeadingSpace(
        rowAbove_, rowRevealRunning_, rowRevealCardHeightDip_, impl_->card ? impl_->card->GetBounds().height : 0.0f);
    if (impl_->scene.SetLeadingSpace(leadingSpaceDip))
    {
        // 空白只改卡片在宿主里的位置，不改卡片自己的大小；按新的位置再排一遍。
        LayoutScene(maxW, maxH, widthDip, heightDip);
    }
    float cardLeftDip = 0.0f;
    float cardTopDip = 0.0f;
    if (impl_->card)
    {
        const msimeui::RectF card = impl_->card->GetBounds();
        cardLeftDip = card.x;
        cardTopDip = card.y;
    }
    PlaceAndShow(caret, widthDip, heightDip, cardLeftDip, cardTopDip, scale);
}

void CandidatePresenter::UpdateRowReveal(bool windowWasShown, float maxW, float maxH)
{
    const std::uint64_t serial = pendingRowSerial_;
    if (serial == 0)
    {
        // 没有第二行：输入变了、翻到了它不适用的状态，或它整行被去重掉。立刻收起，不做收起动画，
        // 卡片这一帧就回到单行。
        StopRowReveal();
        rowSerialShown_ = 0;
        rowAbove_ = false;
        impl_->scene.SetSecondaryRowAbove(false);
        impl_->scene.SetSecondaryRowCardWidthCap(0.0f);
        impl_->scene.SetSecondaryRowReveal(1.0f);
        return;
    }
    const double now = msimeui::NowMs();
    const auto progressAt = [this](double at) {
        const float t = static_cast<float>((std::clamp)((at - rowRevealStartMs_) / kRowRevealDurationMs, 0.0, 1.0));
        return msimeui::Easing::EaseOut()(t);
    };
    if (serial == rowSerialShown_)
    {
        // 还是那一行（换了焦点、同一输入的候选重排后重画）：动画接着走，不从头来。
        if (rowRevealRunning_)
        {
            if (now - rowRevealStartMs_ >= kRowRevealDurationMs)
            {
                StopRowReveal();
                impl_->scene.SetSecondaryRowReveal(1.0f);
            }
            else
            {
                impl_->scene.SetSecondaryRowReveal(progressAt(now));
            }
        }
        return;
    }
    rowSerialShown_ = serial;
    StopRowReveal();
    impl_->scene.SetLeadingSpace(0.0f);
    // 这一行往哪边长、竖排时最多把卡片撑多宽，都按「屏幕上已有的候选一个不挪」定，规则见
    // CandidateSecondaryRowPlacement::GrowsUpward / CardWidthCap。放不下的建议在行里换行。
    rowAbove_ = CandidateSecondaryRowPlacement::GrowsUpward(windowWasShown, lastPlacedAboveCaret_);
    impl_->scene.SetSecondaryRowAbove(rowAbove_);
    impl_->scene.SetSecondaryRowCardWidthCap(
        CandidateSecondaryRowPlacement::CardWidthCap(windowWasShown, lastCardRoomRightDip_));
    if (!windowWasShown || !SystemAnimationsEnabled())
    {
        impl_->scene.SetSecondaryRowReveal(1.0f);
        return;
    }
    // 先量出展开完的尺寸：宿主窗口按它留地方，摆在光标上方还是下方也按它定。只量不留，
    // 「同一输入里卡片只增不减」那套状态在下面按真实的这一帧去走。
    impl_->scene.SetSecondaryRowReveal(1.0f);
    impl_->root->InvalidateMeasure();
    const msimeui::SizeF finalSize = impl_->root->MeasureInLayout({maxW, maxH});
    impl_->root->InvalidateArrange();
    impl_->root->ArrangeInLayout({0.0f, 0.0f, finalSize.width, finalSize.height});
    rowRevealHostWidthDip_ = (std::max)(finalSize.width, cardMinWidthDip_ + kShadowPadLeft + kShadowPadRight);
    rowRevealHostHeightDip_ = (std::max)(finalSize.height, 36.0f);
    rowRevealCardWidthDip_ = impl_->card ? impl_->card->GetBounds().width : 0.0f;
    rowRevealCardHeightDip_ = impl_->card ? impl_->card->GetBounds().height : 0.0f;
    rowRevealStartMs_ = now;
    rowRevealRunning_ = true;
    impl_->scene.SetSecondaryRowReveal(0.0f);
}

void CandidatePresenter::StepRowReveal()
{
    if (!rowRevealRunning_ || !impl_ || !impl_->root)
    {
        StopRowReveal();
        return;
    }
    const double elapsed = msimeui::NowMs() - rowRevealStartMs_;
    const bool finished = elapsed >= kRowRevealDurationMs;
    const float t = static_cast<float>((std::clamp)(elapsed / kRowRevealDurationMs, 0.0, 1.0));
    impl_->scene.SetSecondaryRowReveal(finished ? 1.0f : msimeui::Easing::EaseOut()(t));
    const HalfScreenDipLimits limits = ApplyScaleToHalfScreenLimits(lastShowCaret_, lastShowScale_.scale);
    const float maxW = limits.maxWidthDip > 1.0 ? static_cast<float>(limits.maxWidthDip) : 480.0f;
    const float maxH = limits.maxHeightDip > 1.0 ? static_cast<float>(limits.maxHeightDip) : 640.0f;
    // 最后一帧仍带着「展开完的尺寸」去摆放，摆完再结束动画：最后一帧与前面各帧用的是同一套摆放依据。
    LayoutPlaceAndPresent(lastShowCaret_, lastShowScale_, maxW, maxH);
    if (finished)
    {
        StopRowReveal();
    }
}

void CandidatePresenter::StopRowReveal()
{
    rowRevealRunning_ = false;
    rowRevealHostWidthDip_ = 0.0f;
    rowRevealHostHeightDip_ = 0.0f;
    rowRevealCardWidthDip_ = 0.0f;
    rowRevealCardHeightDip_ = 0.0f;
    if (hwnd_)
    {
        KillTimer(hwnd_, kCandidateRowRevealTimerId);
    }
}

void CandidatePresenter::SetPinnedCardOrigin(const POINT *origin)
{
    cardOriginPinned_ = origin != nullptr;
    pinnedCardOrigin_ = origin ? *origin : POINT{};
}

void CandidatePresenter::Hide()
{
    cardOriginPinned_ = false;
    if (!hwnd_)
    {
        return;
    }
    CloseContextMenu(false);
    StopAnimationFrames();
    animationClockRunning_ = false;
    ::is_global_wnd_cand_shown = false;
    FanyNamedPipe::NoteCandidatePageVisibility(false);
    hoverArmed_ = false;
    wheelDeltaAccumulator_ = 0;
    SetExpanded(false);
    // 候选窗收起：第二行跟着没有了，下一次显示从单行开始。
    StopRowReveal();
    rowSerialShown_ = 0;
    pendingRowSerial_ = 0;
    stickyHadRow_ = false;
    rowAbove_ = false;
    rowWords_.clear();
    Global::rendered_ai_row_serial.store(0, std::memory_order_release);
    if (impl_ && impl_->scene.Root())
    {
        impl_->scene.SetSecondaryRow({});
        impl_->scene.SetSecondaryRowReveal(1.0f);
        impl_->scene.SetSecondaryRowAbove(false);
        impl_->scene.SetSecondaryRowCardWidthCap(0.0f);
        impl_->scene.SetLeadingSpace(0.0f);
    }
    if (impl_ && impl_->list)
    {
        impl_->list->SetHoverEnabled(false);
    }
    if (impl_ && impl_->pager)
    {
        impl_->pager->SetHoverEnabled(false);
    }
    if (impl_ && impl_->expandBody)
    {
        impl_->expandGrid->SetHoverEnabled(false);
        impl_->expandToggle->SetHoverEnabled(false);
    }
    // Cloaking keeps the swap chain's last frame. The next show presents and
    // then uncloaks, but DWM may compose the uncloaked host before it latches
    // that present: one frame of the previous card at the new origin. After a
    // wide card, a narrower one clamped to the right screen edge sits further
    // right, so the stale card spilled onto the next monitor. Leave nothing
    // behind to show.
    PresentEmptyFrame();
    SetCandidateHostCloaked(true);
    lastHostWidthPx_ = 0;
    lastHostHeightPx_ = 0;
    stickyCardKey_.clear();
    stickyCardWidthDip_ = 0.0f;
    stickyCardHeightDip_ = 0.0f;
    SetWindowPos(hwnd_, nullptr, 0, Global::INVALID_Y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void CandidatePresenter::Present()
{
    if (!bound_ || !hwnd_ || !impl_ || !impl_->window)
    {
        return;
    }
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const UINT width = static_cast<UINT>((std::max)(1L, rc.right));
    const UINT height = static_cast<UINT>((std::max)(1L, rc.bottom));
    if (!impl_->resources.EnsureForComposition(hwnd_))
    {
        if (!impl_->resources.UsesBackdropComposition())
        {
            return;
        }
        // 建不起 Windows.UI.Composition：本次运行退回交换链，并让下一次 ApplySkin 换回不透明底色。
        CAND_DIAG_LOGF(L"candidate-d2d backdrop composition unavailable, falling back to swap chain");
        backdropUnavailable_ = true;
        backdropActive_ = false;
        lastSkinFingerprint_.clear();
        impl_->resources.SetBackdropComposition(false);
        if (!impl_->resources.EnsureForComposition(hwnd_))
        {
            return;
        }
    }
    impl_->resources.Resize(width, height);
    // Samples the animation clock for this frame and starts the next-frame deadline over.
    impl_->resources.BeginFrame();
    if (!impl_->resources.BeginDraw())
    {
        return;
    }
    ID2D1RenderTarget *target = impl_->resources.GetRenderTarget();
    target->Clear(D2D1::ColorF(0, 0.0f));
    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        const float dpi = impl_->window->GetDpi();
        float layoutW = msimeui::PixelsToDips(static_cast<float>(width), dpi);
        float layoutH = msimeui::PixelsToDips(static_cast<float>(height), dpi);
        // Host HWND is larger than the card (shadow padding, 64px buckets, and a
        // grow-only size while typing). Stretching the scene to that HWND fills
        // the rounded card with empty space. Keep layout at the measured DIP size.
        if (lastLayoutWidthDip_ > 0.0f && lastLayoutHeightDip_ > 0.0f)
        {
            if (!impl_->hostExpandedForMenu)
            {
                layoutW = lastLayoutWidthDip_;
                layoutH = lastLayoutHeightDip_;
            }
            else
            {
                // The grown host gives the popup its room, but it must never give
                // the card less than it was measured with: next to the right or
                // bottom screen edge PlaceAndShow trims the host below the
                // measured size, and the plan cannot grow it past the work area,
                // so the client alone would re-measure the card narrower and wrap
                // the candidate row. The scene shifts the root by the offset, so
                // the card needs its measured size past that offset.
                layoutW = (std::max)(layoutW, lastLayoutWidthDip_ + impl_->menuContentOffsetDip.x);
                layoutH = (std::max)(layoutH, lastLayoutHeightDip_ + impl_->menuContentOffsetDip.y);
            }
        }
        scene->EnsureLayout({layoutW, layoutH});
        scene->Render(impl_->resources);
    }
    if (backdropActive_ && impl_->card)
    {
        // 和这一帧的内容同一次提交，卡片怎么伸缩毛玻璃都贴着它。
        impl_->resources.SetBackdrop(impl_->card->GetBounds(), backdropRadiusDip_);
    }
    const HRESULT hr = impl_->resources.EndDraw();
    if (hr == D2DERR_RECREATE_TARGET)
    {
        impl_->resources.DiscardTarget();
        return;
    }
    impl_->resources.Present();
    ScheduleAnimationFrame();
}

void CandidatePresenter::ScheduleAnimationFrame()
{
    if (!hwnd_ || !impl_ || !impl_->window)
    {
        return;
    }
    const msimeui::Scene *scene = impl_->window->GetScene();
    const auto deadline = scene ? scene->GetNextFrameDeadline() : std::nullopt;
    // While placing, PlaceAndShow presents and schedules once the host is visible; a hidden or
    // parked host has nothing on screen to animate.
    if (!deadline || placingHost_ || !::is_global_wnd_cand_shown || !IsWindowVisible(hwnd_))
    {
        StopAnimationFrames();
        return;
    }
    const auto wait =
        std::chrono::ceil<std::chrono::milliseconds>(*deadline - msimeui::DeviceResources::AnimationClock::now());
    const UINT delay = static_cast<UINT>((std::clamp)(wait.count(), static_cast<long long>(USER_TIMER_MINIMUM),
                                                      static_cast<long long>(USER_TIMER_MAXIMUM)));
    // One shot per frame, replacing any pending one. A little slack lets Windows batch the wake-up
    // with others without visibly changing the frame timing.
    SetCoalescableTimer(hwnd_, kCandidateAnimationTimerId, delay, nullptr, (std::min)(delay / 10U, 8U));
}

void CandidatePresenter::StopAnimationFrames()
{
    if (hwnd_)
    {
        KillTimer(hwnd_, kCandidateAnimationTimerId);
    }
}

void CandidatePresenter::PresentEmptyFrame()
{
    if (!bound_ || !impl_)
    {
        return;
    }
    if (!impl_->resources.BeginDraw())
    {
        return;
    }
    impl_->resources.GetRenderTarget()->Clear(D2D1::ColorF(0, 0.0f));
    impl_->resources.SetBackdrop({}, 0.0f);
    if (impl_->resources.EndDraw() == D2DERR_RECREATE_TARGET)
    {
        impl_->resources.DiscardTarget();
        return;
    }
    impl_->resources.Present();
}

void CandidatePresenter::ArmHoverIfPointerMoved()
{
    POINT now{};
    if (!GetCursorPos(&now))
    {
        return;
    }
    const int dx = now.x - hoverBaseline_.x;
    const int dy = now.y - hoverBaseline_.y;
    if (dx * dx + dy * dy < 4)
    {
        return;
    }
    hoverArmed_ = true;
    if (impl_ && impl_->list)
    {
        impl_->list->SetHoverEnabled(true);
    }
    if (impl_ && impl_->scene.SecondaryList())
    {
        impl_->scene.SecondaryList()->SetHoverEnabled(true);
    }
    if (impl_ && impl_->pager)
    {
        impl_->pager->SetHoverEnabled(true);
    }
    if (impl_ && impl_->expandBody)
    {
        impl_->expandGrid->SetHoverEnabled(true);
        impl_->expandToggle->SetHoverEnabled(true);
    }
}

void CandidatePresenter::NoteHoverOverItem(POINT clientPoint)
{
    // 指针只是从候选窗上划过不算选词，要真的停到某个候选上才冻结这一页的顺序。
    const std::uint64_t generation = Global::rendered_candidate_page_generation.load(std::memory_order_acquire);
    if (generation == hoverNotedGeneration_ || !impl_ || !impl_->list || !impl_->window)
    {
        return;
    }
    const msimeui::PointF point = impl_->window->ClientPixelsToDips(clientPoint);
    for (size_t index = 0; impl_->list->GetItem(index) != nullptr; ++index)
    {
        const msimeui::RectF bounds = impl_->list->GetItemBounds(index);
        if (point.x >= bounds.x && point.x < bounds.x + bounds.width && point.y >= bounds.y &&
            point.y < bounds.y + bounds.height)
        {
            FanyNamedPipe::NoteCandidateUiInteraction(generation);
            hoverNotedGeneration_ = generation;
            return;
        }
    }
}

bool CandidatePresenter::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    if (!bound_ || !impl_ || !impl_->window)
    {
        return false;
    }
    switch (message)
    {
    case WM_ERASEBKGND:
        return true;
    case WM_TIMER:
        if (wParam == kCandidateRowRevealTimerId)
        {
            if (::is_global_wnd_cand_shown && !placingHost_)
            {
                StepRowReveal();
            }
            else
            {
                StopRowReveal();
            }
            return true;
        }
        if (wParam != kCandidateAnimationTimerId)
        {
            return false;
        }
        // One-shot: the Present below schedules the next frame if anything still animates.
        StopAnimationFrames();
        if (::is_global_wnd_cand_shown && !placingHost_)
        {
            Present();
        }
        return true;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd_, &ps);
        Present();
        EndPaint(hwnd_, &ps);
        return true;
    }
    case WM_SIZE:
        if (::is_global_wnd_cand_shown)
        {
            impl_->resources.Resize(static_cast<UINT>(LOWORD(lParam)), static_cast<UINT>(HIWORD(lParam)));
            if (!placingHost_)
            {
                Present();
            }
        }
        return true;
    case WM_MOUSEMOVE:
        ArmHoverIfPointerMoved();
        if (!hoverArmed_ && !(impl_ && impl_->contextMenuOpen))
        {
            return true;
        }
        if (hoverArmed_)
        {
            NoteHoverOverItem(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        }
        impl_->window->DispatchImportedMessage(message, wParam, lParam);
        Present();
        return true;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MOUSELEAVE:
        impl_->window->DispatchImportedMessage(message, wParam, lParam);
        Present();
        return true;
    case WM_TOGGLE_CANDIDATE_EXPAND:
        ToggleExpanded();
        return true;
    case WM_MOUSEWHEEL: {
        if (impl_->expandBody && expanded_)
        {
            // 卷轴展开皮肤展开时：滚轮上下滚动面板，不翻页，也不受「滚轮翻页」开关约束。
            // 收起时和其他皮肤一样按下面的规则翻页。
            wheelDeltaAccumulator_ = 0;
            if (!::is_global_wnd_cand_shown)
            {
                return true;
            }
            if (impl_->contextMenuOpen)
            {
                CloseContextMenu(true);
                return true;
            }
            ScrollExpanded(GET_WHEEL_DELTA_WPARAM(wParam));
            return true;
        }
        if (!GetConfiguredPagingMouseWheelEnabled())
        {
            // Leave the message to DefWindowProc, exactly as before the feature
            // existed. WM_PAGE_CANDIDATE checks the same setting for both hosts;
            // this early-out only keeps a disabled wheel from being swallowed.
            wheelDeltaAccumulator_ = 0;
            return false;
        }
        if (!::is_global_wnd_cand_shown)
        {
            // Hide() only parks the host off-screen, so a wheel message posted
            // just before the page went away can still arrive here.
            wheelDeltaAccumulator_ = 0;
            return true;
        }
        if (impl_->contextMenuOpen)
        {
            // Scrolling dismisses the open context menu and consumes the event.
            wheelDeltaAccumulator_ = 0;
            CloseContextMenu(true);
            return true;
        }
        const CandidateWheel::PagingSteps steps =
            CandidateWheel::ConsumeWheelDelta(wheelDeltaAccumulator_, GET_WHEEL_DELTA_WPARAM(wParam), WHEEL_DELTA);
        // Route through the host WndProc like every other candidate UI action
        // instead of reaching into the IPC layer from the window layer.
        if (steps.page_up > 0)
        {
            PostMessageW(hwnd_, WM_PAGE_CANDIDATE, CANDIDATE_PAGE_PREVIOUS, steps.page_up);
        }
        if (steps.page_down > 0)
        {
            PostMessageW(hwnd_, WM_PAGE_CANDIDATE, CANDIDATE_PAGE_NEXT, steps.page_down);
        }
        return true;
    }
    default:
        return false;
    }
}

CandidatePresenter::~CandidatePresenter() = default;
