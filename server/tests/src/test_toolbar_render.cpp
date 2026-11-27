// 气泡的纯布局 / 省略逻辑测试，以及工具栏四种状态 + 气泡的离屏自检渲染。
// 设了环境变量 MSIME_TOOLBAR_SHOT_DIR 时把各随包皮肤 × 深浅画成 PNG 存进去供人工过目；
// 没设时照样离屏画一遍（不落盘），保证绘制路径不出错。
#include "tests/includes/test_framework.h"

#include "skin/candidate_skin_catalog.h"
#include "window/candidate_skin_palette.h"
#include "window/floating_toolbar_bar_scene.h"
#include "window/floating_toolbar_skin.h"
#include "window/toolbar_bubble.h"

#include "msimeui/Controls.h"
#include "msimeui/DeviceResources.h"
#include "msimeui/Layout.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <d2d1_1.h>
#include <dwrite.h>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>
#include <wincodec.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;
using msimeui::RectF;
using msimeui::SizeF;

#ifndef MSIME_REPO_SKINS_DIR
#define MSIME_REPO_SKINS_DIR "."
#endif

namespace
{
std::filesystem::path SkinsRoot()
{
    return std::filesystem::path(MSIME_REPO_SKINS_DIR);
}

// ---- 气泡纯布局测试 ------------------------------------------------------------------------------
RECT MakeRect(LONG l, LONG t, LONG r, LONG b)
{
    return RECT{l, t, r, b};
}
} // namespace

TEST_CASE(bubble_elide_middle_keeps_ends)
{
    REQUIRE_EQ(ToolbarBubble::ElideMiddle(L"short", 48), std::wstring(L"short"));
    const std::wstring path = L"C:\\Users\\SomeLongUserName\\Documents\\MeetingMinutes\\2026-11-27-会议纪要.txt";
    const std::wstring elided = ToolbarBubble::ElideMiddle(path, 20);
    REQUIRE(elided.size() <= 20);
    REQUIRE(elided.find(L"\u2026") != std::wstring::npos);
    REQUIRE_EQ(elided.substr(0, 3), std::wstring(L"C:\\"));
    REQUIRE_EQ(elided.substr(elided.size() - 4), std::wstring(L".txt"));
    // 后面留得比前面多：一条真实的输出路径省略到 48 个字符后，文件名是完整的。
    const std::wstring output = L"C:\\Users\\Windows 10\\Documents\\水杉会议纪要\\会议纪要_20261127_1403_总结.txt";
    const std::wstring shown = ToolbarBubble::ElideMiddle(output, 48);
    REQUIRE(shown.size() <= 48);
    REQUIRE(shown.find(L"\\会议纪要_20261127_1403_总结.txt") != std::wstring::npos);
}

TEST_CASE(bubble_layout_above_when_anchor_in_lower_half)
{
    // 工作区 1920x1080，锚点（按钮）在下半部 → 气泡在上方、尖角朝下。
    const RECT work = MakeRect(0, 0, 1920, 1080);
    const RECT anchor = MakeRect(1700, 1000, 1740, 1030);
    const ToolbarBubble::Layout layout = ToolbarBubble::ComputeBubbleLayout(anchor, true, work, 1.0f, 200.0f, 40.0f);
    REQUIRE(layout.hasTail);
    REQUIRE(layout.tailDown);
    // 主体在尖角之上。
    REQUIRE(layout.body.top == 0.0f);
    // 不越出工作区右边（留 16 边距）。
    REQUIRE(layout.screenLeftPx + static_cast<int>(layout.width) <= 1920 - 15);
    REQUIRE(layout.screenTopPx >= 0);
}

TEST_CASE(bubble_layout_below_when_anchor_in_upper_half)
{
    const RECT work = MakeRect(0, 0, 1920, 1080);
    const RECT anchor = MakeRect(60, 40, 100, 70);
    const ToolbarBubble::Layout layout = ToolbarBubble::ComputeBubbleLayout(anchor, true, work, 1.0f, 200.0f, 40.0f);
    REQUIRE(layout.hasTail);
    REQUIRE(!layout.tailDown);
    // 尖角在主体上沿，主体在尖角下面。
    REQUIRE(layout.body.top > 0.0f);
    // 夹到左边不小于 16。
    REQUIRE(layout.screenLeftPx >= 16 - 1);
}

