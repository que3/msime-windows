// 候选窗第二行（AI 行）的排版与绘制。场景（CandidateSkinScene）是候选窗与设置页皮肤预览共用的那一份，
// 候选窗的 presenter 只负责把候选页快照喂给它、驱动展开动画，所以这里量的、画的就是候选窗里的那一行。
//
// 设了环境变量 MSIME_AIROW_SHOT_DIR 时，把各皮肤、横竖排、深浅色、各 DPI 下的样子离屏画成 PNG 存进去，
// 供人工过目；没设时照样离屏画一遍（不落盘），保证绘制路径本身不出错。
#include "tests/includes/settings_window_harness.h"
#include "tests/includes/test_framework.h"

#include "window/candidate_secondary_row_placement.h"
#include "window/candidate_skin_scene.h"

#include "msimeui/Controls.h"
#include "msimeui/DeviceResources.h"
#include "msimeui/Layout.h"

#include <d2d1_1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
const wchar_t *const kCandidates[] = {L"今天天气", L"今天", L"金田", L"今", L"金", L"进"};
const std::vector<std::wstring> kAiItems = {L"今天天气真好", L"今天天气不错", L"今天天气怎么样"};
const char *const kBuiltInSkins[] = {"fluent",       "wechat",           "wechat_scroll", "graphite",
                                     "willow_green", "autumn_osmanthus", "microsoft"};

struct SceneOptions
{
    std::string skin = "fluent";
    bool horizontal = true;
    bool light = false;
    bool preedit = true;
    bool fitContent = false;
    float fontSize = 16.0f;
    size_t candidates = 6;
    // 第二行排在候选上方（卡片在光标上方时），以及竖排时卡片最多被撑到多宽（0 为不限）。
    bool rowAbove = false;
    float rowCardWidthCap = 0.0f;
};

std::filesystem::path NoSkinsRoot()
{
    // 内置皮肤的外观是编进程序的出厂清单；给一个不存在的目录，数据目录里那一份不参与。
    return std::filesystem::temp_directory_path() / L"msime-airow-test-no-skins";
}

void ApplyScene(CandidateSkinScene &scene, const SceneOptions &options)
{
    CandidateSkinScene::Settings settings;
    settings.skinsRoot = NoSkinsRoot();
    settings.skinId = options.skin;
    settings.light = options.light;
    settings.horizontal = options.horizontal;
    settings.fontSize = options.fontSize;
    settings.preeditFontSize = options.fontSize;
    settings.fontFamily = L"Segoe UI";
    settings.fallbackFontFamilies = {L"Microsoft YaHei"};
    settings.preeditHidden = !options.preedit;
    settings.fitContent = options.fitContent;
    settings.pageSize = static_cast<int>(options.candidates);
    scene.Apply(settings);

    msimeui::TextBlock &preedit = *scene.Preedit();
    if (options.preedit)
    {
        preedit.ClearHeight();
        preedit.SetText(L"jin'tian'tian'qi");
        preedit.SetCaretIndex(16);
    }
    else
    {
        preedit.SetText(L"");
        preedit.ClearCaret();
        preedit.SetHeight(0.0f);
    }
    std::vector<msimeui::CandidateList::Item> items;
    for (size_t i = 0; i < options.candidates && i < std::size(kCandidates); ++i)
    {
        msimeui::CandidateList::Item item;
        item.label = std::to_wstring(i + 1);
        item.text = kCandidates[i];
        items.push_back(std::move(item));
    }
    scene.List()->SetItems(std::move(items));
    scene.List()->SetSelectedIndex(0);
    if (const auto &pager = scene.Pager())
        pager->SetEnabled(false, true);
}

CandidateSkinScene::SecondaryRow Row(const std::vector<std::wstring> &items, bool focused, const wchar_t *hint = L"Tab")
{
    CandidateSkinScene::SecondaryRow row;
    row.badge = L"\U0001F916";
    row.items = items;
    row.hint = hint;
    row.focused = focused;
    return row;
}

// 与候选窗 presenter 的排版一致：按给定的上限量一遍，再按量出来的尺寸排。
msimeui::SizeF Layout(CandidateSkinScene &scene, float maxWidth = 960.0f, float maxHeight = 540.0f)
{
    scene.Root()->InvalidateMeasure();
    const msimeui::SizeF size = scene.Root()->MeasureInLayout({maxWidth, maxHeight});
    scene.Root()->InvalidateArrange();
    scene.Root()->ArrangeInLayout({0.0f, 0.0f, size.width, size.height});
    return size;
}

std::vector<msimeui::RectF> ItemBounds(const msimeui::CandidateList &list)
{
    std::vector<msimeui::RectF> bounds;
    for (size_t i = 0; list.GetItem(i) != nullptr; ++i)
        bounds.push_back(list.GetItemBounds(i));
    return bounds;
}

bool SameRect(const msimeui::RectF &a, const msimeui::RectF &b)
{
    return std::fabs(a.x - b.x) <= 0.01f && std::fabs(a.y - b.y) <= 0.01f && std::fabs(a.width - b.width) <= 0.01f &&
           std::fabs(a.height - b.height) <= 0.01f;
}

bool SameRects(const std::vector<msimeui::RectF> &a, const std::vector<msimeui::RectF> &b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (!SameRect(a[i], b[i]))
            return false;
    return true;
}

// 候选没有挪动：每一项的左上角与高度不变。横排时宽度也不变；竖排的候选每行铺满卡片，卡片被第二行撑宽时
// 它们跟着变宽（只是高亮更长），不会变窄。
bool SamePositions(const std::vector<msimeui::RectF> &now, const std::vector<msimeui::RectF> &before, bool horizontal)
{
    if (now.size() != before.size())
        return false;
    for (size_t i = 0; i < now.size(); ++i)
    {
        if (std::fabs(now[i].x - before[i].x) > 0.01f || std::fabs(now[i].y - before[i].y) > 0.01f ||
            std::fabs(now[i].height - before[i].height) > 0.01f)
            return false;
        if (horizontal ? std::fabs(now[i].width - before[i].width) > 0.01f : now[i].width < before[i].width - 0.01f)
            return false;
    }
    return true;
}

bool Inside(const msimeui::RectF &inner, const msimeui::RectF &outer, float slack = 0.6f)
{
    return inner.x >= outer.x - slack && inner.y >= outer.y - slack &&
           inner.x + inner.width <= outer.x + outer.width + slack &&
           inner.y + inner.height <= outer.y + outer.height + slack;
}

bool Overlap(const msimeui::RectF &a, const msimeui::RectF &b)
{
    return a.x < b.x + b.width - 0.01f && b.x < a.x + a.width - 0.01f && a.y < b.y + b.height - 0.01f &&
           b.y < a.y + a.height - 0.01f;
}

