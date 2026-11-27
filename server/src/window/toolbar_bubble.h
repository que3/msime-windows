#pragma once

// 悬浮工具栏的「说话框」：Direct2D 自绘的置顶、不抢焦点的分层小窗，锚定在工具栏的某个按钮上，
// 适配当前皮肤配色。显示约 5 秒后自动淡出（鼠标悬停时暂停计时）。正文里可带一段可点击的链接
// （打开文件 / 目录，或打开设置程序的某一页）。什么时候显示什么由调用方（阶段 B）决定。
//
// 线程安全：Show / Hide 可在任意线程调用（内部派发到气泡自己的 UI 线程）。
#include <d2d1.h>
#include <dwrite.h>
#include <functional>
#include <optional>
#include <string>
#include <windows.h>

struct FloatingToolbarSkin;

namespace ToolbarBubble
{
struct Content
{
    std::wstring text;        // 正文，可多行（自动换行，最多约 3 行，超出省略）。
    std::wstring link_text;   // 可点击的那一段（通常是文件完整路径）；空 = 没有链接。
    std::wstring link_target; // 文件 / 目录路径 → ShellExecute 打开；L"settings:<启动参数>"
                              // （如 settings:--meeting-minutes）→ 打开设置程序对应页。
    int duration_ms = 5000;   // 自动消失；鼠标悬停在气泡上时暂停计时，移开后再留 2 秒。
};

enum class Anchor
{
    MinutesButton,
    VoiceButton,
};

// 任意线程可调。已有气泡时替换内容并重新计时。
void Show(Anchor anchor, const Content &content);
void Hide();

// 锚点提供者：返回对应按钮当前的屏幕矩形（像素）；按钮 / 工具栏不可见时返回 nullopt，
// 气泡退回主显示器工作区右下角（不画尖角）。由 FloatingToolbarPresenter 注册。
using AnchorProvider = std::function<std::optional<RECT>(Anchor)>;
void SetAnchorProvider(AnchorProvider provider);

// ---- 以下是纯逻辑 / 绘制件，供离屏自检与单元测试复用 ----------------------------------------

// 气泡的几何（DIP，局部坐标，原点为气泡窗口左上角）。
struct Layout
{
    float width = 0.0f;
    float height = 0.0f;
    // 圆角矩形主体（不含尖角）的区域。
    D2D1_RECT_F body = {};
    // 尖角：hasTail 为 false 时不画。tailDown 为 true 时尖角在主体下沿、朝下（气泡在锚点上方）。
    bool hasTail = false;
    bool tailDown = false;
    float tailCenterX = 0.0f; // 尖角中心的 x（局部 DIP）
    float tailHalfWidth = 0.0f;
    float tailHeight = 0.0f;
    // 气泡窗口左上角应放到的屏幕位置（像素）。
    int screenLeftPx = 0;
    int screenTopPx = 0;
};

// 气泡尺寸上限与边距（DIP）。
inline constexpr float kBubbleMaxWidthDip = 360.0f;
inline constexpr float kBubblePaddingDip = 12.0f;
inline constexpr float kBubbleRadiusDip = 8.0f;
inline constexpr float kBubbleTailHalfWidthDip = 8.0f;
inline constexpr float kBubbleTailHeightDip = 7.0f;
inline constexpr float kBubbleEdgeGapDip = 16.0f; // 退回右下角时的内缩，以及贴屏幕边时的留白

// 纯布局：按锚点矩形（像素；anchorValid=false 时忽略，退回右下角）、工作区（像素）、DPI 缩放，
// 以及正文主体内容尺寸（DIP，不含尖角）算出气泡几何与屏幕位置。横排 / 多显示器 / 各 DPI 下不越出工作区。
Layout ComputeBubbleLayout(const RECT &anchorRect, bool anchorValid, const RECT &workArea, float scale,
                           float contentWidthDip, float contentHeightDip);

// 长路径中间省略到不超过 maxChars 个码点：C:\Users\…\文件名.txt。
std::wstring ElideMiddle(const std::wstring &text, size_t maxChars);

// 气泡绘制用的配色，取自当前工具栏皮肤。
struct Colors
{
    D2D1_COLOR_F fill;
    D2D1_COLOR_F border;
    D2D1_COLOR_F text;
    D2D1_COLOR_F link;
    bool shadow = false;
};
Colors ColorsFromSkin(const FloatingToolbarSkin &skin);

// 在 target 上按 layout 画出气泡（主体 + 尖角 + 正文 + 链接）。假定坐标系已是 DIP。
// 返回链接文字的局部 DIP 矩形（无链接时宽高为 0），供命中测试。
D2D1_RECT_F Draw(ID2D1RenderTarget *target, IDWriteFactory *dwrite, const Colors &colors, const Content &content,
                 const Layout &layout);
} // namespace ToolbarBubble