TEST_CASE(bubble_layout_falls_back_to_bottom_right_without_anchor)
{
    const RECT work = MakeRect(100, 50, 1920, 1080);
    const ToolbarBubble::Layout layout = ToolbarBubble::ComputeBubbleLayout(RECT{}, false, work, 1.0f, 200.0f, 40.0f);
    REQUIRE(!layout.hasTail);
    // 右下角内缩 16。
    REQUIRE(layout.screenLeftPx + static_cast<int>(layout.width) <= 1920 - 15);
    REQUIRE(layout.screenTopPx + static_cast<int>(layout.height) <= 1080 - 15);
    REQUIRE(layout.screenLeftPx > 100);
}

// ---- 离屏渲染自检 --------------------------------------------------------------------------------
namespace
{
class HiddenWindow
{
  public:
    HiddenWindow()
    {
        comInitialized_ = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
        hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"STATIC", L"toolbar render test", WS_POPUP, 0, 0, 64, 64,
                               nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    }
    ~HiddenWindow()
    {
        if (hwnd)
            DestroyWindow(hwnd);
        if (comInitialized_)
            CoUninitialize();
    }
    HWND hwnd = nullptr;

  private:
    bool comInitialized_ = false;
};

struct Pixels
{
    UINT width = 0, height = 0;
    std::vector<uint8_t> bgra;
};

std::filesystem::path ShotDir()
{
    wchar_t buffer[1024] = {};
    const DWORD n = GetEnvironmentVariableW(L"MSIME_TOOLBAR_SHOT_DIR", buffer, static_cast<DWORD>(std::size(buffer)));
    if (n == 0 || n >= std::size(buffer))
        return {};
    return std::filesystem::path(buffer);
}

void SavePng(const Pixels &px, const std::wstring &name)
{
    const std::filesystem::path dir = ShotDir();
    if (dir.empty())
        return;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.GetAddressOf()))))
        return;
    ComPtr<IWICStream> stream;
    factory->CreateStream(stream.GetAddressOf());
    if (FAILED(stream->InitializeFromFilename((dir / name).c_str(), GENERIC_WRITE)))
        return;
    ComPtr<IWICBitmapEncoder> encoder;
    factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf());
    encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    ComPtr<IWICBitmapFrameEncode> frame;
    encoder->CreateNewFrame(frame.GetAddressOf(), nullptr);
    frame->Initialize(nullptr);
    frame->SetSize(px.width, px.height);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&fmt);
    std::vector<uint8_t> copy = px.bgra;
    frame->WritePixels(px.height, px.width * 4, static_cast<UINT>(copy.size()), copy.data());
    frame->Commit();
    encoder->Commit();
    std::printf("  wrote %ls\n", (dir / name).c_str());
}

// 条形工具栏的根视觉：拖动条 + 分隔线 + 一行按钮（含点亮态）。与 presenter 的条形装配一致（简化版）。
std::shared_ptr<msimeui::Visual> BuildToolbar(const FloatingToolbarSkin &skin, int variant, float scale)
{
    const float barHeight = 35.0f * scale;
    const float iconSize = 26.0f * scale;
    const float gap = 5.0f * scale;
    const bool minutesLit = variant == 1 || variant == 3;
    const bool minutesBreathing = variant == 3;
    const bool voiceLit = variant == 2;

    std::vector<ToolbarButtonSpec> specs;
    specs.push_back(GlyphSpec("status", "cn", kIconCn, [] {}));
    specs.push_back(GlyphSpec("punctuation", "cn", kIconPuncCn, [] {}));
    {
        ToolbarButtonSpec s = TextSpec("minutes", "idle", L"纪", false, [] {});
        s.lit = minutesLit;
        s.breathing = minutesBreathing;
        specs.push_back(std::move(s));
    }
    {
        ToolbarButtonSpec s = GlyphSpec("voice", "idle", kIconMic, [] {});
        s.lit = voiceLit;
        specs.push_back(std::move(s));
    }
    specs.push_back(GlyphSpec("screen_keyboard", "", kIconKeyboard, [] {}));
    specs.push_back(GlyphSpec("settings", "", kIconSettings, [] {}));

    auto row = std::make_shared<msimeui::HorizontalStackPanel>(gap);
    row->SetVerticalContentAlignment(msimeui::VerticalAlignment::Center);
    row->SetPadding({0.0f, 0.0f, 4.0f * scale, 0.0f});
    row->SetHeight(barHeight);
    auto leading = std::make_shared<msimeui::HorizontalStackPanel>(2.0f * scale);
    leading->SetVerticalContentAlignment(msimeui::VerticalAlignment::Center);
    leading->AddChild(
        std::make_shared<ToolbarDragHandle>(18.0f * scale, barHeight, 2.5f * scale, 14.0f * scale, skin.handle));
    leading->AddChild(std::make_shared<ToolbarDivider>(1.2f * scale, barHeight, skin.divider));
    auto icons = std::make_shared<msimeui::HorizontalStackPanel>(gap);
    icons->SetVerticalContentAlignment(msimeui::VerticalAlignment::Center);
    for (ToolbarButtonSpec &spec : specs)
    {
        auto button = MakeToolbarButton(spec, iconSize, iconSize);
        button->SetColors(skin.glyph, skin.hover, skin.iconRadius * scale);
        button->SetActiveColors(skin.active, skin.activeIcon, skin.iconRadius * scale);
        button->SetActive(spec.lit, spec.breathing, false); // 静态渲染：呼吸固定 70%。
        icons->AddChild(button);
    }
    row->AddChild(leading);
    row->AddChild(icons);

    msimeui::Brush brush;
    brush.fill = skin.fill;
    brush.fill.a = 1.0f;
    brush.stroke = skin.border;
    brush.strokeWidth = 1.4f;
    brush.radiusX = skin.radius * scale;
    brush.radiusY = skin.radius * scale;
    auto card = std::make_shared<msimeui::Card>(brush, 0.0f);
    card->AddChild(row);
    auto container = std::make_shared<msimeui::Container>();
    container->SetPadding(6.0f);
    container->SetChild(card);
    auto root = std::make_shared<msimeui::StackPanel>(0.0f);
    root->AddChild(container);
    return root;
}