float Bottom(const msimeui::RectF &rect)
{
    return rect.y + rect.height;
}

// ---- 离屏绘制 ----------------------------------------------------------------------------------

class HiddenWindow
{
  public:
    HiddenWindow()
    {
        comInitialized_ = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
        hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"STATIC", L"ai row render test", WS_POPUP, 0, 0, 64, 64,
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
    UINT width = 0;
    UINT height = 0;
    std::vector<uint8_t> bgra;

    const uint8_t *At(UINT x, UINT y) const
    {
        return bgra.data() + (static_cast<size_t>(y) * width + x) * 4;
    }
};

// 一张画布：若干格，每格一块底色，上面画一个候选框，格子上方一行说明文字。
class Canvas
{
  public:
    Canvas(msimeui::DeviceResources &resources, UINT widthPx, UINT heightPx, float dpi)
        : resources_(resources), dc_(resources.GetDeviceContext()), width_(widthPx), height_(heightPx), dpi_(dpi)
    {
        REQUIRE(dc_ != nullptr);
        const auto format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        REQUIRE(SUCCEEDED(dc_->CreateBitmap(D2D1::SizeU(width_, height_), nullptr, 0,
                                            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, format, dpi, dpi),
                                            target_.GetAddressOf())));
        dc_->GetTarget(previous_.GetAddressOf());
        dc_->SetTarget(target_.Get());
        dc_->SetDpi(dpi, dpi);
        dc_->BeginDraw();
        dc_->Clear(D2D1::ColorF(0x808080));
        REQUIRE(SUCCEEDED(dc_->EndDraw()));
    }

    ~Canvas()
    {
        dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        dc_->SetTarget(previous_.Get());
    }

    // 在 (x, y)（DIP）处画一格：先铺 cell 大小的底色，再把场景画在格子里（场景自带四周的阴影留白）。
    void DrawCell(float x, float y, msimeui::SizeF cell, D2D1_COLOR_F background, const std::wstring &caption,
                  bool lightCaption, CandidateSkinScene *scene)
    {
        resources_.BeginFrame();
        dc_->BeginDraw();
        dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        ComPtr<ID2D1SolidColorBrush> brush;
        dc_->CreateSolidColorBrush(background, brush.GetAddressOf());
        dc_->FillRectangle(D2D1::RectF(x, y, x + cell.width, y + cell.height), brush.Get());
        if (!caption.empty())
        {
            ComPtr<IDWriteTextFormat> format;
            resources_.GetDWriteFactory()->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11.0f,
                                                            L"", format.GetAddressOf());
            brush->SetColor(lightCaption ? D2D1::ColorF(0x404040) : D2D1::ColorF(0xC8C8C8));
            if (format)
            {
                dc_->DrawTextW(caption.c_str(), static_cast<UINT32>(caption.size()), format.Get(),
                               D2D1::RectF(x + 6.0f, y + 2.0f, x + cell.width, y + 18.0f), brush.Get());
            }
        }
        if (scene)
        {
            dc_->SetTransform(D2D1::Matrix3x2F::Translation(x, y));
            scene->Root()->Render(resources_);
        }
        REQUIRE(SUCCEEDED(dc_->EndDraw()));
        dc_->SetTransform(D2D1::Matrix3x2F::Identity());
    }

    Pixels Read()
    {
        const auto format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        ComPtr<ID2D1Bitmap1> readback;
        REQUIRE(SUCCEEDED(dc_->CreateBitmap(
            D2D1::SizeU(width_, height_), nullptr, 0,
            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, format, dpi_, dpi_),
            readback.GetAddressOf())));
        REQUIRE(SUCCEEDED(readback->CopyFromBitmap(nullptr, target_.Get(), nullptr)));
        D2D1_MAPPED_RECT mapped{};
        REQUIRE(SUCCEEDED(readback->Map(D2D1_MAP_OPTIONS_READ, &mapped)));
        Pixels pixels{width_, height_, std::vector<uint8_t>(static_cast<size_t>(width_) * height_ * 4)};
        for (UINT row = 0; row < height_; ++row)
        {
            std::copy_n(mapped.bits + static_cast<size_t>(row) * mapped.pitch, width_ * 4,
                        pixels.bgra.begin() + static_cast<size_t>(row) * width_ * 4);
        }
        readback->Unmap();
        return pixels;
    }

  private:
    msimeui::DeviceResources &resources_;
    ID2D1DeviceContext *dc_ = nullptr;
    UINT width_ = 0;
    UINT height_ = 0;
    float dpi_ = 96.0f;
    ComPtr<ID2D1Bitmap1> target_;
    ComPtr<ID2D1Image> previous_;
};

std::filesystem::path ShotDirectory()
{
    wchar_t buffer[1024] = {};
    const DWORD length =
        GetEnvironmentVariableW(L"MSIME_AIROW_SHOT_DIR", buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0 || length >= std::size(buffer))
        return {};
    return std::filesystem::path(buffer);
}

void SavePng(const Pixels &pixels, const std::wstring &name)
{
    const std::filesystem::path directory = ShotDirectory();
    if (directory.empty())
        return;
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    const std::filesystem::path path = directory / name;
    ComPtr<IWICImagingFactory> factory;
    REQUIRE(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(factory.GetAddressOf()))));
    ComPtr<IWICStream> stream;
    REQUIRE(SUCCEEDED(factory->CreateStream(stream.GetAddressOf())));
    REQUIRE(SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)));
    ComPtr<IWICBitmapEncoder> encoder;
    REQUIRE(SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf())));
    REQUIRE(SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)));
    ComPtr<IWICBitmapFrameEncode> frame;
    REQUIRE(SUCCEEDED(encoder->CreateNewFrame(frame.GetAddressOf(), nullptr)));
    REQUIRE(SUCCEEDED(frame->Initialize(nullptr)));
    REQUIRE(SUCCEEDED(frame->SetSize(pixels.width, pixels.height)));
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    REQUIRE(SUCCEEDED(frame->SetPixelFormat(&format)));
    // 画布每一格都铺了不透明的底色，预乘与否没有区别。
    std::vector<uint8_t> copy = pixels.bgra;
    REQUIRE(
        SUCCEEDED(frame->WritePixels(pixels.height, pixels.width * 4, static_cast<UINT>(copy.size()), copy.data())));
    REQUIRE(SUCCEEDED(frame->Commit()));
    REQUIRE(SUCCEEDED(encoder->Commit()));
    std::printf("  wrote %ls\n", path.c_str());
}

