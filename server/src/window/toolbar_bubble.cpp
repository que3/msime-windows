#include "window/toolbar_bubble.h"

#include "config/ime_config.h"
#include "skin/candidate_skin_catalog.h"
#include "utils/common_utils.h"
#include "window/floating_toolbar_skin.h"

#include "msimeui/Fonts.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <optional>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <string>
#include <thread>
#include <windowsx.h>
#include <wrl/client.h>

#pragma comment(lib, "Shcore.lib")
#pragma comment(lib, "Dwmapi.lib")

using Microsoft::WRL::ComPtr;

namespace ToolbarBubble
{
namespace
{
constexpr float kBodyFontDip = 13.0f;
constexpr float kLineHeightFactor = 1.35f;
constexpr float kTextLinkGapDip = 6.0f;
constexpr int kMaxBodyLines = 3;

std::mutex g_providerMutex;
AnchorProvider g_provider;

// 按当前配置（候选皮肤 + 悬浮工具栏主题）完整解析工具栏配色，含外部皮肤覆盖与点亮配色回退。
// 与 FloatingToolbarPresenter::ApplyTheme 的配色解析同一套。
FloatingToolbarSkin ResolveConfiguredToolbarSkin()
{
    const bool light = ResolveConfiguredTheme(GetConfiguredThemeFtb()) == "light";
    const std::string skinId = GetConfiguredCandidateSkin();
    const std::filesystem::path skinsRoot = std::filesystem::path(CommonUtils::get_ime_data_path_w()) / L"skins";
    std::optional<CandidateSkinCatalog::Package> package;
    std::string baseSkinId = skinId;
    if (!CandidateSkinCatalog::IsBuiltIn(skinId))
    {
        package = CandidateSkinCatalog::LoadSupported(skinsRoot, skinId, GetConfiguredCandidateWindowLayout(),
                                                      ResolveConfiguredTheme(GetConfiguredThemeCand()));
        baseSkinId = package ? package->base : "fluent";
    }
    FloatingToolbarSkin skin =
        ResolveFloatingToolbarSkin(CandidateSkinCatalog::ResolveBuiltInLook(skinsRoot, baseSkinId), light);
    if (package)
    {
        ApplyFloatingToolbarSkinOverrides(skin, *package, light);
    }
    FinalizeToolbarActiveColors(skin);
    return skin;
}

AnchorProvider CurrentProvider()
{
    std::lock_guard<std::mutex> lock(g_providerMutex);
    return g_provider;
}

ComPtr<IDWriteTextLayout> BuildBodyLayout(IDWriteFactory *dwrite, const std::wstring &text, float maxWidthDip,
                                          float maxHeightDip)
{
    if (!dwrite || text.empty())
    {
        return nullptr;
    }
    ComPtr<IDWriteTextFormat> format;
    if (FAILED(dwrite->CreateTextFormat(msimeui::UiFontFamily(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, kBodyFontDip, L"",
                                        format.GetAddressOf())))
    {
        return nullptr;
    }
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(format.Get(), ellipsis.GetAddressOf())))
    {
        DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        format->SetTrimming(&trimming, ellipsis.Get());
    }
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), format.Get(), maxWidthDip,
                                        maxHeightDip, layout.GetAddressOf())))
    {
        return nullptr;
    }
    return layout;
}

ComPtr<IDWriteTextLayout> BuildLinkLayout(IDWriteFactory *dwrite, const std::wstring &text, float maxWidthDip)
{
    if (!dwrite || text.empty())
    {
        return nullptr;
    }
    ComPtr<IDWriteTextFormat> format;
    if (FAILED(dwrite->CreateTextFormat(msimeui::UiFontFamily(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, kBodyFontDip, L"",
                                        format.GetAddressOf())))
    {
        return nullptr;
    }
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), format.Get(), maxWidthDip,
                                        kBodyFontDip * kLineHeightFactor, layout.GetAddressOf())))
    {
        return nullptr;
    }
    return layout;
}

float LayoutWidth(IDWriteTextLayout *layout)
{
    if (!layout)
    {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics)))
    {
        return 0.0f;
    }
    return metrics.widthIncludingTrailingWhitespace;
}

