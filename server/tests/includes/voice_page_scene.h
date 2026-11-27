#pragma once

// 语音输入页的测试场景：真实的页面挂在一个从不显示的窗口上，宿主换成一个只记录消息的假模型。
// 页面发给宿主的消息进 `sent`，宿主的回包用 Receive 喂回去。几个语音页测试文件共用。

#include "tests/includes/settings_window_harness.h"
#include "tests/includes/test_framework.h"

#include "settings/native/native_page_voice.h"
#include "settings/native/native_page_voice_fields.h"
#include "settings/native/native_settings_model.h"
#include "settings/native/native_settings_pages.h"

#include <algorithm>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace voice_page_test
{
using native_settings::Json;

class NullHost : public native_settings::HostServices
{
  public:
    explicit NullHost(msimeui::Window &window) : window_(window)
    {
    }
    HWND Hwnd() const override
    {
        return nullptr;
    }
    msimeui::Window *Window() const override
    {
        return &window_;
    }
    void ShowToast(const std::wstring &, bool) override
    {
    }
    void Confirm(const std::wstring &message, std::function<void(bool)> done, const std::wstring &,
                 const std::wstring &, const std::wstring &) override
    {
        confirmMessage = message;
        done(true);
    }
    void ShowModal(native_settings::VisualPtr, std::function<void()>) override
    {
    }
    void CloseModal() override
    {
    }
    void NavigateTo(const std::string &pageId) override
    {
        navigated.push_back(pageId);
    }
    void ScrollIntoView(const msimeui::Visual &) override
    {
    }
    std::wstring confirmMessage;
    std::vector<std::string> navigated;

  private:
    msimeui::Window &window_;
};

// 三个模型：一个边说边出字的（不需要断句模型）、两个整句的。
inline Json Catalog()
{
    return Json::array({Json{{"id", "x-asr-zh-en-streaming"},
                             {"title", "中英流式（X-ASR）"},
                             {"description", "边说边出字"},
                             {"advantage", "边说边出字，中英文混着说也准，占内存最少"},
                             {"sizeHint", "约 134 MB"},
                             {"memoryHint", "约 0.5 GB"},
                             {"license", "Apache-2.0"},
                             {"url", "https://github.com/example/stream.tar.bz2"},
                             {"needsVad", false}},
                        Json{{"id", "sense-voice-small"},
                             {"title", "快速整句（SenseVoice）"},
                             {"description", "速度最快"},
                             {"advantage", "出字最快，还能听懂日语、韩语和粤语"},
                             {"sizeHint", "约 163 MB"},
                             {"memoryHint", "约 0.9 GB"},
                             {"license", "FunASR Model License 1.1"},
                             {"url", "https://github.com/example/sense.tar.bz2"},
                             {"needsVad", true}},
                        Json{{"id", "paraformer-zh-small"},
                             {"title", "轻量（Paraformer）"},
                             {"description", "体积最小"},
                             {"advantage", "体积最小、下载最快，适合老电脑；不带标点"},
                             {"sizeHint", "约 78 MB"},
                             {"memoryHint", "约 0.3 GB"},
                             {"license", "Apache-2.0"},
                             {"url", "https://github.com/example/paraformer.tar.bz2"},
                             {"needsVad", true}}});
}

inline Json Status(const std::string &state, bool installed = false, int progress = 0, const std::string &error = {},
                   const std::string &detail = {})
{
    return Json{
        {"state", state}, {"progress", progress}, {"error", error}, {"detail", detail}, {"modelInstalled", installed}};
}

// 宿主快照里 voice_input 一节的出厂样子；测试按需改字段再 Snapshot。
inline Json DefaultVoice()
{
    return Json{{"enabled", true},
                {"hotkey_mode", "ralt"},
                {"hotkey_hold_space_lock", true},
                {"local_asr_model", "x-asr-zh-en-streaming"},
                {"local_asr_model_dir", ""},
                {"local_asr_dir",
                 {{"path", "C:\\数据\\models\\voice-asr"},
                  {"defaultPath", "C:\\数据\\models\\voice-asr"},
                  {"isDefault", true},
                  {"writable", true}}},
                {"local_asr_busy", false},
                {"local_asr_catalog", Catalog()},
                {"local_asr_status",
                 {{"x-asr-zh-en-streaming", Status("absent")},
                  {"sense-voice-small", Status("absent")},
                  {"paraformer-zh-small", Status("absent")}}},
                {"local_asr_runtime_url", "https://github.com/example/runtime.tar.bz2"},
                {"local_asr_vad_url", "https://github.com/example/silero_vad.onnx"},
                {"polish_text", false},
                {"polish_prompt_id", "cleanup"},
                {"polish_prompt", ""},
                {"polish_prompt_custom_1", ""},
                {"polish_prompt_custom_2", ""},
                {"polish_prompt_custom_3", ""},
                {"language", "zh-cn"},
                {"start_sound", true},
                {"end_sound", true},
                {"mute_system_audio", false},
                {"stream_inline_preedit", false},
                {"commit_mode", "tsf"}};
}

// 快照里 [ai_service] 一节的出厂样子：语音润色的接口地址、模型、Token、代理都在这里（与纪要总结共用）。
inline Json DefaultAiService()
{
    return Json{{"provider", "openai"},
                {"endpoints", {{"openai", ""}, {"claude", ""}}},
                {"models", {{"openai", ""}, {"claude", ""}}},
                {"tokens", {{"openai", ""}, {"claude", ""}}},
                {"proxy_mode", "none"}};
}

inline void Pump(ULONGLONG milliseconds)
{
    const ULONGLONG deadline = GetTickCount64() + milliseconds;
    MSG message{};
    while (GetTickCount64() < deadline)
    {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        Sleep(10);
    }
}

// BuildVoicePage 让页面连同它的 context 活到进程结束，所以场景也不析构：Create 之后一直留着。
class VoicePageScene
{
  public:
    static constexpr float kWidth = 800.0f;
    static constexpr float kHeight = 4800.0f;

    // width：页面拿到的宽度（DIP）。默认相当于一个宽裕的窗口；设置窗口最窄时页面只有 350 左右。
    static VoicePageScene &Create(float dpi = 96.0f, unsigned pollMs = 2000, float width = kWidth)
    {
        return *new VoicePageScene(dpi, pollMs, width);
    }

    void Snapshot(const Json &voice)
    {
        Snapshot(voice, DefaultAiService());
    }

    void Snapshot(const Json &voice, const Json &aiService)
    {
        model.Receive(
            Json{{"type", "configSnapshot"}, {"data", {{"voice_input", voice}, {"ai_service", aiService}}}}.dump());
        harness.Layout();
    }

    void Receive(const Json &message)
    {
        model.Receive(message.dump());
        harness.Layout();
    }

    // 页面上此刻能点到的 T，包括点到的是它内部零件的情况（输入框的命中结果是它里面的文本框）。
    template <class T> std::vector<T *> Visible()
    {
        std::set<T *> found;
        for (float y = 0; y < kHeight; y += 6)
        {
            for (float x = 0; x < width; x += 6)
            {
                for (msimeui::Visual *visual = harness.VisualAt(x, y); visual; visual = visual->GetParentVisual())
                {
                    if (auto *match = dynamic_cast<T *>(visual))
                    {
                        found.insert(match);
                        break;
                    }
                }
            }
        }
        // 按从上到下、从左到右的阅读顺序，测试可以说「第一个输入框」。
        std::vector<T *> ordered(found.begin(), found.end());
        std::sort(ordered.begin(), ordered.end(), [](T *a, T *b) {
            const auto &ra = a->GetBounds();
            const auto &rb = b->GetBounds();
            return ra.y != rb.y ? ra.y < rb.y : ra.x < rb.x;
        });
        return ordered;
    }

    std::vector<std::wstring> Labels()
    {
        std::vector<std::wstring> texts;
        for (auto *label : Visible<native_settings::Label>())
            texts.push_back(label->GetText());
        return texts;
    }

    native_settings::Label *FindLabel(const std::wstring &text)
    {
        for (auto *label : Visible<native_settings::Label>())
            if (label->GetText() == text)
                return label;
        return nullptr;
    }

    bool LabelVisible(const std::wstring &text)
    {
        return FindLabel(text) != nullptr;
    }

    bool LabelContaining(const std::wstring &part)
    {
        for (const std::wstring &text : Labels())
            if (text.find(part) != std::wstring::npos)
                return true;
        return false;
    }

    std::vector<native_settings::Button *> Buttons(const std::wstring &text)
    {
        std::vector<native_settings::Button *> found;
        for (auto *button : Visible<native_settings::Button>())
            if (button->Text() == text)
                found.push_back(button);
        return found;
    }

    native_settings::Button *FindButton(const std::wstring &text)
    {
        const auto found = Buttons(text);
        return found.empty() ? nullptr : found.front();
    }

    native_settings::voice_fields::PlainButton *FindPlainButton(const std::wstring &text)
    {
        for (auto *button : Visible<native_settings::voice_fields::PlainButton>())
            if (button->Text() == text)
                return button;
        return nullptr;
    }

    void Click(const msimeui::Visual *visual)
    {
        REQUIRE(visual != nullptr);
        const auto rect = visual->GetBounds();
        harness.Click(rect.x + rect.width * 0.5f, rect.y + rect.height * 0.5f);
    }

    // 点进输入框再逐字敲进去，和用户打字走同一条路。
    void TypeInto(native_settings::voice_fields::InputBox *input, const std::wstring &text)
    {
        REQUIRE(input != nullptr);
        const auto rect = input->GetBounds();
        harness.Click(rect.x + 20.0f, rect.y + std::min(rect.height * 0.5f, 18.0f));
        harness.GiveWindowKeyboardFocus();
        for (const wchar_t ch : text)
            harness.Type(ch);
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

    std::vector<std::string> ConfigPathsWritten()
    {
        std::vector<std::string> paths;
        for (const Json &message : Sent("configUpdate"))
            paths.push_back(message["data"].value("path", std::string()));
        return paths;
    }

    // 页面发出的最后一条 voiceCorrectionsRequest（按 action 过滤），没有时返回 null。
    Json LastCorrectionsRequest(const std::string &action)
    {
        Json last;
        for (const Json &message : Sent("voiceCorrectionsRequest"))
            if (message["data"].value("action", std::string()) == action)
                last = message["data"];
        return last;
    }

    float width = kWidth;
    SettingsWindowHarness harness;
    std::vector<std::string> sent;
    native_settings::SettingsModel model;
    NullHost host;
    native_settings::PageContext context;
    // 页面问「我在不在屏幕上」时的回答；测试窗口从不显示，由测试自己说了算。
    bool onScreen = true;

  private:
    VoicePageScene(float dpi, unsigned pollMs, float pageWidth)
        : width(pageWidth), harness(dpi, {pageWidth, kHeight}),
          model([this](const std::string &message) { sent.push_back(message); }), host(harness.Window()),
          context(model, host)
    {
        native_settings::VoicePageOptions options;
        options.onScreen = [this]() { return onScreen; };
        options.statusPollMs = pollMs;
        // 悬停不等：测试里没有消息循环替延时器计时。
        options.tipHoverDelayMs = 0;
        harness.SetRoot(native_settings::BuildVoicePage(context, options));
    }
};
} // namespace voice_page_test