D2D1_COLOR_F Backdrop(bool light)
{
    // 候选窗下面通常是应用的编辑区：浅色主题下近白，深色主题下近黑。
    return light ? D2D1::ColorF(0xF3F3F3) : D2D1::ColorF(0x1B1B1F);
}

// 有没有画出东西：格子里与底色不同的像素数。
size_t InkCount(const Pixels &pixels, float dpi, const msimeui::RectF &rectDip, D2D1_COLOR_F background)
{
    const float scale = dpi / 96.0f;
    const auto clampTo = [](float value, UINT limit) {
        return static_cast<UINT>((std::clamp)(value, 0.0f, static_cast<float>(limit)));
    };
    const UINT x0 = clampTo(std::floor(rectDip.x * scale), pixels.width);
    const UINT y0 = clampTo(std::floor(rectDip.y * scale), pixels.height);
    const UINT x1 = clampTo(std::ceil((rectDip.x + rectDip.width) * scale), pixels.width);
    const UINT y1 = clampTo(std::ceil((rectDip.y + rectDip.height) * scale), pixels.height);
    const int b = static_cast<int>(std::lround(background.b * 255.0f));
    const int g = static_cast<int>(std::lround(background.g * 255.0f));
    const int r = static_cast<int>(std::lround(background.r * 255.0f));
    size_t ink = 0;
    for (UINT y = y0; y < y1; ++y)
    {
        for (UINT x = x0; x < x1; ++x)
        {
            const uint8_t *pixel = pixels.At(x, y);
            if (std::abs(pixel[0] - b) + std::abs(pixel[1] - g) + std::abs(pixel[2] - r) > 24)
                ++ink;
        }
    }
    return ink;
}
} // namespace

// 第二行不显示时，场景与没有这一行时一模一样；显示时卡片只变高不变宽，候选一个像素都不挪。
TEST_CASE(candidate_secondary_row_never_moves_the_candidates)
{
    for (const char *skin : kBuiltInSkins)
    {
        for (const bool horizontal : {true, false})
        {
            for (const bool preedit : {true, false})
            {
                CandidateSkinScene scene;
                SceneOptions options;
                options.skin = skin;
                options.horizontal = horizontal;
                options.preedit = preedit;
                ApplyScene(scene, options);
                Layout(scene);
                const msimeui::RectF card = scene.CardVisual()->GetBounds();
                const std::vector<msimeui::RectF> items = ItemBounds(*scene.List());
                REQUIRE(items.size() == 6);

                // 一行到达：卡片左上角不变、高度变大；横排宽度不变，竖排可以被撑宽。候选项的位置
                // （也就是点击区域的左上角）原样。
                scene.SetSecondaryRow(Row(kAiItems, false));
                Layout(scene);
                const msimeui::RectF withRow = scene.CardVisual()->GetBounds();
                REQUIRE(std::fabs(withRow.x - card.x) <= 0.01f);
                REQUIRE(std::fabs(withRow.y - card.y) <= 0.01f);
                if (horizontal)
                    REQUIRE(std::fabs(withRow.width - card.width) <= 0.01f);
                else
                    REQUIRE(withRow.width >= card.width - 0.01f);
                REQUIRE(withRow.height > card.height + 10.0f);
                REQUIRE(SamePositions(ItemBounds(*scene.List()), items, horizontal));
                const std::vector<msimeui::RectF> itemsWithRow = ItemBounds(*scene.List());

                // 这一行整个在卡片里、在最后一个候选的下面，各项互不重叠、都在行内。
                const msimeui::RectF row = scene.SecondaryRowVisual()->GetBounds();
                REQUIRE(Inside(row, withRow));
                float candidatesBottom = 0.0f;
                for (const msimeui::RectF &item : items)
                    candidatesBottom = (std::max)(candidatesBottom, Bottom(item));
                REQUIRE(row.y >= candidatesBottom - 0.01f);
                const std::vector<msimeui::RectF> rowItems = ItemBounds(*scene.SecondaryList());
                REQUIRE(rowItems.size() == kAiItems.size());
                for (size_t i = 0; i < rowItems.size(); ++i)
                {
                    REQUIRE(rowItems[i].width > 1.0f && rowItems[i].height > 1.0f);
                    REQUIRE(Inside(rowItems[i], row));
                    for (size_t k = 0; k < i; ++k)
                        REQUIRE(!Overlap(rowItems[i], rowItems[k]));
                    for (const msimeui::RectF &item : itemsWithRow)
                        REQUIRE(!Overlap(rowItems[i], item));
                }
                if (!horizontal)
                {
                    // 竖排：卡片撑到了最宽一项那么宽，没有哪一项在自己里面折行（都是一行的高度）。
                    for (const msimeui::RectF &rowItem : rowItems)
                        REQUIRE(std::fabs(rowItem.height - rowItems.front().height) <= 0.01f);
                }

                // 焦点换到这一行、再换回来：只是换颜色，谁的位置和大小都不变。
                scene.SetSecondaryRow(Row(kAiItems, true));
                Layout(scene);
                REQUIRE(SameRect(scene.CardVisual()->GetBounds(), withRow));
                REQUIRE(SameRects(ItemBounds(*scene.List()), itemsWithRow));
                REQUIRE(SameRects(ItemBounds(*scene.SecondaryList()), rowItems));
                REQUIRE(scene.SecondaryRowVisual()->IsFocused());
                scene.SetSecondaryRow(Row(kAiItems, false));
                Layout(scene);
                REQUIRE(!scene.SecondaryRowVisual()->IsFocused());
                REQUIRE(SameRect(scene.CardVisual()->GetBounds(), withRow));

                // 行没了：卡片回到原来的大小，不留一行空白。
                scene.SetSecondaryRow({});
                Layout(scene);
                REQUIRE(SameRect(scene.CardVisual()->GetBounds(), card));
                REQUIRE(SameRects(ItemBounds(*scene.List()), items));
                REQUIRE(!scene.HasSecondaryRow());
            }
        }
    }
}