// 文件路径 → 一行放得下的链接文字。先按字符数把长路径中间省略，再用实际字宽量：还超出 maxWidthDip 就继续
// 缩，直到放得下。只按字符数省略是不够的——中文字比英文字母宽一倍，路径里中文一多（中文用户名、
// 「水杉会议纪要」目录）就会超宽，而链接这一行不换行、超出部分会被裁掉，文件名的尾巴就看不见了。
std::wstring LinkDisplayText(IDWriteFactory *dwrite, const Content &content, float maxWidthDip)
{
    if (content.link_text.empty())
    {
        return {};
    }
    constexpr size_t kMaxChars = 48;
    constexpr size_t kMinChars = 9;
    size_t chars = std::min(content.link_text.size(), kMaxChars);
    std::wstring candidate = ElideMiddle(content.link_text, chars);
    while (dwrite && chars > kMinChars)
    {
        // 量宽度时不限宽：BuildLinkLayout 是不换行的单行布局。
        ComPtr<IDWriteTextLayout> layout = BuildLinkLayout(dwrite, candidate, 100000.0f);
        if (!layout || LayoutWidth(layout.Get()) <= maxWidthDip)
        {
            break;
        }
        --chars;
        candidate = ElideMiddle(content.link_text, chars);
    }
    return candidate;
}

bool OpenLinkTarget(const std::wstring &target)
{
    if (target.empty())
    {
        return false;
    }
    constexpr wchar_t kSettingsPrefix[] = L"settings:";
    if (target.rfind(kSettingsPrefix, 0) == 0)
    {
        const std::wstring argument = target.substr(std::size(kSettingsPrefix) - 1);
        std::wstring modulePath(32768, L'\0');
        const DWORD length = GetModuleFileNameW(nullptr, modulePath.data(), static_cast<DWORD>(modulePath.size()));
        if (length == 0 || length >= modulePath.size())
        {
            return false;
        }
        modulePath.resize(length);
        const std::filesystem::path exe =
            std::filesystem::path(modulePath).parent_path() / L"MetasequoiaImeSettings.exe";
        const HINSTANCE result =
            ShellExecuteW(nullptr, L"open", exe.c_str(), argument.c_str(), exe.parent_path().c_str(), SW_SHOWNORMAL);
        return reinterpret_cast<INT_PTR>(result) > 32;
    }
    const HINSTANCE result = ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(result) > 32;
}

// -------------------------------------------------------------------------------------------------
// 气泡窗口（自带 UI 线程与消息循环，任意线程可 Show / Hide）。
// -------------------------------------------------------------------------------------------------
constexpr UINT kMsgShow = WM_APP + 1;
constexpr UINT kMsgHide = WM_APP + 2;
constexpr UINT_PTR kFadeTimerId = 1;
constexpr UINT_PTR kDwellTimerId = 2;
constexpr UINT kFadeStepMs = 16;
constexpr UINT kFadeDurationMs = 150;
constexpr UINT kHoverHoldMs = 2000;

class BubbleWindow
{
  public:
    static BubbleWindow &Instance()
    {
        static BubbleWindow instance;
        return instance;
    }

    void Show(Anchor anchor, const Content &content)
    {
        EnsureThread();
        {
            std::lock_guard<std::mutex> lock(desiredMutex_);
            desiredAnchor_ = anchor;
            desired_ = content;
            hasDesired_ = true;
        }
        if (HWND hwnd = postHwnd_.load(std::memory_order_acquire))
        {
            PostMessageW(hwnd, kMsgShow, 0, 0);
        }
    }

    void Hide()
    {
        if (HWND hwnd = postHwnd_.load(std::memory_order_acquire))
        {
            PostMessageW(hwnd, kMsgHide, 0, 0);
        }
    }

  private:
    void EnsureThread()
    {
        std::lock_guard<std::mutex> lock(threadMutex_);
        if (started_)
        {
            return;
        }
        started_ = true;
        thread_ = std::thread([this] { ThreadMain(); });
        thread_.detach();
    }

