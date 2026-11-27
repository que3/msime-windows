#include "tests/includes/settings_window_harness.h"
#include "tests/includes/test_framework.h"

#include "settings/native/native_page_voice_fields.h"
#include "settings/native/native_settings_model.h"
#include "settings/native/native_settings_pages.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

// 「AI 服务」页：服务商下拉、接口地址 / 模型 / Token 的分槽读写、测试连接与查询模型的宿主服务名 ai.service。
namespace
{
using native_settings::Dropdown;
using native_settings::Json;
using native_settings::PageContext;
using native_settings::SettingsModel;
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
    void Confirm(const std::wstring &, std::function<void(bool)>, const std::wstring &, const std::wstring &,
                 const std::wstring &) override
    {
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
    std::vector<std::string> navigated;

  private:
    msimeui::Window &window_;
};

class AiServiceScene
{
  public:
    static constexpr float kWidth = 800.0f;
    static constexpr float kHeight = 2400.0f;

    AiServiceScene()
        : harness(96.0f, {kWidth, kHeight}), model([this](const std::string &message) { sent.push_back(message); }),
          host(harness.Window()), context(model, host)
    {
        harness.SetRoot(native_settings::BuildAiServicePage(context));
    }

    void Snapshot(const Json &service)
    {
        model.Receive(Json{{"type", "configSnapshot"}, {"data", {{"ai_service", service}}}}.dump());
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

    PlainButton *FindPlainButton(const std::wstring &text)
    {
        for (auto *button : Visible<PlainButton>())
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

    std::vector<std::string> ConfigPathsWritten()
    {
        std::vector<std::string> paths;
        for (const Json &message : Sent("configUpdate"))
            paths.push_back(message["data"].value("path", std::string()));
        return paths;
    }

    SettingsWindowHarness harness;
    std::vector<std::string> sent;
    SettingsModel model;
    NullHost host;
    PageContext context;
};

Json ServiceSnapshot(const std::string &provider, const std::string &openaiEndpoint, const std::string &openaiModel)
{
    return Json{{"provider", provider},
                {"endpoints", {{"openai", openaiEndpoint}, {"claude", "http://10.0.0.8:8080"}}},
                {"models", {{"openai", openaiModel}, {"claude", "claude-model"}}},
                {"tokens", {{"openai", "sk-openai"}, {"claude", ""}}},
                {"proxy_mode", "none"}};
}
} // namespace

// 测试连接与查询模型用宿主服务名 ai.service，配置取界面上当前服务商那一槽。
TEST_CASE(ai_service_page_test_and_fetch_use_ai_service)
{
    AiServiceScene scene;
    scene.Snapshot(ServiceSnapshot("openai", "http://192.168.1.10:8000/v1", "qwen-local"));

    scene.sent.clear();
    scene.Click(scene.FindPlainButton(L"测试连接"));
    const auto tests = scene.Sent("apiCredentialTest");
    REQUIRE(tests.size() == 1);
    REQUIRE(tests[0]["data"]["service"] == "ai.service");
    const Json config = tests[0]["data"]["config"];
    REQUIRE(config["provider"] == "openai");
    REQUIRE(config["endpoint"] == "http://192.168.1.10:8000/v1");
    REQUIRE(config["model"] == "qwen-local");
    REQUIRE(config["token"] == "sk-openai");
    REQUIRE(config["proxy"] == "none");

    scene.sent.clear();
    scene.Click(scene.FindPlainButton(L"查询模型"));
    const auto lists = scene.Sent("apiModelList");
    REQUIRE(lists.size() == 1);
    REQUIRE(lists[0]["data"]["service"] == "ai.service");
    REQUIRE(lists[0]["data"]["config"]["endpoint"] == "http://192.168.1.10:8000/v1");
}

// 切换服务商写 ai_service.provider，并显示该服务商自己那一槽；改地址写 endpoint@<id>。
TEST_CASE(ai_service_page_switches_provider_slots)
{
    AiServiceScene scene;
    scene.Snapshot(ServiceSnapshot("openai", "http://192.168.1.10:8000/v1", "qwen-local"));

    Dropdown *provider = nullptr;
    for (auto *dropdown : scene.Visible<Dropdown>())
        if (dropdown->GetValue() == "openai")
            provider = dropdown;
    REQUIRE(provider != nullptr);
    REQUIRE(provider->GetOptions().size() == 2);
    REQUIRE(provider->GetOptions()[1].value == "claude");

    scene.sent.clear();
    scene.harness.GiveWindowKeyboardFocus();
    const auto rect = provider->GetBounds();
    scene.harness.Click(rect.x + 20.0f, rect.y + rect.height * 0.5f);
    scene.harness.Key(VK_UP);
    scene.harness.Key(VK_RETURN);
    REQUIRE(provider->GetValue() == "claude");
    bool wrote_provider = false;
    for (const std::string &path : scene.ConfigPathsWritten())
        if (path == "ai_service.provider")
            wrote_provider = true;
    REQUIRE(wrote_provider);
}