// 展开动画：进度 0 时与没有这一行完全相同，随进度只长高度，候选始终不动；进度不到 1 时还没露出的部分点不到。
TEST_CASE(candidate_secondary_row_reveal_only_grows_the_card_downwards)
{
    for (const bool horizontal : {true, false})
    {
        CandidateSkinScene scene;
        SceneOptions options;
        options.horizontal = horizontal;
        ApplyScene(scene, options);
        Layout(scene);
        const msimeui::RectF card = scene.CardVisual()->GetBounds();
        const std::vector<msimeui::RectF> items = ItemBounds(*scene.List());

        scene.SetSecondaryRow(Row(kAiItems, false));
        scene.SetSecondaryRowReveal(1.0f);
        Layout(scene);
        const msimeui::RectF full = scene.CardVisual()->GetBounds();
        const std::vector<msimeui::RectF> rowItems = ItemBounds(*scene.SecondaryList());

        scene.SetSecondaryRowReveal(0.0f);
        Layout(scene);
        REQUIRE(SameRect(scene.CardVisual()->GetBounds(), card));
        REQUIRE(SameRects(ItemBounds(*scene.List()), items));

        float previous = card.height;
        float previousWidth = card.width;
        for (const float progress : {0.2f, 0.5f, 0.8f, 1.0f})
        {
            scene.SetSecondaryRowReveal(progress);
            Layout(scene);
            const msimeui::RectF now = scene.CardVisual()->GetBounds();
            REQUIRE(std::fabs(now.x - card.x) <= 0.01f && std::fabs(now.y - card.y) <= 0.01f);
            // 横排宽度始终不变；竖排从原来的宽度长到展开完的宽度，中途不超出两头。
            if (horizontal)
                REQUIRE(std::fabs(now.width - card.width) <= 0.01f);
            else
                REQUIRE(now.width >= previousWidth - 0.01f && now.width <= full.width + 0.01f);
            previousWidth = now.width;
            REQUIRE(now.height > previous + 0.5f);
            REQUIRE(now.height <= full.height + 0.01f);
            REQUIRE(SamePositions(ItemBounds(*scene.List()), items, horizontal));
            // 第二行的各项从头到尾都排在最终位置上，只是被卡片的下沿裁着。
            REQUIRE(SameRects(ItemBounds(*scene.SecondaryList()), rowItems));
            previous = now.height;
        }
        REQUIRE(SameRect(scene.CardVisual()->GetBounds(), full));

        // 展开到一半：卡片下沿以下的点落不到第二行的项上。
        scene.SetSecondaryRowReveal(0.3f);
        Layout(scene);
        const msimeui::RectF partial = scene.CardVisual()->GetBounds();
        const msimeui::RectF last = rowItems.back();
        const msimeui::PointF hidden{last.x + last.width * 0.5f, Bottom(last) - 2.0f};
        REQUIRE(hidden.y > Bottom(partial));
        REQUIRE(scene.Root()->FindVisualAt(hidden) != scene.SecondaryList().get());
        scene.SetSecondaryRowReveal(1.0f);
        Layout(scene);
        REQUIRE(scene.Root()->FindVisualAt(hidden) == scene.SecondaryList().get());
    }
}

// 一行放不下的建议换到下一行，卡片还是不变宽；行尾的提示只在放得下的时候出现。
TEST_CASE(candidate_secondary_row_wraps_inside_the_card_width)
{
    const std::vector<std::wstring> longItems = {L"今天天气真的非常不错适合出门", L"今天天气怎么样要不要带伞",
                                                 L"今天天气预报说下午有雨", L"今天天气不错",
                                                 L"今天天气好冷啊多穿点衣服"};
    for (const bool horizontal : {true, false})
    {
        for (const bool fitContent : {false, true})
        {
            CandidateSkinScene scene;
            SceneOptions options;
            options.horizontal = horizontal;
            options.fitContent = fitContent;
            ApplyScene(scene, options);
            Layout(scene);
            const msimeui::RectF card = scene.CardVisual()->GetBounds();
            const std::vector<msimeui::RectF> items = ItemBounds(*scene.List());

            scene.SetSecondaryRow(Row(longItems, false));
            // 高度上限放得很大：这里看的是换行后的完整排版，不是被候选窗的高度上限截住的样子。
            Layout(scene, 960.0f, 4000.0f);
            const msimeui::RectF withRow = scene.CardVisual()->GetBounds();
            if (horizontal)
                REQUIRE(std::fabs(withRow.width - card.width) <= 0.01f);
            REQUIRE(SamePositions(ItemBounds(*scene.List()), items, horizontal));
            const msimeui::RectF row = scene.SecondaryRowVisual()->GetBounds();
            REQUIRE(Inside(row, withRow));
            const std::vector<msimeui::RectF> rowItems = ItemBounds(*scene.SecondaryList());
            REQUIRE(rowItems.size() == longItems.size());
            // 换了行：最后一项比第一项靠下，所有项仍在行内、互不重叠。
            REQUIRE(rowItems.back().y > rowItems.front().y + 1.0f);
            for (size_t i = 0; i < rowItems.size(); ++i)
            {
                REQUIRE(Inside(rowItems[i], row));
                for (size_t k = 0; k < i; ++k)
                    REQUIRE(!Overlap(rowItems[i], rowItems[k]));
            }
            // 多行时不为提示再占地方。
            REQUIRE(!scene.SecondaryRowVisual()->HintShown());
        }
    }

    // 横排、一行放得下：提示画在行尾。竖排的卡片窄，三条建议一行放不下，提示不画。
    CandidateSkinScene wide;
    SceneOptions options;
    ApplyScene(wide, options);
    wide.SetSecondaryRow(Row({L"今天", L"金田"}, false, L"Ctrl+\x6570\x5B57"));
    Layout(wide);
    REQUIRE(wide.SecondaryRowVisual()->HintShown());
    const std::vector<msimeui::RectF> shortItems = ItemBounds(*wide.SecondaryList());
    REQUIRE(std::fabs(shortItems.front().y - shortItems.back().y) <= 0.01f);
    // 没有提示文字就没有提示。
    wide.SetSecondaryRow(Row({L"今天", L"金田"}, false, L""));
    Layout(wide);
    REQUIRE(!wide.SecondaryRowVisual()->HintShown());
}

