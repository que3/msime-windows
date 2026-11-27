#include "tests/includes/settings_window_harness.h"
#include "tests/includes/test_framework.h"

#include "settings/native/native_page_voice_fields.h"
#include "settings/native/native_settings_controls.h"

#include "msimeui/Layout.h"

#include <memory>
#include <string>

// HelpTip：圆圈里一个问号的小图标，悬停（或点一下、聚焦后按回车）时在弹出层显示一段说明。
// 这里钉住它的开合时机、摆放位置，以及「不参与命中测试、不抢焦点」。
namespace
{
using native_settings::HelpTip;
using native_settings::voice_fields::InputBox;

constexpr float kWidth = 600.0f;
constexpr float kHeight = 400.0f;

void Pump(ULONGLONG milliseconds)
{
    const ULONGLONG deadline = GetTickCount64() + milliseconds;
    MSG message{};
    while (GetTickCount64() < deadline)
    {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
        {
            // 测试窗口从不显示，系统会在第一次鼠标移动后补发 WM_MOUSELEAVE；这里只要定时器。
            if (message.message == WM_TIMER)
                DispatchMessageW(&message);
        }
        Sleep(10);
    }
}

struct TipScene
{
    TipScene(float dpi, float x, float y, std::wstring text = L"边说边出字，中英文混着说也准，占内存最少",
             HelpTip::Variant variant = HelpTip::Variant::Help)
        : harness(dpi, {kWidth, kHeight})
    {
        tip = std::make_shared<HelpTip>(std::move(text), variant);
        tip->SetHoverDelay(0);
        input = std::make_shared<InputBox>(InputBox::Options{});
        input->SetWidth(160.0f);
        auto root = std::make_shared<msimeui::OverlayPanel>();
        root->AddChildAt(tip, x, y);
        root->AddChildAt(input, 20.0f, 340.0f);
        harness.SetRoot(root);
    }

    msimeui::PointF Center() const
    {
        const auto rect = tip->GetBounds();
        return {rect.x + rect.width * 0.5f, rect.y + rect.height * 0.5f};
    }

    void Hover()
    {
        const auto center = Center();
        harness.Move(center.x, center.y);
    }

    void Leave()
    {
        harness.Move(10.0f, 10.0f);
    }

    void ClickIcon()
    {
        const auto center = Center();
        harness.Click(center.x, center.y);
    }

    SettingsWindowHarness harness;
    std::shared_ptr<HelpTip> tip;
    std::shared_ptr<InputBox> input;
};

bool Inside(const msimeui::RectF &inner, float width, float height)
{
    return inner.x >= 0.0f && inner.y >= 0.0f && inner.x + inner.width <= width && inner.y + inner.height <= height;
}

bool Overlaps(const msimeui::RectF &a, const msimeui::RectF &b)
{
    return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height;
}
} // namespace

TEST_CASE(help_tip_opens_on_hover_and_closes_on_leave)
{
    for (const float dpi : {96.0f, 120.0f, 144.0f, 192.0f})
    {
        TipScene scene(dpi, 300.0f, 200.0f);
        // 图标本身是 24 DIP 见方的命中区，不随文字长短变。
        REQUIRE(scene.tip->GetBounds().width == 24.0f);
        REQUIRE(scene.tip->GetBounds().height == 24.0f);
        REQUIRE(!scene.tip->IsOpen());
        REQUIRE(scene.tip->GetTipBounds().width == 0.0f);

        scene.Hover();
        REQUIRE(scene.tip->IsOpen());
        const auto bubble = scene.tip->GetTipBounds();
        // 提示框在图标正上方、水平居中，完整落在窗口里，不压住图标。
        REQUIRE(Inside(bubble, kWidth, kHeight));
        REQUIRE(!Overlaps(bubble, scene.tip->GetBounds()));
        REQUIRE(bubble.y + bubble.height <= scene.tip->GetBounds().y);
        const float center = bubble.x + bubble.width * 0.5f;
        REQUIRE(center > scene.Center().x - 1.0f && center < scene.Center().x + 1.0f);
        // 一句话放得下就是一行，宽度跟着文字走，不超过上限。
        REQUIRE(bubble.width > 100.0f && bubble.width <= 280.0f);
        REQUIRE(bubble.height < 44.0f);

        scene.Leave();
        REQUIRE(!scene.tip->IsOpen());
    }
}

