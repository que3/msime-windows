#include "tests/includes/settings_window_harness.h"
#include "tests/includes/test_framework.h"

#include "settings/native/native_page_meeting.h"
#include "settings/native/native_page_voice_fields.h"
#include "settings/native/native_settings_controls.h"
#include "settings/native/native_settings_model.h"
#include "settings/native/native_settings_pages.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

// 会议纪要设置页：模型列表（跟随行 + 只列合格模型）、目录「跟随 / 自定」、说话人模型、AI 总结提示词、
// 保存位置、以及到语音 / AI 服务 / 快捷键页的跳转。页面只读 meeting_minutes.* 快照，发 meetingAsr* /
// meetingSpeaker* / meetingOutputDir* 请求，宿主行为用假模型记消息。
namespace
{
using native_settings::Button;
using native_settings::Json;
using native_settings::Label;
using native_settings::PageContext;
using native_settings::RadioOption;
using native_settings::SettingsModel;
using native_settings::ToggleSwitch;
using native_settings::VisualPtr;
using native_settings::voice_fields::InputBox;
using native_settings::voice_fields::PlainButton;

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
    void ShowModal(VisualPtr, std::function<void()>) override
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

Json MeetingCatalog()
{
    // 宿主只下发合格模型（Fun-ASR-Nano 不在内），advantage 是 MeetingModelHelp 的整段文案。
    return Json::array(
        {Json{{"id", "x-asr-zh-en-offline"},
              {"title", "中英整句（X-ASR）"},
              {"advantage", "说完一句出一句，带标点。一小时的会议大约 2 分钟识别完。这个模型本身不区分说话人。"},
              {"sizeHint", "约 137 MB"},
              {"memoryHint", "约 0.6 GB"},
              {"url", "https://github.com/example/offline.tar.bz2"},
              {"needsVad", true},
              {"custom", false}},
         Json{{"id", "paraformer-zh-small"},
              {"title", "轻量（Paraformer）"},
              {"advantage", "体积最小、下载最快。一小时的会议不到 1 分钟识别完。这个模型本身不区分说话人。"},
              {"sizeHint", "约 78 MB"},
              {"memoryHint", "约 0.3 GB"},
              {"url", "https://github.com/example/paraformer.tar.bz2"},
              {"needsVad", true},
              {"custom", false}}});
}

Json Status(const std::string &state, bool installed = false, int progress = 0)
{
    return Json{{"state", state}, {"progress", progress}, {"error", ""}, {"detail", ""}, {"modelInstalled", installed}};
}

Json DefaultMeeting()
{
    return Json{
        {"capture_sources", "both"},
        {"model_dir", ""},
        {"model", ""},
        {"speaker_separation", true},
        {"transcribe_while_recording", true},
        {"ai_summary", false},
        {"summary_model", ""},
        {"summary_prompt", ""},
        {"summary_default_prompt", "你是会议纪要助手。下面是一场会议的逐字转写……"},
        {"output_dir", ""},
        {"default_output_dir", "C:\\Users\\me\\Documents\\水杉会议纪要"},
        {"file_format", "txt"},
        {"keep_audio", false},
        {"hotkey", ""},
        {"local_asr_busy", false},
        {"local_asr_catalog", MeetingCatalog()},
        {"local_asr_runtime_url", "https://github.com/example/runtime.tar.bz2"},
        {"local_asr_vad_url", "https://github.com/example/silero_vad.onnx"},
        {"local_asr_dir", {{"path", "C:\\数据\\models\\voice-asr"}, {"isDefault", true}, {"writable", true}}},
        {"local_asr_status", {{"x-asr-zh-en-offline", Status("absent")}, {"paraformer-zh-small", Status("absent")}}},
        {"model_resolution",
         {{"follow_label", "跟随语音输入（当前：中英整句（X-ASR））"},
          {"note", "跟随语音输入（当前：中英整句（X-ASR））"},
          {"error", ""},
          {"fell_back", false},
          {"following_model", true},
          {"speaker_available", false}}},
        {"speaker", {{"state", "absent"}, {"progress", 0}, {"error", ""}, {"modelInstalled", false}}}};
}

Json DefaultAiService()
{
    return Json{{"provider", "openai"},
                {"endpoints", {{"openai", ""}, {"claude", ""}}},
                {"models", {{"openai", ""}, {"claude", ""}}},
                {"tokens", {{"openai", ""}, {"claude", ""}}},
                {"proxy_mode", "none"}};
}

class MeetingScene
{
  public:
    static constexpr float kWidth = 800.0f;
    static constexpr float kHeight = 4800.0f;