SizeF LayoutRoot(const std::shared_ptr<msimeui::Visual> &root)
{
    root->InvalidateMeasure();
    const SizeF size = root->MeasureInLayout({2000.0f, 240.0f});
    root->InvalidateArrange();
    root->ArrangeInLayout({0.0f, 0.0f, size.width, size.height});
    return size;
}

void RenderSkin(msimeui::DeviceResources &resources, const std::string &name, const FloatingToolbarSkin &skin,
                bool light)
{
    ID2D1DeviceContext *dc = resources.GetDeviceContext();
    REQUIRE(dc != nullptr);
    const float dpi = 96.0f;
    const char *labels[4] = {"idle", "minutes recording", "voice recording", "minutes processing"};
    std::shared_ptr<msimeui::Visual> roots[4];
    SizeF sizes[4];
    float maxW = 260.0f, totalH = 10.0f;
    for (int v = 0; v < 4; ++v)
    {
        roots[v] = BuildToolbar(skin, v, 1.0f);
        sizes[v] = LayoutRoot(roots[v]);
        maxW = (std::max)(maxW, sizes[v].width + 20.0f);
        totalH += sizes[v].height + 24.0f;
    }
    // 气泡（尖角朝下）。
    ToolbarBubble::Colors bubbleColors = ToolbarBubble::ColorsFromSkin(skin);
    RECT work = {0, 0, 1920, 1080};
    RECT anchor = {40, 1000, 72, 1030};
    // 内容宽度取气泡的上限（真实窗口里长路径就是撑到这个宽度），高度是一行正文 + 一行链接。
    const float bubbleContentW = ToolbarBubble::kBubbleMaxWidthDip - 2.0f * ToolbarBubble::kBubblePaddingDip;
    ToolbarBubble::Layout bubbleLayout =
        ToolbarBubble::ComputeBubbleLayout(anchor, true, work, 1.0f, bubbleContentW, 40.0f);
    const float bubbleH = bubbleLayout.height + 16.0f;
    maxW = (std::max)(maxW, bubbleLayout.width + 20.0f);
    totalH += bubbleH;

    const UINT widthPx = static_cast<UINT>(std::ceil(maxW));
    const UINT heightPx = static_cast<UINT>(std::ceil(totalH));
    const auto format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    ComPtr<ID2D1Bitmap1> target;
    REQUIRE(SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(widthPx, heightPx), nullptr, 0,
                                       D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, format, dpi, dpi),
                                       target.GetAddressOf())));
    ComPtr<ID2D1Image> previous;
    dc->GetTarget(previous.GetAddressOf());
    dc->SetTarget(target.Get());
    dc->SetDpi(dpi, dpi);
    resources.BeginFrame();
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->Clear(light ? D2D1::ColorF(0xF3F3F3) : D2D1::ColorF(0x1B1B1F));
    float y = 6.0f;
    for (int v = 0; v < 4; ++v)
    {
        ComPtr<IDWriteTextFormat> caption;
        resources.GetDWriteFactory()->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                       DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11.0f, L"",
                                                       caption.GetAddressOf());
        ComPtr<ID2D1SolidColorBrush> capBrush;
        dc->CreateSolidColorBrush(light ? D2D1::ColorF(0x404040) : D2D1::ColorF(0xC8C8C8), capBrush.GetAddressOf());
        if (caption)
        {
            std::wstring text(labels[v], labels[v] + strlen(labels[v]));
            dc->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), caption.Get(),
                          D2D1::RectF(10.0f, y, maxW, y + 14.0f), capBrush.Get());
        }
        y += 16.0f;
        dc->SetTransform(D2D1::Matrix3x2F::Translation(10.0f, y));
        roots[v]->Render(resources);
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        y += sizes[v].height + 8.0f;
    }
    // 气泡：把布局平移到画布上这个位置绘制。
    ToolbarBubble::Content content;
    content.text = L"AI 总结已保存到：";
    // 一条真实长度的输出路径：比气泡宽，必须中间省略而不是在右边被裁掉，文件名要完整露出来。
    content.link_text = L"C:\\Users\\Windows 10\\Documents\\水杉会议纪要\\会议纪要_20261127_1403_总结.txt";
    content.link_target = content.link_text;
    dc->SetTransform(D2D1::Matrix3x2F::Translation(10.0f, y + 4.0f));
    ToolbarBubble::Draw(dc, resources.GetDWriteFactory(), bubbleColors, content, bubbleLayout);
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    REQUIRE(SUCCEEDED(dc->EndDraw()));

    // 读回并存 PNG。
    if (!ShotDir().empty())
    {
        ComPtr<ID2D1Bitmap1> readback;
        const auto rbformat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        if (SUCCEEDED(
                dc->CreateBitmap(D2D1::SizeU(widthPx, heightPx), nullptr, 0,
                                 D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                                         rbformat, dpi, dpi),
                                 readback.GetAddressOf())) &&
            SUCCEEDED(readback->CopyFromBitmap(nullptr, target.Get(), nullptr)))
        {
            D2D1_MAPPED_RECT mapped{};
            if (SUCCEEDED(readback->Map(D2D1_MAP_OPTIONS_READ, &mapped)))
            {
                Pixels px{widthPx, heightPx, std::vector<uint8_t>(static_cast<size_t>(widthPx) * heightPx * 4)};
                for (UINT r = 0; r < heightPx; ++r)
                    std::copy_n(mapped.bits + static_cast<size_t>(r) * mapped.pitch, widthPx * 4,
                                px.bgra.begin() + static_cast<size_t>(r) * widthPx * 4);
                readback->Unmap();
                std::wstring wname(name.begin(), name.end());
                SavePng(px, wname + (light ? L"-light.png" : L"-dark.png"));
            }
        }
    }
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->SetTarget(previous.Get());
}