    void ThreadMain()
    {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        WNDCLASSW wc{};
        wc.lpfnWndProc = &BubbleWindow::WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"MetasequoiaImeToolbarBubble";
        wc.style = CS_HREDRAW | CS_VREDRAW;
        RegisterClassW(&wc);
        hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE, wc.lpszClassName,
                                L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, wc.hInstance, this);
        if (!hwnd_)
        {
            CoUninitialize();
            return;
        }
        SetLayeredWindowAttributes(hwnd_, 0, 0, LWA_ALPHA);
        MARGINS margins{-1, -1, -1, -1};
        DwmExtendFrameIntoClientArea(hwnd_, &margins);
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory_.GetAddressOf());
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown **>(dwrite_.GetAddressOf()));
        postHwnd_.store(hwnd_, std::memory_order_release);
        // 线程启动前就请求过的显示，补上。
        {
            std::lock_guard<std::mutex> lock(desiredMutex_);
            if (hasDesired_)
            {
                PostMessageW(hwnd_, kMsgShow, 0, 0);
            }
        }
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        CoUninitialize();
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == WM_NCCREATE)
        {
            auto *create = reinterpret_cast<CREATESTRUCTW *>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto *self = reinterpret_cast<BubbleWindow *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self)
        {
            return self->HandleMessage(hwnd, message, wParam, lParam);
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        switch (message)
        {
        case kMsgShow:
            OnShow();
            return 0;
        case kMsgHide:
            StartFadeOut();
            return 0;
        case WM_MOUSEMOVE:
            if (!hovered_)
            {
                hovered_ = true;
                TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&track);
                KillTimer(hwnd, kDwellTimerId);
            }
            UpdateCursor(lParam);
            return 0;
        case WM_MOUSELEAVE:
            hovered_ = false;
            if (visible_ && !fadingOut_)
            {
                SetTimer(hwnd, kDwellTimerId, kHoverHoldMs, nullptr);
            }
            return 0;
        case WM_SETCURSOR:
            return TRUE;
        case WM_LBUTTONUP:
            OnClick(lParam);
            return 0;
        case WM_TIMER:
            if (wParam == kFadeTimerId)
            {
                TickFade();
                return 0;
            }
            if (wParam == kDwellTimerId)
            {
                KillTimer(hwnd, kDwellTimerId);
                StartFadeOut();
                return 0;
            }
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            Draw();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_DESTROY:
            postHwnd_.store(nullptr, std::memory_order_release);
            return 0;
        default:
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }
    }

    void OnShow()
    {
        Content content;
        Anchor anchor;
        {
            std::lock_guard<std::mutex> lock(desiredMutex_);
            content = desired_;
            anchor = desiredAnchor_;
            hasDesired_ = false;
        }
        content_ = content;
        linkText_ = LinkDisplayText(dwrite_.Get(), content_, kBubbleMaxWidthDip - 2.0f * kBubblePaddingDip);

        std::optional<RECT> anchorRect;
        if (AnchorProvider provider = CurrentProvider())
        {
            anchorRect = provider(anchor);
        }
        const bool anchorValid = anchorRect.has_value();
        const RECT anchorPx = anchorValid ? *anchorRect : RECT{};
        HMONITOR monitor = anchorValid ? MonitorFromRect(&anchorPx, MONITOR_DEFAULTTONEAREST)
                                       : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO info{sizeof(info)};
        GetMonitorInfoW(monitor, &info);
        UINT dpiX = 96, dpiY = 96;
        GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
        scale_ = dpiX > 0 ? static_cast<float>(dpiX) / 96.0f : 1.0f;

        colors_ = ColorsFromSkin(ResolveConfiguredToolbarSkin());

        const float innerMax = kBubbleMaxWidthDip - 2.0f * kBubblePaddingDip;
        const float lineHeight = kBodyFontDip * kLineHeightFactor;
        ComPtr<IDWriteTextLayout> body =
            BuildBodyLayout(dwrite_.Get(), content_.text, innerMax, lineHeight * kMaxBodyLines);
        ComPtr<IDWriteTextLayout> link = BuildLinkLayout(dwrite_.Get(), linkText_, innerMax);
        float bodyW = LayoutWidth(body.Get());
        float bodyH = 0.0f;
        if (body)
        {
            DWRITE_TEXT_METRICS metrics{};
            body->GetMetrics(&metrics);
            bodyH = std::min(metrics.height, lineHeight * kMaxBodyLines);
        }
        const float linkW = LayoutWidth(link.Get());
        const float linkH = linkText_.empty() ? 0.0f : (kTextLinkGapDip + lineHeight);
        const float contentW = std::min(innerMax, std::max(bodyW, linkW));
        const float contentH = bodyH + linkH;

        layout_ = ComputeBubbleLayout(anchorPx, anchorValid, info.rcWork, scale_, contentW, contentH);
        const int widthPx = std::max(1, static_cast<int>(std::lround(layout_.width * scale_)));
        const int heightPx = std::max(1, static_cast<int>(std::lround(layout_.height * scale_)));
        SetWindowPos(hwnd_, HWND_TOPMOST, layout_.screenLeftPx, layout_.screenTopPx, widthPx, heightPx, SWP_NOACTIVATE);
        EnsureRenderTarget(widthPx, heightPx);
        if (renderTarget_)
        {
            renderTarget_->Resize(D2D1::SizeU(static_cast<UINT>(widthPx), static_cast<UINT>(heightPx)));
            renderTarget_->SetDpi(static_cast<float>(dpiX), static_cast<float>(dpiY));
        }
        visible_ = true;
        fadingOut_ = false;
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        InvalidateRect(hwnd_, nullptr, FALSE);
        StartFadeIn();
        // 自动消失计时：悬停时暂停（见 WM_MOUSEMOVE / WM_MOUSELEAVE）。
        if (!hovered_)
        {
            SetTimer(hwnd_, kDwellTimerId, static_cast<UINT>(std::max(1, content_.duration_ms)), nullptr);
        }
    }

    bool AnimationsOn() const
    {
        BOOL enabled = TRUE;
        SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0);
        return enabled != FALSE;
    }

    void StartFadeIn()
    {
        if (!AnimationsOn())
        {
            alpha_ = 255;
            fadingOut_ = false;
            SetLayeredWindowAttributes(hwnd_, 0, 255, LWA_ALPHA);
            return;
        }
        fadingOut_ = false;
        SetTimer(hwnd_, kFadeTimerId, kFadeStepMs, nullptr);
    }

    void StartFadeOut()
    {
        if (!visible_)
        {
            return;
        }
        KillTimer(hwnd_, kDwellTimerId);
        if (!AnimationsOn())
        {
            Dismiss();
            return;
        }
        fadingOut_ = true;
        SetTimer(hwnd_, kFadeTimerId, kFadeStepMs, nullptr);
    }

    void TickFade()
    {
        const int step = 255 * static_cast<int>(kFadeStepMs) / static_cast<int>(kFadeDurationMs);
        if (fadingOut_)
        {
            alpha_ = std::max(0, alpha_ - step);
            SetLayeredWindowAttributes(hwnd_, 0, static_cast<BYTE>(alpha_), LWA_ALPHA);
            if (alpha_ <= 0)
            {
                KillTimer(hwnd_, kFadeTimerId);
                Dismiss();
            }
            return;
        }
        alpha_ = std::min(255, alpha_ + step);
        SetLayeredWindowAttributes(hwnd_, 0, static_cast<BYTE>(alpha_), LWA_ALPHA);
        if (alpha_ >= 255)
        {
            KillTimer(hwnd_, kFadeTimerId);
        }
    }

    void Dismiss()
    {
        visible_ = false;
        fadingOut_ = false;
        alpha_ = 0;
        ShowWindow(hwnd_, SW_HIDE);
    }

    void OnClick(LPARAM lParam)
    {
        if (!visible_ || linkRectPx_.right <= linkRectPx_.left)
        {
            return;
        }
        const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (pt.x < linkRectPx_.left || pt.x > linkRectPx_.right || pt.y < linkRectPx_.top || pt.y > linkRectPx_.bottom)
        {
            return;
        }
        if (OpenLinkTarget(content_.link_target))
        {
            Dismiss();
            return;
        }
        // 打开失败（文件已被删）：正文换成提示再留 3 秒。
        content_.text = L"文件不存在：" + content_.link_target;
        content_.link_text.clear();
        content_.link_target.clear();
        linkText_.clear();
        content_.duration_ms = 3000;
        {
            std::lock_guard<std::mutex> lock(desiredMutex_);
            desired_ = content_;
            hasDesired_ = true;
        }
        PostMessageW(hwnd_, kMsgShow, 0, 0);
    }

    void UpdateCursor(LPARAM lParam)
    {
        const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const bool overLink = linkRectPx_.right > linkRectPx_.left && pt.x >= linkRectPx_.left &&
                              pt.x <= linkRectPx_.right && pt.y >= linkRectPx_.top && pt.y <= linkRectPx_.bottom;
        SetCursor(LoadCursorW(nullptr, overLink ? IDC_HAND : IDC_ARROW));
    }

    bool EnsureRenderTarget(int widthPx, int heightPx)
    {
        if (!factory_)
        {
            return false;
        }
        if (!renderTarget_)
        {
            const HRESULT hr = factory_->CreateHwndRenderTarget(
                D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                             D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_PREMULTIPLIED)),
                D2D1::HwndRenderTargetProperties(hwnd_, D2D1::SizeU(static_cast<UINT>(std::max(1, widthPx)),
                                                                    static_cast<UINT>(std::max(1, heightPx)))),
                renderTarget_.GetAddressOf());
            if (FAILED(hr))
            {
                return false;
            }
        }
        return true;
    }

    void Draw()
    {
        if (!renderTarget_)
        {
            return;
        }
        renderTarget_->BeginDraw();
        renderTarget_->Clear(D2D1::ColorF(0, 0.0f));
        linkRectPx_ = RECT{};
        const D2D1_RECT_F linkDip = ToolbarBubble::Draw(renderTarget_.Get(), dwrite_.Get(), colors_, content_, layout_);
        if (linkDip.right > linkDip.left)
        {
            linkRectPx_ = {static_cast<LONG>(std::floor(linkDip.left * scale_)),
                           static_cast<LONG>(std::floor(linkDip.top * scale_)),
                           static_cast<LONG>(std::ceil(linkDip.right * scale_)),
                           static_cast<LONG>(std::ceil(linkDip.bottom * scale_))};
        }
        if (renderTarget_->EndDraw() == D2DERR_RECREATE_TARGET)
        {
            renderTarget_.Reset();
        }
    }

    std::mutex threadMutex_;
    std::thread thread_;
    bool started_ = false;

    std::atomic<HWND> postHwnd_{nullptr};
    HWND hwnd_ = nullptr;
    ComPtr<ID2D1Factory> factory_;
    ComPtr<IDWriteFactory> dwrite_;
    ComPtr<ID2D1HwndRenderTarget> renderTarget_;

    std::mutex desiredMutex_;
    Content desired_;
    Anchor desiredAnchor_ = Anchor::MinutesButton;
    bool hasDesired_ = false;

    Content content_;
    std::wstring linkText_;
    Colors colors_{};
    Layout layout_{};
    RECT linkRectPx_{};
    float scale_ = 1.0f;
    int alpha_ = 0;
    bool visible_ = false;
    bool fadingOut_ = false;
    bool hovered_ = false;
};
} // namespace