// 各 DPI 下：排版以 DIP 计，与 DPI 无关；按物理像素送进去的点击落在对应的建议上，回调带回它的下标。
TEST_CASE(candidate_secondary_row_is_clickable_at_every_dpi)
{
    for (const bool horizontal : {true, false})
    {
        std::vector<msimeui::RectF> referenceItems;
        msimeui::RectF referenceCard{};
        for (const float dpi : {96.0f, 120.0f, 144.0f, 192.0f})
        {
            std::vector<size_t> activated;
            std::vector<size_t> candidateClicks;
            CandidateSkinScene::Callbacks callbacks;
            callbacks.secondaryItemActivated = [&activated](size_t index) { activated.push_back(index); };
            callbacks.itemActivated = [&candidateClicks](size_t index) { candidateClicks.push_back(index); };
            CandidateSkinScene scene(std::move(callbacks));
            SceneOptions options;
            options.horizontal = horizontal;
            ApplyScene(scene, options);
            scene.SetSecondaryRow(Row(kAiItems, false));

            SettingsWindowHarness harness(dpi, {960.0f, 540.0f});
            harness.SetRoot(scene.Root());
            const msimeui::RectF card = scene.CardVisual()->GetBounds();
            const std::vector<msimeui::RectF> rowItems = ItemBounds(*scene.SecondaryList());
            REQUIRE(rowItems.size() == kAiItems.size());
            if (referenceItems.empty())
            {
                referenceItems = rowItems;
                referenceCard = card;
            }
            REQUIRE(SameRects(rowItems, referenceItems));
            REQUIRE(SameRect(card, referenceCard));

            for (size_t i = 0; i < rowItems.size(); ++i)
            {
                const float x = rowItems[i].x + rowItems[i].width * 0.5f;
                const float y = rowItems[i].y + rowItems[i].height * 0.5f;
                REQUIRE(harness.VisualAt(x, y) == scene.SecondaryList().get());
                harness.Click(x, y);
                REQUIRE(activated.size() == i + 1);
                REQUIRE(activated.back() == i);
            }
            // 点第二行不会被当成点了候选；点候选也不会被当成点了第二行。
            REQUIRE(candidateClicks.empty());
            const msimeui::RectF second = scene.List()->GetItemBounds(1);
            harness.Click(second.x + second.width * 0.5f, second.y + second.height * 0.5f);
            REQUIRE(candidateClicks == std::vector<size_t>{1});
            REQUIRE(activated.size() == rowItems.size());
            harness.SetRoot(nullptr);
        }
    }
}

// 卡片在光标上方时，卡片的下沿贴着光标所在的行。第二行排到候选上方、往上长：候选离卡片下沿的距离一点不变，
// 第二行整个在预编辑行与候选的上面，分隔线在它的下沿。各皮肤、横竖排、有无预编辑行都一样。
TEST_CASE(candidate_secondary_row_above_keeps_the_candidates_on_the_card_bottom)
{
    for (const char *skin : kBuiltInSkins)
    {
        for (const bool horizontal : {true, false})
        {
            for (const bool preedit : {true, false})
            {
                CandidateSkinScene scene;
                SceneOptions options;
                options.skin = skin;
                options.horizontal = horizontal;
                options.preedit = preedit;
                ApplyScene(scene, options);
                scene.SetSecondaryRowAbove(true);
                Layout(scene);
                const msimeui::RectF card = scene.CardVisual()->GetBounds();
                const std::vector<msimeui::RectF> items = ItemBounds(*scene.List());
                const msimeui::RectF preeditBounds = scene.Preedit()->GetBounds();

                scene.SetSecondaryRow(Row(kAiItems, false));
                Layout(scene);
                const msimeui::RectF withRow = scene.CardVisual()->GetBounds();
                REQUIRE(withRow.height > card.height + 10.0f);
                REQUIRE(std::fabs(withRow.x - card.x) <= 0.01f);
                const float grown = withRow.height - card.height;
                // 卡片往上长了 grown：把它挪回去，候选与预编辑行就和原来重合（离卡片下沿的距离不变）。
                const std::vector<msimeui::RectF> nowItems = ItemBounds(*scene.List());
                std::vector<msimeui::RectF> shifted;
                for (msimeui::RectF item : nowItems)
                {
                    item.y -= grown;
                    shifted.push_back(item);
                }
                REQUIRE(SamePositions(shifted, items, horizontal));
                msimeui::RectF preeditNow = scene.Preedit()->GetBounds();
                preeditNow.y -= grown;
                REQUIRE(std::fabs(preeditNow.y - preeditBounds.y) <= 0.01f);

                // 第二行在卡片里、在预编辑行（隐藏时是候选）的上面，各项不与候选重叠。
                const msimeui::RectF row = scene.SecondaryRowVisual()->GetBounds();
                REQUIRE(Inside(row, withRow));
                float bodyTop = preeditNow.y + grown;
                for (const msimeui::RectF &item : nowItems)
                    bodyTop = (std::min)(bodyTop, item.y);
                REQUIRE(Bottom(row) <= bodyTop + 0.01f);
                for (const msimeui::RectF &rowItem : ItemBounds(*scene.SecondaryList()))
                {
                    REQUIRE(Inside(rowItem, row));
                    for (const msimeui::RectF &item : nowItems)
                        REQUIRE(!Overlap(rowItem, item));
                }

                // 换回下方、再收起：都回到原来的样子。
                scene.SetSecondaryRowAbove(false);
                Layout(scene);
                REQUIRE(SamePositions(ItemBounds(*scene.List()), items, horizontal));
                REQUIRE(scene.SecondaryRowVisual()->GetBounds().y >= Bottom(items.back()) - 0.01f);
                scene.SetSecondaryRow({});
                Layout(scene);
                REQUIRE(SameRect(scene.CardVisual()->GetBounds(), card));
                REQUIRE(SameRects(ItemBounds(*scene.List()), items));
            }
        }
    }
}

// 第二行在上方展开时，presenter 在卡片上面垫一块空白（展开完的高度减去这一帧的高度）：宿主窗口不动，
// 卡片的下沿、候选和第二行的各项在宿主里都一动不动，只有卡片的上沿往上长；还没露出来的部分点不到。
TEST_CASE(candidate_secondary_row_above_reveal_holds_everything_but_the_card_top_still)
{
    for (const bool horizontal : {true, false})
    {
        CandidateSkinScene scene;
        SceneOptions options;
        options.horizontal = horizontal;
        ApplyScene(scene, options);
        scene.SetSecondaryRowAbove(true);
        scene.SetSecondaryRow(Row(kAiItems, false));
        scene.SetSecondaryRowReveal(1.0f);
        const msimeui::SizeF finalRoot = Layout(scene);
        const msimeui::RectF full = scene.CardVisual()->GetBounds();
        const std::vector<msimeui::RectF> items = ItemBounds(*scene.List());
        const std::vector<msimeui::RectF> rowItems = ItemBounds(*scene.SecondaryList());

        float previousTop = Bottom(full);
        for (const float progress : {0.0f, 0.2f, 0.5f, 0.8f, 1.0f})
        {
            scene.SetSecondaryRowReveal(progress);
            scene.SetLeadingSpace(0.0f);
            Layout(scene);
            const float leading = full.height - scene.CardVisual()->GetBounds().height;
            REQUIRE(leading >= -0.01f);
            scene.SetLeadingSpace(leading);
            const msimeui::SizeF root = Layout(scene);
            const msimeui::RectF now = scene.CardVisual()->GetBounds();
            // 宿主不动：根的大小就是展开完的大小，卡片下沿也在展开完的位置上。
            REQUIRE(std::fabs(root.height - finalRoot.height) <= 0.01f);
            REQUIRE(std::fabs(Bottom(now) - Bottom(full)) <= 0.01f);
            REQUIRE(now.y <= previousTop + 0.01f);
            previousTop = now.y;
            // 竖排时卡片随展开慢慢变宽，候选的高亮跟着变宽；左上角与高度一直不变。
            const std::vector<msimeui::RectF> nowItems = ItemBounds(*scene.List());
            REQUIRE(nowItems.size() == items.size());
            for (size_t i = 0; i < items.size(); ++i)
            {
                REQUIRE(std::fabs(nowItems[i].x - items[i].x) <= 0.01f);
                REQUIRE(std::fabs(nowItems[i].y - items[i].y) <= 0.01f);
                REQUIRE(std::fabs(nowItems[i].height - items[i].height) <= 0.01f);
                if (horizontal)
                    REQUIRE(std::fabs(nowItems[i].width - items[i].width) <= 0.01f);
            }
            REQUIRE(SameRects(ItemBounds(*scene.SecondaryList()), rowItems));
            if (progress < 0.5f)
            {
                // 第一条建议的上半截还在卡片上沿之外：点不到。
                const msimeui::RectF first = rowItems.front();
                const msimeui::PointF hidden{first.x + first.width * 0.5f, first.y + 1.0f};
                if (hidden.y < now.y)
                    REQUIRE(scene.Root()->FindVisualAt(hidden) != scene.SecondaryList().get());
            }
        }
        scene.SetLeadingSpace(0.0f);
        Layout(scene);
        REQUIRE(SameRect(scene.CardVisual()->GetBounds(), full));
        const msimeui::RectF first = rowItems.front();
        REQUIRE(scene.Root()->FindVisualAt({first.x + first.width * 0.5f, first.y + first.height * 0.5f}) ==
                scene.SecondaryList().get());
    }
}