// 默认有悬停延时：指针只是路过不弹；停够了才弹；没停够就移开，之后也不会冒出来。
TEST_CASE(help_tip_waits_for_the_hover_delay)
{
    TipScene scene(96.0f, 300.0f, 200.0f);
    scene.tip->SetHoverDelay(120);
    scene.Hover();
    REQUIRE(!scene.tip->IsOpen());
    Pump(400);
    REQUIRE(scene.tip->IsOpen());

    scene.Leave();
    REQUIRE(!scene.tip->IsOpen());
    scene.Hover();
    scene.Leave();
    Pump(400);
    REQUIRE(!scene.tip->IsOpen());
}

// 点一下立刻显示（不等延时），再点一下收起；点别处、按 Esc 也收起。
TEST_CASE(help_tip_toggles_on_click_and_closes_on_escape)
{
    TipScene scene(120.0f, 300.0f, 200.0f);
    scene.tip->SetHoverDelay(5000);
    scene.ClickIcon();
    REQUIRE(scene.tip->IsOpen());
    scene.ClickIcon();
    REQUIRE(!scene.tip->IsOpen());

    scene.ClickIcon();
    REQUIRE(scene.tip->IsOpen());
    scene.harness.Click(500.0f, 100.0f);
    REQUIRE(!scene.tip->IsOpen());

    scene.harness.GiveWindowKeyboardFocus();
    scene.ClickIcon();
    REQUIRE(scene.tip->IsOpen());
    scene.harness.Key(VK_ESCAPE);
    REQUIRE(!scene.tip->IsOpen());
    // 聚焦后回车、空格同样能开合。
    scene.harness.Key(VK_RETURN);
    REQUIRE(scene.tip->IsOpen());
    scene.harness.Key(VK_SPACE);
    REQUIRE(!scene.tip->IsOpen());
}

// 提示框画在弹出层里但不接收输入：指针穿过它落到下面的控件上，悬停弹出也不动键盘焦点。
TEST_CASE(help_tip_bubble_takes_no_input_and_no_focus)
{
    TipScene scene(144.0f, 300.0f, 200.0f);
    const auto box = scene.input->GetBounds();
    scene.harness.Click(box.x + 20.0f, box.y + box.height * 0.5f);
    scene.harness.GiveWindowKeyboardFocus();
    scene.harness.Type(L'a');
    REQUIRE(scene.input->IsFocused());

    scene.Hover();
    REQUIRE(scene.tip->IsOpen());
    REQUIRE(scene.input->IsFocused());
    scene.harness.Type(L'b');
    REQUIRE(scene.input->GetText() == L"ab");

    const auto bubble = scene.tip->GetTipBounds();
    const float x = bubble.x + bubble.width * 0.5f;
    const float y = bubble.y + bubble.height * 0.5f;
    REQUIRE(dynamic_cast<HelpTip *>(scene.harness.VisualAt(x, y)) == nullptr);
    REQUIRE(scene.harness.Window().GetScene()->FindFocusableAt({x, y}) == nullptr);
    scene.Leave();
    REQUIRE(scene.input->IsFocused());
}

// 贴着窗口边缘时提示框收进窗口里；上方放不下（标题栏下面）就翻到图标下方。长文字折行。
TEST_CASE(help_tip_stays_inside_the_window)
{
    for (const float dpi : {96.0f, 120.0f, 144.0f, 192.0f})
    {
        TipScene right(dpi, kWidth - 30.0f, 200.0f);
        right.Hover();
        REQUIRE(right.tip->IsOpen());
        auto bubble = right.tip->GetTipBounds();
        REQUIRE(Inside(bubble, kWidth, kHeight));
        REQUIRE(bubble.x + bubble.width <= kWidth - 7.9f);
        REQUIRE(bubble.y + bubble.height <= right.tip->GetBounds().y);

        TipScene left(dpi, 2.0f, 200.0f);
        left.Hover();
        bubble = left.tip->GetTipBounds();
        REQUIRE(Inside(bubble, kWidth, kHeight));
        REQUIRE(bubble.x >= 7.9f);

        TipScene top(dpi, 300.0f, 44.0f);
        top.Hover();
        bubble = top.tip->GetTipBounds();
        REQUIRE(Inside(bubble, kWidth, kHeight));
        REQUIRE(bubble.y >= top.tip->GetBounds().y + top.tip->GetBounds().height);

        TipScene wordy(dpi, 300.0f, 200.0f,
                       L"这是一段比较长的说明文字，一行放不下的时候应该自动折成几行，宽度不超过上限，"
                       L"而不是把提示框一直撑到窗口外面去。");
        wordy.Hover();
        bubble = wordy.tip->GetTipBounds();
        REQUIRE(Inside(bubble, kWidth, kHeight));
        REQUIRE(bubble.width <= 280.5f);
        REQUIRE(bubble.height > 50.0f);
    }
}