std::optional<FloatingToolbarSkin> ResolveAny(const std::string &id, bool light)
{
    if (CandidateSkinCatalog::HasFactoryLook(id))
    {
        return ResolveFloatingToolbarSkin(id, light);
    }
    std::string error;
    std::optional<CandidateSkinCatalog::Package> package = CandidateSkinCatalog::Load(SkinsRoot(), id, &error);
    if (!package)
        return std::nullopt;
    const std::string base = package->base.empty() ? "fluent" : package->base;
    FloatingToolbarSkin skin =
        ResolveFloatingToolbarSkin(CandidateSkinCatalog::ResolveBuiltInLook(SkinsRoot(), base), light);
    ApplyFloatingToolbarSkinOverrides(skin, *package, light);
    FinalizeToolbarActiveColors(skin);
    return skin;
}
} // namespace

TEST_CASE(toolbar_and_bubble_render_for_every_bundled_skin)
{
    std::vector<std::string> ids = {"fluent",       "wechat",           "wechat_scroll", "graphite",
                                    "willow_green", "autumn_osmanthus", "microsoft",     "canvas"};
    for (const char *id : {"acrylic", "acrylic-glassy", "bigfish", "bigfish-national-day", "bigfish-peek", "green_leaf",
                           "mica", "mica-glassy", "qq-blue", "sakura-night", "shoudao-blue", "sogou", "sogou-classic",
                           "wechat_glass", "anime-demo", "niya-demo", "tokisaki"})
        ids.emplace_back(id);

    HiddenWindow window;
    msimeui::DeviceResources resources;
    REQUIRE(resources.EnsureForComposition(window.hwnd));
    for (const std::string &id : ids)
    {
        for (const bool light : {false, true})
        {
            std::optional<FloatingToolbarSkin> skin = ResolveAny(id, light);
            if (!skin)
            {
                std::printf("  skipped (load failed): %s\n", id.c_str());
                continue;
            }
            RenderSkin(resources, id, *skin, light);
        }
    }
}