// 竖排的第二行可以把卡片撑宽，但不超过调用方按屏幕右边给的上限（卡片不必往左挪）；上限比卡片本来就窄时
// 卡片保持原宽。放不下的建议在行里换行，各项仍在行内、互不重叠。
TEST_CASE(candidate_secondary_row_respects_the_vertical_width_cap)
{
    const std::vector<std::wstring> longItems = {L"今天天气真的非常不错适合出门", L"今天天气怎么样",
                                                 L"今天天气预报说下午有雨"};
    CandidateSkinScene reference;
    SceneOptions options;
    options.horizontal = false;
    ApplyScene(reference, options);
    Layout(reference);
    const msimeui::RectF narrow = reference.CardVisual()->GetBounds();
    reference.SetSecondaryRow(Row(longItems, false));
    Layout(reference, 960.0f, 4000.0f);
    const msimeui::RectF wide = reference.CardVisual()->GetBounds();
    REQUIRE(wide.width > narrow.width + 10.0f);

    for (const float cap : {narrow.width + (wide.width - narrow.width) * 0.5f, narrow.width - 20.0f})
    {
        CandidateSkinScene scene;
        ApplyScene(scene, options);
        scene.SetSecondaryRowCardWidthCap(cap);
        Layout(scene);
        const std::vector<msimeui::RectF> items = ItemBounds(*scene.List());
        scene.SetSecondaryRow(Row(longItems, false));
        Layout(scene, 960.0f, 4000.0f);
        const msimeui::RectF card = scene.CardVisual()->GetBounds();
        REQUIRE(card.width <= (std::max)(cap, narrow.width) + 0.5f);
        REQUIRE(card.width >= narrow.width - 0.01f);
        // 上限比原宽大时卡片确实撑到了上限（最宽的建议比上限还宽）。
        if (cap > narrow.width)
            REQUIRE(card.width >= cap - 0.5f);
        REQUIRE(SamePositions(ItemBounds(*scene.List()), items, false));
        const msimeui::RectF row = scene.SecondaryRowVisual()->GetBounds();
        REQUIRE(Inside(row, card));
        const std::vector<msimeui::RectF> rowItems = ItemBounds(*scene.SecondaryList());
        for (size_t i = 0; i < rowItems.size(); ++i)
        {
            REQUIRE(Inside(rowItems[i], row));
            for (size_t k = 0; k < i; ++k)
                REQUIRE(!Overlap(rowItems[i], rowItems[k]));
        }
    }
}

// presenter 摆放卡片的几条规则（CandidateSecondaryRowPlacement）。
TEST_CASE(candidate_secondary_row_placement_rules_keep_the_candidates_still)
{
    using namespace CandidateSecondaryRowPlacement;
    // 展开途中按展开完的高度决定放在光标哪一边；第二行可能来而还没来时按多一行；其余按卡片当前高度（0）。
    REQUIRE(DecisionHeight(true, 120.0f, true, true, 80.0f, 36.0f) == 120.0f);
    REQUIRE(DecisionHeight(false, 0.0f, true, false, 80.0f, 36.0f) == 116.0f);
    REQUIRE(DecisionHeight(false, 0.0f, true, true, 116.0f, 36.0f) == 0.0f);
    REQUIRE(DecisionHeight(false, 0.0f, false, false, 80.0f, 36.0f) == 0.0f);
    // 卡片已经画在光标上方才往上长；与候选窗同一帧出现的行照常排在下方。
    REQUIRE(GrowsUpward(true, true));
    REQUIRE(!GrowsUpward(true, false));
    REQUIRE(!GrowsUpward(false, true));
    // 竖排宽度上限只在卡片已经在屏幕上时才有。
    REQUIRE(CardWidthCap(true, 240.0f) == 240.0f);
    REQUIRE(CardWidthCap(false, 240.0f) == 0.0f);
    REQUIRE(CardWidthCap(true, 0.5f) == 0.0f);
    // 往上展开途中垫的空白：展开完的高度减去这一帧的高度；动画停了或往下长时没有。
    REQUIRE(LeadingSpace(true, true, 120.0f, 90.0f) == 30.0f);
    REQUIRE(LeadingSpace(true, true, 120.0f, 130.0f) == 0.0f);
    REQUIRE(LeadingSpace(true, false, 120.0f, 90.0f) == 0.0f);
    REQUIRE(LeadingSpace(false, true, 120.0f, 90.0f) == 0.0f);
}

