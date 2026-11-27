#pragma once

#include "utils/window_utils.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <windows.h>

namespace FanyImeUi
{
struct CandidateMenuMetrics;
}

class CandidatePresenter
{
  public:
    static CandidatePresenter &Instance();

    bool Bind(HWND hwnd);
    bool IsBound() const;
    void ShowFromGlobalState();
    void ShowFromGlobalState(POINT caret);
    void Hide();
    void Present();
    bool HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);
    // Puts the opaque card's top-left exactly on this physical point instead of
    // deriving it from the caret, for when no caret position is known at all.
    // nullptr returns to caret placement; Hide() clears it too.
    void SetPinnedCardOrigin(const POINT *origin);

  private:
    CandidatePresenter();
    ~CandidatePresenter();
    CandidatePresenter(const CandidatePresenter &) = delete;
    CandidatePresenter &operator=(const CandidatePresenter &) = delete;

    void RebuildScene();
    void ApplySkin();
    // Returns the generation of the snapshot that was actually rendered, so the caller can echo it
    // back to Global::rendered_candidate_page_generation once the paint is on screen.
    std::uint64_t FillItemsFromUi();
    // `scale` carries the scale resolved once per show in ShowFromGlobalState
    // so measure, clamping, sizing and rendering all share one source; an
    // unset (scale == 0) value makes PlaceAndShow resolve it itself.
    void PlaceAndShow(POINT caret, float widthDip, float heightDip, float cardLeftDip, float cardTopDip,
                      const ResolvedCandidateScale &scale = {});
    // ShowFromGlobalState 的后半段：排版、摆放、呈现。展开动画的每一帧也走它。
    void LayoutPlaceAndPresent(POINT caret, const ResolvedCandidateScale &scale, float maxWidthDip, float maxHeightDip);
    // Hide leaves the host cloaked; clearing it keeps the next uncloak from
    // briefly showing the previous card.
    void PresentEmptyFrame();
    void ArmHoverIfPointerMoved();
    void NoteHoverOverItem(POINT clientPoint);
    void CommitItem(size_t pageIndex);
    // 点了候选下方第二行（AI 行）里的第几项。
    void CommitSecondaryItem(size_t index);
    // 按场景当前的内容排一遍版（含「同一输入里卡片只增不减」），给出交给宿主窗口的布局尺寸。
    void LayoutScene(float maxWidthDip, float maxHeightDip, float &widthDip, float &heightDip);
    // 第二行的展开动画：新的一行到达时从 0 展开到 1，约 120ms、缓出。windowWasShown 为假（这一行和候选窗
    // 同一帧出现）或系统关了动画时直接到位；同一行重画不重播。
    void UpdateRowReveal(bool windowWasShown, float maxWidthDip, float maxHeightDip);
    void StepRowReveal();
    void StopRowReveal();
    // 卷轴展开面板：点选网格里的候选、切换展开、滚到底部时再要一批、滚轮。
    void CommitExpandedItem(size_t gridIndex);
    void SetExpanded(bool expanded);
    void ToggleExpanded();
    void RequestMoreExpandedIfNearEnd();
    void ScrollExpanded(short delta);
    void ShowItemContextMenu(size_t pageIndex, POINT clientPoint);
    void CloseContextMenu(bool restoreHost);
    void OpenFixSubmenu();
    void CloseFixSubmenu();
    void ExpandHostForMenu(POINT clickScreen, const FanyImeUi::CandidateMenuMetrics &metrics);
    // Returns whether the host was grown and has been moved back.
    bool RestoreHostAfterMenu();
    // 动图的帧时钟：Present 之后按场景给出的下一次换帧时刻排一个一次性定时器，到点再 Present。
    // 只在候选窗显示时排；隐藏、换皮肤、窗口销毁时停。
    void ScheduleAnimationFrame();
    void StopAnimationFrames();

    struct Impl;
    std::unique_ptr<Impl> impl_;
    HWND hwnd_ = nullptr;
    bool bound_ = false;
    bool hoverArmed_ = false;
    bool ignoreSelectionCallback_ = false;
    // Set while PlaceAndShow resizes the host; it presents right afterwards.
    bool placingHost_ = false;
    bool cardOriginPinned_ = false;
    POINT pinnedCardOrigin_{};
    POINT hoverBaseline_{};
    // 已为哪一页报过「指针停在候选上」，同一页只报一次。
    std::uint64_t hoverNotedGeneration_ = 0;
    // 卡片最小宽度：默认 160，外部皮肤的 min_width_dip 与装饰图宽度可以把它撑大，
    // 装饰图因此始终落在卡片宽度之内。
    float cardMinWidthDip_ = 160.0f;
    // 皮肤开了 fit_content：没有默认的 160，卡片宽度也不在同一输入里只增不减。
    bool fitContent_ = false;
    // 只有 v2（canvas）皮肤播放动图；v1 皮肤的图片保持原先的静态首帧。
    bool skinAnimates_ = false;
    // 皮肤要亚克力且系统开着透明效果时，卡片下面垫一层系统毛玻璃（DeviceResources 的 backdrop composition）。
    bool backdropActive_ = false;
    // 这台机器建不起 Windows.UI.Composition（低于 Win10 1903 等）时置位，本次运行不再尝试，退回交换链。
    bool backdropUnavailable_ = false;
    float backdropRadiusDip_ = 0.0f;
    // 动画从候选窗这一次显示起算；隐藏或换皮肤后，下一次显示重新从第一帧开始。
    bool animationClockRunning_ = false;
    std::string lastSkinFingerprint_;
    int lastHostWidthPx_ = 0;
    int lastHostHeightPx_ = 0;
    float lastLayoutWidthDip_ = 0.0f;
    float lastLayoutHeightDip_ = 0.0f;
    // Largest card size kept for the current input (preedit + caret + page,
    // stickyCardKey_); a new key or Hide() starts from the natural size.
    std::wstring stickyCardKey_;
    float stickyCardWidthDip_ = 0.0f;
    float stickyCardHeightDip_ = 0.0f;
    int wheelDeltaAccumulator_ = 0;
    // 卷轴展开面板的界面状态。展开与收起只认展开按钮，继续输入时保持；候选窗关闭时收起。
    bool expanded_ = false;
    // 网格里显示的后续候选，取自最近一次画出来的候选页；expandedStart_ 是第一个的绝对下标。
    int expandedStart_ = 0;
    std::vector<std::wstring> expandedWords_;
    // 上一次请求再展开时网格里有多少个候选，同一批不重复请求。
    size_t expandRequestedCount_ = 0;
    int expandRows_ = 4;
    float expandRowStepDip_ = 30.0f;
    // 候选下方第二行（AI 行）。rowWords_ 是最近一次画出来的各项文字，点选时连同下标交给任务线程核对。
    std::vector<std::wstring> rowWords_;
    // 最近一次取到的候选页带的行序号（0 = 没有行）；rowSerialShown_ 是已经开始显示的那一行。
    std::uint64_t pendingRowSerial_ = 0;
    std::uint64_t rowSerialShown_ = 0;
    // 展开动画：起始时刻与是否在进行。进行期间宿主窗口按展开完的尺寸留够地方，往上翻不翻也按展开完的高度定，
    // 途中宿主不再改大小、卡片不会中途从光标下方跳到上方。
    double rowRevealStartMs_ = 0.0;
    bool rowRevealRunning_ = false;
    float rowRevealHostWidthDip_ = 0.0f;
    float rowRevealHostHeightDip_ = 0.0f;
    float rowRevealCardWidthDip_ = 0.0f;
    float rowRevealCardHeightDip_ = 0.0f;
    // 同一输入里上一帧有没有第二行：行没了卡片要缩回去，不能被「只增不减」留住它占过的地方。
    bool stickyHadRow_ = false;
    // 当前这一行排在候选上方（行到达时卡片已经在光标上方）。见 UpdateRowReveal。
    bool rowAbove_ = false;
    // 候选页快照说这次会话可能出现 AI 行：决定放在光标哪一边时为它预留一行。
    bool rowMayAppear_ = false;
    // 最近一次摆放：卡片是否在光标上方，卡片左沿到屏幕右边还有多宽（DIP）。
    bool lastPlacedAboveCaret_ = false;
    float lastCardRoomRightDip_ = 0.0f;
    // 见过的最高的第二行（含它与候选之间的行距）。只有一行时等于单行的高度，换了行的更高；第二行可能出现时，
    // 决定放在光标哪一边按它预留。换皮肤、字号、排列方式时清零。
    float tallestRowExtentDip_ = 0.0f;
    // 动画帧要重新摆放，用的是这一次显示定下的光标与缩放。
    POINT lastShowCaret_{};
    ResolvedCandidateScale lastShowScale_{};
};