    MeetingScene()
        : harness(96.0f, {kWidth, kHeight}), model([this](const std::string &message) { sent.push_back(message); }),
          host(harness.Window()), context(model, host)
    {
        native_settings::MeetingPageOptions options;
        options.onScreen = [this]() { return onScreen; };
        options.statusPollMs = 60000;
        options.tipHoverDelayMs = 0;
        harness.SetRoot(native_settings::BuildMeetingPage(context, options));
    }

    void Snapshot(const Json &meeting)
    {
        model.Receive(Json{{"type", "configSnapshot"},
                           {"data", {{"meeting_minutes", meeting}, {"ai_service", DefaultAiService()}}}}
                          .dump());
        harness.Layout();
    }

    void Snapshot(const Json &meeting, const Json &aiService)
    {
        model.Receive(
            Json{{"type", "configSnapshot"}, {"data", {{"meeting_minutes", meeting}, {"ai_service", aiService}}}}
                .dump());
        harness.Layout();
    }

    void Receive(const Json &message)
    {
        model.Receive(message.dump());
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
        for (auto *label : Visible<Label>())
            if (label->GetText().find(part) != std::wstring::npos)
                return true;
        return false;
    }

    std::vector<Button *> Buttons(const std::wstring &text)
    {
        std::vector<Button *> found;
        for (auto *button : Visible<Button>())
            if (button->Text() == text)
                found.push_back(button);
        return found;
    }

    PlainButton *FindPlainButton(const std::wstring &text)
    {
        for (auto *button : Visible<PlainButton>())
            if (button->Text() == text)
                return button;
        return nullptr;
    }

    RadioOption *FindRadio(const std::wstring &textPart)
    {
        for (auto *radio : Visible<RadioOption>())
            if (radio->GetText().find(textPart) != std::wstring::npos)
                return radio;
        return nullptr;
    }