// 决定放在光标哪一边时为第二行预留的高度：没见过更高的第二行时是 SecondaryRowSingleLineExtent，它与一行放得下的
// 第二行真正让卡片多出的高度相同——按预留高度放在光标下方的卡片，行到达后也放得下，不会翻到光标上方。换了行的
// 第二行更高，presenter 记住见过的最高那一行（SecondaryRowExtent）往后按它预留。各皮肤、横竖排、各字号。
TEST_CASE(candidate_secondary_row_reserved_extent_matches_a_single_line_row)
{
    for (const char *skin : kBuiltInSkins)
    {
        for (const bool horizontal : {true, false})
        {
            for (const float fontSize : {12.0f, 16.0f, 24.0f})
            {
                CandidateSkinScene scene;
                SceneOptions options;
                options.skin = skin;
                options.horizontal = horizontal;
                options.fontSize = fontSize;
                ApplyScene(scene, options);
                Layout(scene);
                const float before = scene.CardVisual()->GetBounds().height;
                scene.SetSecondaryRow(Row({L"今天", L"金田"}, false));
                Layout(scene);
                const float grown = scene.CardVisual()->GetBounds().height - before;
                const std::vector<msimeui::RectF> rowItems = ItemBounds(*scene.SecondaryList());
                const bool singleLine = std::fabs(rowItems.front().y - rowItems.back().y) <= 0.01f;
                REQUIRE(std::fabs(scene.SecondaryRowExtent() - grown) <= 0.5f);
                if (singleLine)
                    REQUIRE(std::fabs(grown - scene.SecondaryRowSingleLineExtent()) <= 0.5f);
                else
                    REQUIRE(grown > scene.SecondaryRowSingleLineExtent() + 1.0f);
            }
        }
    }
}

// 把候选窗离屏画出来：每个内置皮肤一张图，四行（横排浅 / 横排深 / 竖排浅 / 竖排深）× 三列
// （没有 AI 行 / 有 AI 行 / 焦点在 AI 行）。
TEST_CASE(candidate_secondary_row_renders_in_every_builtin_skin)
{
    HiddenWindow window;
    REQUIRE(window.hwnd != nullptr);
    msimeui::DeviceResources resources;
    REQUIRE(resources.EnsureForComposition(window.hwnd));
    constexpr float kDpi = 144.0f;
    const msimeui::SizeF horizontalCell{520.0f, 230.0f};
    const msimeui::SizeF verticalCell{520.0f, 440.0f};
    const wchar_t *const states[] = {L"\x6CA1\x6709 AI \x884C",
                                     L"AI \x884C\xFF08\x7126\x70B9\x5728\x5019\x9009\x884C\xFF09",
                                     L"\x7126\x70B9\x5728 AI \x884C"};

    for (const char *skin : kBuiltInSkins)
    {
        const float sheetWidth = horizontalCell.width * 3.0f;
        const float sheetHeight = horizontalCell.height * 2.0f + verticalCell.height * 2.0f;
        const float scale = kDpi / 96.0f;
        Canvas canvas(resources, static_cast<UINT>(std::ceil(sheetWidth * scale)),
                      static_cast<UINT>(std::ceil(sheetHeight * scale)), kDpi);
        float y = 0.0f;
        size_t rowInkChecks = 0;
        for (const bool horizontal : {true, false})
        {
            const msimeui::SizeF cell = horizontal ? horizontalCell : verticalCell;
            for (const bool light : {true, false})
            {
                for (int state = 0; state < 3; ++state)
                {
                    CandidateSkinScene scene;
                    SceneOptions options;
                    options.skin = skin;
                    options.horizontal = horizontal;
                    options.light = light;
                    ApplyScene(scene, options);
                    if (state > 0)
                        scene.SetSecondaryRow(Row(kAiItems, state == 2));
                    Layout(scene, cell.width, cell.height - 18.0f);
                    const float x = horizontalCell.width * static_cast<float>(state);
                    std::wstring caption(skin, skin + std::strlen(skin));
                    caption += horizontal ? L" \x00B7 \x6A2A\x6392" : L" \x00B7 \x7AD6\x6392";
                    caption += light ? L" \x00B7 \x6D45\x8272 \x00B7 " : L" \x00B7 \x6DF1\x8272 \x00B7 ";
                    caption += states[state];
                    canvas.DrawCell(x, y + 18.0f, {cell.width, cell.height - 18.0f}, Backdrop(light), L"", light,
                                    &scene);
                    canvas.DrawCell(x, y, {cell.width, 18.0f}, Backdrop(light), caption, light, nullptr);
                    // 场景整个落在格子里：卡片没有被格子裁掉。
                    const msimeui::RectF card = scene.CardVisual()->GetBounds();
                    REQUIRE(card.x + card.width <= cell.width && card.y + card.height <= cell.height - 18.0f);
                    if (state > 0)
                    {
                        // 第二行确实画出了东西。
                        msimeui::RectF row = scene.SecondaryRowVisual()->GetBounds();
                        row.x += x;
                        row.y += y + 18.0f;
                        const Pixels pixels = canvas.Read();
                        REQUIRE(InkCount(pixels, kDpi, row, Backdrop(light)) > 200);
                        ++rowInkChecks;
                    }
                }
                y += cell.height;
            }
        }
        REQUIRE(rowInkChecks == 8);
        const std::string name = std::string("skin-") + skin + ".png";
        SavePng(canvas.Read(), std::wstring(name.begin(), name.end()));
    }
}

