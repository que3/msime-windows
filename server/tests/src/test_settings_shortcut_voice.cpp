// 「快捷键」页的「语音输入」分区：触发方式单选（八种，含两种自定义）、空格锁定、自定义快捷键录键框只在
// 自定义方式下出现、未录键时的「还没有设置快捷键」提示。按键录入本身的解析 / 校验由 test_voice_hotkey_chord
// 覆盖，这里用快照驱动查界面状态。

#include "tests/includes/settings_window_harness.h"
#include "tests/includes/test_framework.h"
#include "tests/includes/voice_page_scene.h" // 复用 NullHost

#include "settings/native/native_settings_controls.h"
#include "settings/native/native_settings_model.h"
#include "settings/native/native_settings_pages.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace
{
using native_settings::Json;
using native_settings::RadioOption;
using voice_page_test::NullHost;

// 「快捷键」页只建一次，和语音页场景一样让它活到进程结束。
class ShortcutScene
{
  public:
    static constexpr float kWidth = 820.0f;
    static constexpr float kHeight = 6000.0f;

    static ShortcutScene &Create()
    {
        return *new ShortcutScene();
    }

    void Snapshot(const Json &voice, const std::string &hotkeyMode, const std::string &hotkeyCustom)
    {
        Json v = voice;
        v["hotkey_mode"] = hotkeyMode;
        v["hotkey_custom"] = hotkeyCustom;
        model.Receive(Json{{"type", "configSnapshot"}, {"data", {{"voice_input", v}}}}.dump());
        harness.Layout();
    }

    template <class T> std::vector<T *> Visible()
    {
        std::set<T *> found;
        for (float y = 0; y < kHeight; y += 6)
            for (float x = 0; x < kWidth; x += 6)
                for (msimeui::Visual *visual = harness.VisualAt(x, y); visual; visual = visual->GetParentVisual())
                    if (auto *match = dynamic_cast<T *>(visual))
                    {
                        found.insert(match);
                        break;
                    }
        std::vector<T *> ordered(found.begin(), found.end());
        std::sort(ordered.begin(), ordered.end(), [](T *a, T *b) {
            const auto &ra = a->GetBounds();
            const auto &rb = b->GetBounds();
            return ra.y != rb.y ? ra.y < rb.y : ra.x < rb.x;
        });
        return ordered;
    }

    bool LabelContaining(const std::wstring &part)
    {
        for (auto *label : Visible<native_settings::Label>())
            if (label->GetText().find(part) != std::wstring::npos)
                return true;
        return false;
    }

    std::vector<Json> Sent(const std::string &type)
    {
        std::vector<Json> found;
        for (const std::string &raw : sent)
        {
            const Json message = Json::parse(raw, nullptr, false);
            if (message.is_object() && message.value("type", std::string()) == type)
                found.push_back(message);
        }
        return found;
    }

    bool ConfigWritten(const std::string &path, const Json &value)
    {
        for (const Json &message : Sent("configUpdate"))
            if (message["data"].value("path", std::string()) == path && message["data"]["value"] == value)
                return true;
        return false;
    }

    SettingsWindowHarness harness;
    std::vector<std::string> sent;
    native_settings::SettingsModel model;
    NullHost host;
    native_settings::PageContext context;

  private:
    ShortcutScene()
        : harness(96.0f, {kWidth, kHeight}), model([this](const std::string &message) { sent.push_back(message); }),
          host(harness.Window()), context(model, host)
    {
        harness.SetRoot(native_settings::BuildShortcutPage(context));
    }
};

// 语音分区的触发方式标签（供查找单选项）。
const std::vector<std::wstring> &VoiceModeLabels()
{
    static const std::vector<std::wstring> kLabels = {
        L"单击鼠标中键开始，再单击结束",         L"长按右 Alt，松开结束",
        L"按 Ctrl + F9 开始，再按一次结束",      L"长按 Ctrl + Win，松开结束",
        L"长按右 Ctrl + 右 Alt，松开结束",       L"按住鼠标中键，松开结束",
        L"按一下自定义快捷键开始，再按一下结束", L"按住自定义快捷键录音，松开结束"};
    return kLabels;
}

RadioOption *FindRadio(ShortcutScene &scene, const std::wstring &text)
{
    for (auto *radio : scene.Visible<RadioOption>())
        if (radio->GetText() == text)
            return radio;
    return nullptr;
}
} // namespace

// 语音分区在「快捷键」页上，八种触发方式都在，选一个写 voice_input.hotkey_mode。
TEST_CASE(shortcut_page_has_voice_section_with_eight_modes)
{
    auto &scene = ShortcutScene::Create();
    scene.Snapshot(voice_page_test::DefaultVoice(), "mouse_middle_toggle", "");
    REQUIRE(scene.LabelContaining(L"语音输入"));
    for (const std::wstring &label : VoiceModeLabels())
        REQUIRE(FindRadio(scene, label) != nullptr);

    // 选「按 Ctrl + F9 开始」写入对应取值。
    auto *radio = FindRadio(scene, L"按 Ctrl + F9 开始，再按一次结束");
    REQUIRE(radio != nullptr);
    scene.sent.clear();
    const auto rect = radio->GetBounds();
    scene.harness.Click(rect.x + 14.0f, rect.y + rect.height * 0.5f);
    REQUIRE(scene.ConfigWritten("voice_input.hotkey_mode", std::string("ctrl_f9")));
}

// 录键框只在自定义方式下出现；预设方式下不显示。录键框里的说明文字（recorder-only）作为判据，
// 不用「自定义快捷键」（它也出现在分区标题说明里）。录键按钮上显示的组合键是 RecordButton（非 Label），
// 由 test_voice_hotkey_chord 的 DisplayLabel 覆盖，这里只看录键框显隐与未设置提示。
TEST_CASE(shortcut_page_recorder_only_for_custom_modes)
{
    auto &scene = ShortcutScene::Create();
    scene.Snapshot(voice_page_test::DefaultVoice(), "mouse_middle_toggle", "");
    REQUIRE(!scene.LabelContaining(L"至少一个修饰键"));

    scene.Snapshot(voice_page_test::DefaultVoice(), "custom_toggle", "Ctrl+Shift+KeyK");
    REQUIRE(scene.LabelContaining(L"至少一个修饰键"));
    // 已录快捷键：不提示「还没有设置快捷键」。
    REQUIRE(!scene.LabelContaining(L"还没有设置快捷键"));
}

// 选了自定义方式但还没录键：明确提示「还没有设置快捷键」。
TEST_CASE(shortcut_page_unset_custom_chord_warns)
{
    auto &scene = ShortcutScene::Create();
    scene.Snapshot(voice_page_test::DefaultVoice(), "custom_hold", "");
    REQUIRE(scene.LabelContaining(L"至少一个修饰键"));
    REQUIRE(scene.LabelContaining(L"还没有设置快捷键"));
}