    void Click(const msimeui::Visual *visual)
    {
        REQUIRE(visual != nullptr);
        const auto rect = visual->GetBounds();
        harness.Click(rect.x + rect.width * 0.5f, rect.y + rect.height * 0.5f);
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

    float width = kWidth;
    bool onScreen = true;
    SettingsWindowHarness harness;
    std::vector<std::string> sent;
    SettingsModel model;
    NullHost host;
    PageContext context;
};
} // namespace

// 页面能构建、显示时向宿主要一遍磁盘状态；模型列表是「跟随行 + 只列合格模型」，Fun-ASR 的说明在列表下方。
TEST_CASE(meeting_page_builds_and_lists_eligible_models)
{
    MeetingScene scene;
    REQUIRE(scene.Sent("meetingAsrModelStatusRequest").size() == 1);
    scene.Snapshot(DefaultMeeting());

    // 跟随行在最前，文字来自 model_resolution.follow_label。
    REQUIRE(scene.FindRadio(L"跟随语音输入（当前：中英整句") != nullptr);
    // 两个合格模型都列出来；Fun-ASR 没有，只有列表下方那行说明。
    REQUIRE(scene.FindRadio(L"中英整句（X-ASR）") != nullptr);
    REQUIRE(scene.FindRadio(L"轻量（Paraformer）") != nullptr);
    REQUIRE(scene.FindRadio(L"Fun-ASR") == nullptr);
    REQUIRE(scene.LabelContaining(L"Fun-ASR-Nano"));
    // 两个模型都没装：各有「下载」「导入…」，没有可删的。
    REQUIRE(scene.Buttons(L"下载").size() >= 2);
    scene.onScreen = false;
}

// 跟随 vs 自定：选一个模型写 meeting_minutes.model，选「跟随语音输入」写空串。
TEST_CASE(meeting_page_select_model_vs_follow)
{
    MeetingScene scene;
    scene.Snapshot(DefaultMeeting());

    scene.sent.clear();
    scene.Click(scene.FindRadio(L"轻量（Paraformer）"));
    REQUIRE(scene.ConfigWritten("meeting_minutes.model", "paraformer-zh-small"));

    scene.sent.clear();
    scene.Click(scene.FindRadio(L"跟随语音输入"));
    REQUIRE(scene.ConfigWritten("meeting_minutes.model", ""));
    scene.onScreen = false;
}

// 目录行：跟随时标「跟随语音输入」、可「更改…」；点「更改…」发 meetingAsrModelDirectoryRequest。
TEST_CASE(meeting_page_directory_follows_voice_and_can_override)
{
    MeetingScene scene;
    scene.Snapshot(DefaultMeeting());
    REQUIRE(scene.LabelContaining(L"跟随语音输入"));
    REQUIRE(scene.LabelContaining(L"C:\\数据\\models\\voice-asr"));
    // 跟随时没有「恢复跟随语音输入」。
    REQUIRE(scene.Buttons(L"恢复跟随语音输入").empty());

    scene.sent.clear();
    REQUIRE(!scene.Buttons(L"更改…").empty());
    scene.Click(scene.Buttons(L"更改…")[0]);
    const auto requests = scene.Sent("meetingAsrModelDirectoryRequest");
    REQUIRE(requests.size() == 1);
    REQUIRE(requests[0]["data"]["action"] == "choose");

    // 自定目录后：显示路径、「恢复跟随语音输入」出现。
    Json meeting = DefaultMeeting();
    meeting["model_dir"] = "D:\\会议 模型";
    meeting["local_asr_dir"] = {{"path", "D:\\会议 模型"}, {"isDefault", false}, {"writable", true}};
    scene.Snapshot(meeting);
    REQUIRE(scene.LabelContaining(L"D:\\会议 模型"));
    REQUIRE(!scene.Buttons(L"恢复跟随语音输入").empty());
    scene.onScreen = false;
}

// 说话人模型行：下载按钮发 meetingSpeakerModelDownload；提示里讲清它是干什么的。
TEST_CASE(meeting_page_speaker_model_row)
{
    MeetingScene scene;
    scene.Snapshot(DefaultMeeting());
    REQUIRE(scene.LabelContaining(L"说话人模型"));
    REQUIRE(scene.LabelContaining(L"未安装（约 35 MB）"));

    scene.sent.clear();
    // 说话人模型行的「下载」是页面里最后一个「下载」（在模型列表之后）。
    auto downloads = scene.Buttons(L"下载");
    REQUIRE(!downloads.empty());
    scene.Click(downloads.back());
    REQUIRE(scene.Sent("meetingSpeakerModelDownload").size() == 1);
    scene.onScreen = false;
}

// AI 总结：开关打开但没填 AI 服务时提示；提示词显示内置默认，「恢复默认」清空 summary_prompt；
// 链接跳到 AI 服务 / 语音 / 快捷键页。
TEST_CASE(meeting_page_ai_summary_and_links)
{
    MeetingScene scene;
    Json meeting = DefaultMeeting();
    meeting["ai_summary"] = true;
    scene.Snapshot(meeting); // AI 服务为空
    REQUIRE(scene.LabelContaining(L"还没有填写「AI 服务」"));

    // 提示词编辑框显示内置默认。
    bool defaultShown = false;
    for (auto *input : scene.Visible<InputBox>())
        if (input->GetText().find(L"你是会议纪要助手") != std::wstring::npos)
            defaultShown = true;
    REQUIRE(defaultShown);

    // 「恢复默认」清空 summary_prompt（空 = 用内置默认）。
    scene.sent.clear();
    scene.Click(scene.FindPlainButton(L"恢复默认"));
    REQUIRE(scene.ConfigWritten("meeting_minutes.summary_prompt", ""));

    // 跳转链接。
    scene.host.navigated.clear();
    for (auto *label : scene.Visible<Label>())
    {
        if (label->GetText().find(L"AI 服务") != std::wstring::npos &&
            label->GetText().find(L"点这里前往") != std::wstring::npos)
        {
            scene.Click(label);
            break;
        }
    }
    REQUIRE(std::find(scene.host.navigated.begin(), scene.host.navigated.end(), "ai-service") !=
            scene.host.navigated.end());
    scene.onScreen = false;
}

// 录制内容的「录音设备」说明跳语音页；快捷键一节跳快捷键页。
TEST_CASE(meeting_page_jump_links_to_voice_and_shortcut)
{
    MeetingScene scene;
    scene.Snapshot(DefaultMeeting());
    scene.host.navigated.clear();
    for (auto *label : scene.Visible<Label>())
        if (label->GetText().find(L"录音设备") != std::wstring::npos)
        {
            scene.Click(label);
            break;
        }
    REQUIRE(std::find(scene.host.navigated.begin(), scene.host.navigated.end(), "voice") != scene.host.navigated.end());

    scene.host.navigated.clear();
    for (auto *label : scene.Visible<Label>())
        if (label->GetText().find(L"快捷键」页设置") != std::wstring::npos)
        {
            scene.Click(label);
            break;
        }
    REQUIRE(std::find(scene.host.navigated.begin(), scene.host.navigated.end(), "shortcut") !=
            scene.host.navigated.end());
    scene.onScreen = false;
}