void SetAnchorProvider(AnchorProvider provider)
{
    std::lock_guard<std::mutex> lock(g_providerMutex);
    g_provider = std::move(provider);
}

void Show(Anchor anchor, const Content &content)
{
    BubbleWindow::Instance().Show(anchor, content);
}

void Hide()
{
    BubbleWindow::Instance().Hide();
}

std::wstring ElideMiddle(const std::wstring &text, size_t maxChars)
{
    if (maxChars < 5 || text.size() <= maxChars)
    {
        return text;
    }
    // 中间用「…」替换。前面留约三分之一（盘符和开头的目录），后面留约三分之二：路径最要紧的是末尾的
    // 文件名（如「会议纪要_20261127_1403_总结.txt」），尽量让它完整露出来。
    const size_t keep = maxChars - 1; // 省略号占一个位置
    const size_t front = std::max<size_t>(3, keep / 3);
    const size_t back = keep - front;
    return text.substr(0, front) + L"…" + text.substr(text.size() - back);
}

Layout ComputeBubbleLayout(const RECT &anchorRect, bool anchorValid, const RECT &workArea, float scale,
                           float contentWidthDip, float contentHeightDip)
{
    Layout out;
    if (scale <= 0.0f)
    {
        scale = 1.0f;
    }
    const float bodyW = std::max(1.0f, contentWidthDip) + 2.0f * kBubblePaddingDip;
    const float bodyH = std::max(1.0f, contentHeightDip) + 2.0f * kBubblePaddingDip;

    const float workLeftDip = workArea.left / scale;
    const float workTopDip = workArea.top / scale;
    const float workRightDip = workArea.right / scale;
    const float workBottomDip = workArea.bottom / scale;

    if (!anchorValid)
    {
        // 退回主显示器工作区右下角，内缩 16 DIP，不画尖角。
        out.width = bodyW;
        out.height = bodyH;
        out.body = D2D1::RectF(0.0f, 0.0f, bodyW, bodyH);
        out.hasTail = false;
        const float leftDip = workRightDip - kBubbleEdgeGapDip - bodyW;
        const float topDip = workBottomDip - kBubbleEdgeGapDip - bodyH;
        out.screenLeftPx = static_cast<int>(std::lround(leftDip * scale));
        out.screenTopPx = static_cast<int>(std::lround(topDip * scale));
        return out;
    }

    out.hasTail = true;
    out.tailHalfWidth = kBubbleTailHalfWidthDip;
    out.tailHeight = kBubbleTailHeightDip;
    out.width = bodyW;
    out.height = bodyH + kBubbleTailHeightDip;

    // 锚点（DIP）。
    const float anchorLeftDip = anchorRect.left / scale;
    const float anchorRightDip = anchorRect.right / scale;
    const float anchorTopDip = anchorRect.top / scale;
    const float anchorBottomDip = anchorRect.bottom / scale;
    const float anchorCenterXDip = (anchorLeftDip + anchorRightDip) * 0.5f;
    const float anchorCenterYDip = (anchorTopDip + anchorBottomDip) * 0.5f;
    const float workCenterYDip = (workTopDip + workBottomDip) * 0.5f;

    // 工具栏在屏幕下半部 → 气泡在上方、尖角朝下；上半部 → 反过来。
    const bool below = anchorCenterYDip < workCenterYDip;
    out.tailDown = !below;

    // 气泡水平居中对准锚点，再夹到工作区内（留 16 DIP 边）。
    float leftDip = anchorCenterXDip - bodyW * 0.5f;
    const float minLeft = workLeftDip + kBubbleEdgeGapDip;
    const float maxLeft = workRightDip - kBubbleEdgeGapDip - bodyW;
    if (maxLeft >= minLeft)
    {
        leftDip = std::clamp(leftDip, minLeft, maxLeft);
    }
    else
    {
        leftDip = minLeft;
    }

    float topDip;
    if (below)
    {
        // 气泡在锚点下方，尖角在主体上沿朝上。
        out.body = D2D1::RectF(0.0f, kBubbleTailHeightDip, bodyW, kBubbleTailHeightDip + bodyH);
        topDip = anchorBottomDip + 2.0f;
    }
    else
    {
        out.body = D2D1::RectF(0.0f, 0.0f, bodyW, bodyH);
        topDip = anchorTopDip - 2.0f - out.height;
    }
    // 夹到工作区上下。
    topDip = std::clamp(topDip, workTopDip + kBubbleEdgeGapDip,
                        std::max(workTopDip + kBubbleEdgeGapDip, workBottomDip - kBubbleEdgeGapDip - out.height));

    // 尖角对准锚点中心，但限制在主体内（留圆角）。
    const float tailLocal = anchorCenterXDip - leftDip;
    out.tailCenterX = std::clamp(tailLocal, kBubbleRadiusDip + kBubbleTailHalfWidthDip,
                                 bodyW - kBubbleRadiusDip - kBubbleTailHalfWidthDip);

    out.screenLeftPx = static_cast<int>(std::lround(leftDip * scale));
    out.screenTopPx = static_cast<int>(std::lround(topDip * scale));
    return out;
}