// 同一个候选框在 100% / 125% / 150% / 200% 下各画一遍（横排、竖排），以及几种少见的情形：
// 展开到一半的两帧、换行的长建议、收紧宽度、预编辑行隐藏、Ctrl 方式的提示。
TEST_CASE(candidate_secondary_row_renders_at_every_dpi_and_in_edge_layouts)
{
    HiddenWindow window;
    REQUIRE(window.hwnd != nullptr);
    msimeui::DeviceResources resources;
    REQUIRE(resources.EnsureForComposition(window.hwnd));

    for (const float dpi : {96.0f, 120.0f, 144.0f, 192.0f})
    {
        const float scale = dpi / 96.0f;
        const msimeui::SizeF cell{520.0f, 440.0f};
        Canvas canvas(resources, static_cast<UINT>(std::ceil(cell.width * 4.0f * scale)),
                      static_cast<UINT>(std::ceil(cell.height * scale)), dpi);
        int column = 0;
        for (const bool horizontal : {true, false})
        {
            for (const bool focused : {false, true})
            {
                CandidateSkinScene scene;
                SceneOptions options;
                options.horizontal = horizontal;
                options.light = column % 2 == 1;
                ApplyScene(scene, options);
                scene.SetSecondaryRow(Row(kAiItems, focused));
                Layout(scene, cell.width, cell.height - 18.0f);
                const float x = cell.width * static_cast<float>(column);
                std::wstring caption = L"fluent \x00B7 " + std::to_wstring(static_cast<int>(dpi * 100.0f / 96.0f)) +
                                       L"% \x00B7 " + (horizontal ? L"\x6A2A\x6392" : L"\x7AD6\x6392") +
                                       (focused ? L" \x00B7 \x7126\x70B9\x5728 AI \x884C" : L" \x00B7 AI \x884C");
                canvas.DrawCell(x, 18.0f, {cell.width, cell.height - 18.0f}, Backdrop(options.light), L"",
                                options.light, &scene);
                canvas.DrawCell(x, 0.0f, {cell.width, 18.0f}, Backdrop(options.light), caption, options.light, nullptr);
                msimeui::RectF row = scene.SecondaryRowVisual()->GetBounds();
                row.x += x;
                row.y += 18.0f;
                REQUIRE(InkCount(canvas.Read(), dpi, row, Backdrop(options.light)) > 100);
                ++column;
            }
        }
        const std::string name = "dpi-" + std::to_string(static_cast<int>(dpi * 100.0f / 96.0f)) + ".png";
        SavePng(canvas.Read(), std::wstring(name.begin(), name.end()));
    }

    {
        constexpr float kDpi = 144.0f;
        const float scale = kDpi / 96.0f;
        const msimeui::SizeF cell{520.0f, 560.0f};
        Canvas canvas(resources, static_cast<UINT>(std::ceil(cell.width * 4.0f * scale)),
                      static_cast<UINT>(std::ceil(cell.height * 3.0f * scale)), kDpi);
        struct Case
        {
            const wchar_t *caption;
            SceneOptions options;
            std::vector<std::wstring> items;
            bool focused;
            float reveal;
            const wchar_t *hint;
        };
        const std::vector<std::wstring> longItems = {L"今天天气真的非常不错适合出门", L"今天天气怎么样要不要带伞",
                                                     L"今天天气预报说下午有雨", L"今天天气不错"};
        std::vector<Case> cases;
        const auto add = [&cases](const wchar_t *caption, const std::vector<std::wstring> &items, bool focused,
                                  float reveal, const wchar_t *hint, const auto &configure) {
            Case entry{caption, {}, items, focused, reveal, hint};
            configure(entry.options);
            cases.push_back(std::move(entry));
        };
        add(L"\x5C55\x5F00\x5230 35%", kAiItems, false, 0.35f, L"Tab", [](SceneOptions &) {});
        add(L"\x5C55\x5F00\x5230 75%\xFF08\x7AD6\x6392\xFF09", kAiItems, false, 0.75f, L"Tab",
            [](SceneOptions &options) { options.horizontal = false; });
        add(L"\x957F\x5EFA\x8BAE\x6362\x884C\xFF08\x6A2A\x6392\x3001\x6D45\x8272\xFF09", longItems, true, 1.0f, L"Tab",
            [](SceneOptions &options) { options.light = true; });
        add(L"\x957F\x5EFA\x8BAE\x6362\x884C\xFF08\x7AD6\x6392\xFF09", longItems, false, 1.0f, L"Tab",
            [](SceneOptions &options) { options.horizontal = false; });
        add(L"\x6536\x7D27\x5BBD\x5EA6 fit_content\xFF08\x4E24\x4E2A\x5019\x9009\xFF09", kAiItems, false, 1.0f, L"Tab",
            [](SceneOptions &options) {
                options.fitContent = true;
                options.candidates = 2;
            });
        add(L"\x9884\x7F16\x8F91\x884C\x9690\x85CF\xFF08\x6D45\x8272\xFF09", kAiItems, true, 1.0f, L"Tab",
            [](SceneOptions &options) {
                options.preedit = false;
                options.light = true;
            });
        add(L"Ctrl \x65B9\x5F0F\x7684\x63D0\x793A\xFF0C\x4E24\x6761\x77ED\x5EFA\x8BAE", {L"今天", L"金田"}, false, 1.0f,
            L"Ctrl+\x6570\x5B57", [](SceneOptions &) {});
        add(L"\x5927\x5B57\x53F7 24\xFF08\x7AD6\x6392\x3001\x6D45\x8272\xFF09", kAiItems, true, 1.0f, L"Tab",
            [](SceneOptions &options) {
                options.horizontal = false;
                options.light = true;
                options.fontSize = 24.0f;
            });
        add(L"卡片在光标上方：AI 行排在候选上方", kAiItems, false, 1.0f, L"Tab",
            [](SceneOptions &options) { options.rowAbove = true; });
        add(L"卡片在光标上方、焦点在 AI 行（浅色）", kAiItems, true, 1.0f, L"Tab", [](SceneOptions &options) {
            options.rowAbove = true;
            options.light = true;
        });
        add(L"卡片在光标上方、往上展开到 50%（竖排）", kAiItems, false, 0.5f, L"Tab", [](SceneOptions &options) {
            options.rowAbove = true;
            options.horizontal = false;
        });
        add(L"竖排靠近屏幕右边：卡片最宽 200，长建议在行里换行", longItems, false, 1.0f, L"Tab",
            [](SceneOptions &options) {
                options.horizontal = false;
                options.light = true;
                options.rowCardWidthCap = 200.0f;
            });
        for (size_t index = 0; index < cases.size(); ++index)
        {
            const Case &entry = cases[index];
            CandidateSkinScene scene;
            ApplyScene(scene, entry.options);
            scene.SetSecondaryRowAbove(entry.options.rowAbove);
            scene.SetSecondaryRowCardWidthCap(entry.options.rowCardWidthCap);
            scene.SetSecondaryRow(Row(entry.items, entry.focused, entry.hint));
            if (entry.options.rowAbove && entry.reveal < 1.0f)
            {
                // 与 presenter 一样：卡片上面垫上还没展开的那段高度，卡片下沿停在展开完的位置上。
                Layout(scene, cell.width, cell.height - 18.0f);
                const float full = scene.CardVisual()->GetBounds().height;
                scene.SetSecondaryRowReveal(entry.reveal);
                Layout(scene, cell.width, cell.height - 18.0f);
                scene.SetLeadingSpace(full - scene.CardVisual()->GetBounds().height);
            }
            scene.SetSecondaryRowReveal(entry.reveal);
            Layout(scene, cell.width, cell.height - 18.0f);
            const float x = cell.width * static_cast<float>(index % 4);
            const float y = cell.height * static_cast<float>(index / 4);
            canvas.DrawCell(x, y + 18.0f, {cell.width, cell.height - 18.0f}, Backdrop(entry.options.light), L"",
                            entry.options.light, &scene);
            canvas.DrawCell(x, y, {cell.width, 18.0f}, Backdrop(entry.options.light), entry.caption,
                            entry.options.light, nullptr);
            const msimeui::RectF card = scene.CardVisual()->GetBounds();
            REQUIRE(card.x + card.width <= cell.width && card.y + card.height <= cell.height - 18.0f);
        }
        SavePng(canvas.Read(), L"edge-layouts.png");
    }
}
