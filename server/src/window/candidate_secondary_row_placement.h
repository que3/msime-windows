#pragma once

#include <algorithm>

// 候选窗第二行（AI 行）怎么摆，几条纯规则。原则只有一条：第二行晚到，屏幕上已经显示的候选一个像素都不挪。
// CandidatePresenter 按这里的规则摆放，测试直接测这些规则。所有尺寸都是 DIP。
namespace CandidateSecondaryRowPlacement
{
// 决定卡片放在光标下方还是上方时按多高的卡片来算（交给 AdjustCandidateWindowPosition 的 decisionHeightDip，
// 0 表示按卡片当前的高度）。
// - 展开动画途中按展开完的高度：卡片不会长到一半才发现下方放不下、跳到光标上方。
// - 这次会话可能出现第二行而它还没来时，加上为它预留的高度（rowReserve：单行的高度，见过更高的第二行时按
//   见过的最高那一行）：下方放不下它的，一开始就放到上方，行到达时卡片不必从光标下方翻上去（与竖排按见过的
//   最高列表来定是同一个道理）。
inline float DecisionHeight(bool revealRunning, float revealFinalCardHeight, bool rowMayAppear, bool hasRow,
                            float cardHeight, float rowReserve)
{
    if (revealRunning)
        return revealFinalCardHeight;
    if (rowMayAppear && !hasRow)
        return cardHeight + rowReserve;
    return 0.0f;
}

// 第二行往哪边长：卡片已经画在光标上方时，它的下沿贴着光标所在的行，第二行排在候选上方、往上长；
// 否则排在候选下方、往下长。候选窗与第二行同一帧出现时屏幕上还没有候选要保住，按平常排在下方。
inline bool GrowsUpward(bool windowWasShown, bool cardAboveCaret)
{
    return windowWasShown && cardAboveCaret;
}

// 竖排第二行最多把卡片撑到多宽（0 为不另设上限）：卡片已经在屏幕上时，是它左沿到屏幕右边的距离，
// 卡片不必为了留在屏幕里往左挪。
inline float CardWidthCap(bool windowWasShown, float roomRightDip)
{
    return windowWasShown && roomRightDip > 1.0f ? roomRightDip : 0.0f;
}

// 往上展开途中卡片上面垫多高的透明空白：展开完的卡片高度减去这一帧的高度。宿主窗口因此从第一帧起就停在
// 展开完的位置上，卡片下沿与候选不动，只有卡片上沿往上长。
inline float LeadingSpace(bool growsUpward, bool revealRunning, float revealFinalCardHeight, float cardHeight)
{
    return growsUpward && revealRunning ? (std::max)(0.0f, revealFinalCardHeight - cardHeight) : 0.0f;
}
} // namespace CandidateSecondaryRowPlacement