// 所在的页面滚动（图标被挪走）时提示框收起，不留在原地指着别的东西。
TEST_CASE(help_tip_closes_when_its_page_scrolls)
{
    SettingsWindowHarness harness(96.0f, {kWidth, kHeight});
    auto tip = std::make_shared<HelpTip>(L"出字最快，还能听懂日语、韩语和粤语");
    tip->SetHoverDelay(0);
    auto content = std::make_shared<native_settings::Column>(0.0f);
    content->Add(std::make_shared<native_settings::Spacer>(200.0f, 220.0f));
    auto row = std::make_shared<native_settings::Row>(0.0f);
    row->Add(std::make_shared<native_settings::Spacer>(300.0f, 24.0f));
    row->Add(tip);
    content->Add(row);
    content->Add(std::make_shared<native_settings::Spacer>(200.0f, 1200.0f));
    auto scroll = std::make_shared<msimeui::ScrollViewer>(content);
    harness.SetRoot(scroll);

    const auto icon = tip->GetBounds();
    const float x = icon.x + icon.width * 0.5f;
    const float y = icon.y + icon.height * 0.5f;
    harness.Move(x, y);
    REQUIRE(tip->IsOpen());
    harness.Wheel(x, y, -WHEEL_DELTA);
    REQUIRE(scroll->GetScrollOffset() > 0.0f);
    REQUIRE(tip->GetBounds().y < icon.y);
    REQUIRE(!tip->IsOpen());

    // 换一段文字：开着的提示框先收起，下次弹出的是新内容。
    harness.Move(5.0f, 5.0f);
    harness.Move(x, tip->GetBounds().y + 12.0f);
    REQUIRE(tip->IsOpen());
    tip->SetText(L"体积最小、下载最快");
    REQUIRE(!tip->IsOpen());
    REQUIRE(tip->GetText() == L"体积最小、下载最快");
}

// 「注意」变体（圆圈里是「!」）：除了图标画法不同，开合时机、摆放、尺寸命中区、不抢焦点都和「?」一样。
// 语音页「语音润色」分区标题旁用的就是它。
TEST_CASE(help_tip_attention_variant_behaves_like_help)
{
    for (const float dpi : {96.0f, 144.0f, 192.0f})
    {
        TipScene scene(dpi, 300.0f, 200.0f,
                       L"开启后，每次说完话要等你填的接口把文字处理完才上屏，通常要等几秒。"
                       L"「边说边打字」方式不经过语音润色。",
                       HelpTip::Variant::Attention);
        // 命中区仍是 24 DIP 见方，不随文字长短变。
        REQUIRE(scene.tip->GetBounds().width == 24.0f);
        REQUIRE(scene.tip->GetBounds().height == 24.0f);
        REQUIRE(!scene.tip->IsOpen());

        // 悬停弹出，提示框在图标正上方、完整落在窗口里、不压图标。
        scene.Hover();
        REQUIRE(scene.tip->IsOpen());
        const auto bubble = scene.tip->GetTipBounds();
        REQUIRE(Inside(bubble, kWidth, kHeight));
        REQUIRE(!Overlaps(bubble, scene.tip->GetBounds()));

        // 提示框不参与命中测试、不抢焦点。
        const float x = bubble.x + bubble.width * 0.5f;
        const float y = bubble.y + bubble.height * 0.5f;
        REQUIRE(dynamic_cast<HelpTip *>(scene.harness.VisualAt(x, y)) == nullptr);
        REQUIRE(scene.harness.Window().GetScene()->FindFocusableAt({x, y}) == nullptr);

        scene.Leave();
        REQUIRE(!scene.tip->IsOpen());

        // 点一下开、再点一下关，和「?」一样。
        scene.ClickIcon();
        REQUIRE(scene.tip->IsOpen());
        scene.ClickIcon();
        REQUIRE(!scene.tip->IsOpen());
    }
}