Colors ColorsFromSkin(const FloatingToolbarSkin &skin)
{
    Colors colors;
    colors.fill = skin.fill;
    colors.fill.a = 1.0f; // 气泡不透系统材质，用不透明底色。
    colors.border = skin.border;
    colors.text = skin.glyph;
    // 链接用点亮底色；与底色对比不足 3:1 时改用正文色加下划线。
    colors.link = ToolbarContrastRatio(skin.active, colors.fill) >= 3.0f ? skin.active : skin.glyph;
    return colors;
}

D2D1_RECT_F Draw(ID2D1RenderTarget *target, IDWriteFactory *dwrite, const Colors &colors, const Content &content,
                 const Layout &layout)
{
    D2D1_RECT_F linkRect = {};
    if (!target)
    {
        return linkRect;
    }
    ComPtr<ID2D1SolidColorBrush> fill;
    ComPtr<ID2D1SolidColorBrush> border;
    ComPtr<ID2D1SolidColorBrush> text;
    ComPtr<ID2D1SolidColorBrush> link;
    target->CreateSolidColorBrush(colors.fill, fill.GetAddressOf());
    target->CreateSolidColorBrush(colors.border, border.GetAddressOf());
    target->CreateSolidColorBrush(colors.text, text.GetAddressOf());
    target->CreateSolidColorBrush(colors.link, link.GetAddressOf());
    if (!fill || !border || !text)
    {
        return linkRect;
    }

    // 尖角：填充三角形并描两条斜边。
    if (layout.hasTail)
    {
        ComPtr<ID2D1Factory> factory;
        target->GetFactory(factory.GetAddressOf());
        ComPtr<ID2D1PathGeometry> tail;
        if (factory && SUCCEEDED(factory->CreatePathGeometry(tail.GetAddressOf())))
        {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(tail->Open(sink.GetAddressOf())))
            {
                const float cx = layout.tailCenterX;
                const float half = layout.tailHalfWidth;
                if (layout.tailDown)
                {
                    const float baseY = layout.body.bottom;
                    sink->BeginFigure(D2D1::Point2F(cx - half, baseY), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(cx, baseY + layout.tailHeight));
                    sink->AddLine(D2D1::Point2F(cx + half, baseY));
                }
                else
                {
                    const float baseY = layout.body.top;
                    sink->BeginFigure(D2D1::Point2F(cx - half, baseY), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(cx, baseY - layout.tailHeight));
                    sink->AddLine(D2D1::Point2F(cx + half, baseY));
                }
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                target->FillGeometry(tail.Get(), fill.Get());
                target->DrawGeometry(tail.Get(), border.Get(), 1.0f);
            }
        }
    }

    const auto rounded = D2D1::RoundedRect(layout.body, kBubbleRadiusDip, kBubbleRadiusDip);
    target->FillRoundedRectangle(rounded, fill.Get());
    target->DrawRoundedRectangle(rounded, border.Get(), 1.0f);

    const float innerLeft = layout.body.left + kBubblePaddingDip;
    const float innerTop = layout.body.top + kBubblePaddingDip;
    const float innerWidth = (layout.body.right - layout.body.left) - 2.0f * kBubblePaddingDip;
    const float lineHeight = kBodyFontDip * kLineHeightFactor;

    float textBottom = innerTop;
    if (!content.text.empty())
    {
        ComPtr<IDWriteTextLayout> body = BuildBodyLayout(dwrite, content.text, innerWidth, lineHeight * kMaxBodyLines);
        if (body)
        {
            target->DrawTextLayout(D2D1::Point2F(innerLeft, innerTop), body.Get(), text.Get(),
                                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
            DWRITE_TEXT_METRICS metrics{};
            body->GetMetrics(&metrics);
            textBottom = innerTop + std::min(metrics.height, lineHeight * kMaxBodyLines);
        }
    }

    const std::wstring linkText = LinkDisplayText(dwrite, content, innerWidth);
    if (!linkText.empty() && link)
    {
        const float linkTop = textBottom + (content.text.empty() ? 0.0f : kTextLinkGapDip);
        ComPtr<IDWriteTextLayout> linkLayout = BuildLinkLayout(dwrite, linkText, innerWidth);
        if (linkLayout)
        {
            DWRITE_TEXT_RANGE range{0, static_cast<UINT32>(linkText.size())};
            linkLayout->SetUnderline(TRUE, range);
            target->DrawTextLayout(D2D1::Point2F(innerLeft, linkTop), linkLayout.Get(), link.Get(),
                                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
            const float linkW = std::min(innerWidth, LayoutWidth(linkLayout.Get()));
            linkRect = D2D1::RectF(innerLeft, linkTop, innerLeft + linkW, linkTop + lineHeight);
        }
    }
    return linkRect;
}
} // namespace ToolbarBubble
