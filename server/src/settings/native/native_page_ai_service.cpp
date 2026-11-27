#include "settings/native/native_page_voice_fields.h"
#include "settings/native/native_page_model_combo.h"

#include "ai/chat_protocol.h"

#include "msimeui/DeviceResources.h"
#include "msimeui/Window.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

// 「AI 服务」页：语音润色与会议纪要总结共用的一套对话接口配置（[ai_service] 段）。AI 联想另有自己的
// 设置页（联想要又小又快的模型，取舍不同）。服务商只有 OpenAI 兼容和 Claude 两种，接口地址、模型、
// Token 全部由用户填写，页面不带任何默认地址；不填就不会联网。控件直接复用语音页/AI 联想页的那一套。
namespace native_settings
{
using namespace voice_fields;

namespace
{
std::shared_ptr<InputBox> GridInput(bool token = false)
{
    InputBox::Options options;
    options.height = 40.0f;
    if (token)
    {
        options.font = MonospaceStyle();
        options.letterSpacing = MonospaceTokenSpacing();
        options.password = true;
        options.reveal = true;
    }
    return std::make_shared<InputBox>(options);
}

std::shared_ptr<Dropdown> GridDropdown(std::vector<DropdownOption> options)
{
    Dropdown::Options settings;
    settings.weight = DWRITE_FONT_WEIGHT_MEDIUM;
    auto dropdown = std::make_shared<Dropdown>(std::move(options), settings);
    dropdown->SetHeight(40.0f);
    return dropdown;
}

std::string Trimmed(const std::string &text)
{
    return Narrow(Trim(Widen(text)));
}

struct AiServicePage : std::enable_shared_from_this<AiServicePage>
{
    explicit AiServicePage(PageContext &context) : context(context)
    {
    }

    PageContext &context;
    int localWrites = 0;

    std::string provider = ChatProtocol::kProviderOpenAi;

    std::shared_ptr<Dropdown> providerDropdown;
    std::shared_ptr<ModelCombo> model;
    std::shared_ptr<InputBox> endpoint;
    std::shared_ptr<InputBox> token;
    std::shared_ptr<PlainButton> fetchButton;
    std::shared_ptr<StatusText> testStatus;
    std::shared_ptr<StatusText> fetchStatus;
    std::unique_ptr<CredentialTest> test;
    std::string pendingFetch;
    Json feedbackConfig;

    void Write(const std::string &path, Json value)
    {
        ++localWrites;
        context.model.Update(path, std::move(value));
        --localWrites;
    }

    // 接口地址、模型、Token 按服务商分槽保存。写的时候用 `<字段>@<服务商>` 指明目标，页面不必知道
    // 后端此刻的活动服务商是哪一个。
    void WriteProviderValue(const std::string &field, const std::string &value)
    {
        ++localWrites;
        context.model.Update("ai_service." + field + "@" + provider, value);
        --localWrites;
    }

    // 「测试连接」和「查询模型」共用的请求配置，字段含义见 settings/api_credential_test.h。
    Json CurrentConfig() const
    {
        std::string proxyMode = "none";
        if (const Json *stored = context.model.Find("ai_service.proxy_mode"); stored && stored->is_string())
            proxyMode = stored->get<std::string>();
        return Json{{"provider", provider},
                    {"endpoint", Trimmed(Narrow(endpoint->GetText()))},
                    {"model", Trimmed(Narrow(model->Input()->GetText()))},
                    {"token", Trimmed(Narrow(token->GetText()))},
                    // 测试连接 / 查询模型按当前的每功能代理选择走（none 直连 | global 跟随全局）。
                    {"proxy", proxyMode}};
    }

    // 当前服务商在快照里的一个槽位值（`ai_service.<字段>s` 以服务商 id 为键）。
    std::string Slot(const char *map) const
    {
        const Json *slots = context.model.Find(std::string("ai_service.") + map);
        if (!slots || !slots->is_object())
            return {};
        const auto found = slots->find(provider);
        return found != slots->end() && found->is_string() ? Trimmed(found->get<std::string>()) : std::string();
    }

    void ApplyProviderFields()
    {
        endpoint->SetText(Widen(Slot("endpoints")));
        endpoint->SetPlaceholder(AiEndpointPlaceholder(provider));
        model->Input()->SetText(Widen(Slot("models")));
        model->Input()->SetPlaceholder(AiModelPlaceholder());
        token->SetText(Widen(Slot("tokens")));
    }

    void ClearFeedback(bool clearModels = true)
    {
        test->Reset();
        pendingFetch.clear();
        fetchButton->SetDisabled(false);
        fetchButton->SetText(L"查询模型");
        if (clearModels)
            model->SetModels({});
        fetchStatus->Clear();
        feedbackConfig = CurrentConfig();
    }

    void SwitchProvider(const std::string &next)
    {
        if (next == provider)
            return;
        provider = next;
        Write("ai_service.provider", provider);
        providerDropdown->SetValue(provider);
        ApplyProviderFields();
        ClearFeedback();
    }

    void Fetch()
    {
        if (!pendingFetch.empty())
            return;
        if (Trimmed(Narrow(endpoint->GetText())).empty())
        {
            fetchStatus->Set(L"请先填写接口地址。", "error");
            return;
        }
        pendingFetch = context.model.NewRequestId("models");
        fetchButton->SetDisabled(true);
        fetchButton->SetText(L"查询中…");
        fetchStatus->Set(L"正在向接口查询模型列表…", "pending");
        context.model.Post("apiModelList",
                           Json{{"requestId", pendingFetch}, {"service", "ai.service"}, {"config", CurrentConfig()}});
    }

    void OnModels(const Json &message)
    {
        if (pendingFetch.empty() || message.value("requestId", std::string()) != pendingFetch)
            return;
        pendingFetch.clear();
        fetchButton->SetDisabled(false);
        fetchButton->SetText(L"查询模型");
        if (!message.value("ok", false))
        {
            fetchStatus->Set(Widen(message.value("message", std::string())), "error");
            return;
        }
        std::vector<std::wstring> names;
        if (message.contains("models") && message["models"].is_array())
        {
            for (const auto &item : message["models"])
            {
                if (item.is_string() && !Trim(Widen(item.get<std::string>())).empty())
                    names.push_back(Widen(item.get<std::string>()));
            }
        }
        model->SetModels(names);
        if (names.empty())
        {
            const std::string text = message.value("message", std::string());
            fetchStatus->Set(text.empty() ? L"接口没有返回可用模型，请直接填写模型名。" : Widen(text), "error");
            return;
        }
        fetchStatus->Set(L"获取到 " + std::to_wstring(names.size()) + L" 个模型", "success");
        model->Open();
    }

    void Sync()
    {
        if (localWrites > 0)
            return;
        if (!providerDropdown || !endpoint || !model || !token)
            return;
        const SettingsModel &m = context.model;
        provider = ChatProtocol::NormalizeProvider(m.GetString("ai_service.provider", ChatProtocol::kProviderOpenAi));
        providerDropdown->SetValue(provider);
        ApplyProviderFields();
        const Json config = CurrentConfig();
        if (feedbackConfig != config)
            ClearFeedback();
        feedbackConfig = config;
    }

    VisualPtr BuildProviderSection()
    {
        auto column = std::make_shared<Column>(0.0f);
        auto grid = std::make_shared<FormGrid>();
        std::vector<DropdownOption> providerOptions;
        for (const auto &[id, name] : AiProviderChoices())
            providerOptions.push_back({name, id});
        providerDropdown = GridDropdown(std::move(providerOptions));
        providerDropdown->SetValue(provider);
        providerDropdown->SetOnChanged([this](size_t, const DropdownOption &option) { SwitchProvider(option.value); });
        grid->Add(std::make_shared<Field>(L"服务提供商", providerDropdown));

        // 地址排在模型前面，因为「查询模型」要先有地址。
        endpoint = GridInput();
        endpoint->SetPlaceholder(AiEndpointPlaceholder(provider));
        endpoint->SetOnEdited([this](const std::wstring &) { ClearFeedback(); });
        endpoint->SetOnCommit(
            [this](const std::wstring &text) { WriteProviderValue("endpoint", Trimmed(Narrow(text))); });
        auto endpointField = std::make_shared<Field>(L"接口地址（必填）", endpoint);
        endpointField->Add(MakeDescription(L"必填，可以是内网或本机地址。只填到主机或 /v1 时会自动补全路径；"
                                           L"这个地址会收到要润色或总结的文本和 Token，只填你信任的服务。"));
        grid->Add(endpointField, true);

        model = std::make_shared<ModelCombo>();
        model->SetOnPicked([this](const std::wstring &value) {
            WriteProviderValue("model", Narrow(value));
            ClearFeedback(false);
        });
        model->SetOnFetch([this]() { Fetch(); });
        model->Input()->SetPlaceholder(AiModelPlaceholder());
        model->Input()->SetOnEdited([this](const std::wstring &) { ClearFeedback(false); });
        model->Input()->SetOnCommit(
            [this](const std::wstring &text) { WriteProviderValue("model", Trimmed(Narrow(text))); });
        fetchButton = std::make_shared<PlainButton>(L"查询模型", ModelFetchButtonStyle());
        fetchButton->SetOnClick([this]() { Fetch(); });
        auto modelRow = std::make_shared<Row>(8.0f);
        modelRow->SetAlign(Row::Align::Stretch);
        modelRow->Add(model, 1.0f);
        modelRow->Add(fetchButton);
        auto testButton = std::make_shared<PlainButton>(L"测试连接", CredentialButtonStyle());
        testStatus = std::make_shared<StatusText>();
        fetchStatus = std::make_shared<StatusText>();
        auto modelField = std::make_shared<Field>(L"模型", modelRow);
        modelField->Add(fetchStatus);
        auto actions = std::make_shared<Row>(10.0f);
        actions->SetMargin({0.0f, 7.0f, 0.0f, 0.0f});
        actions->Add(testButton);
        actions->Add(testStatus, 1.0f);
        modelField->Add(actions);
        grid->Add(modelField, true);
        test = std::make_unique<CredentialTest>(
            context, testButton, testStatus, []() { return std::string("ai.service"); },
            [this]() { return CurrentConfig(); });
        context.OnMessage("apiModelListResult", [weak = weak_from_this()](const Json &message) {
            if (auto page = weak.lock())
                page->OnModels(message);
        });

        token = GridInput(true);
        token->SetPlaceholder(L"可留空");
        token->SetOnEdited([this](const std::wstring &) { ClearFeedback(); });
        token->SetOnCommit([this](const std::wstring &text) { WriteProviderValue("token", Trimmed(Narrow(text))); });
        auto tokenField = std::make_shared<Field>(L"Token（不需要鉴权的服务可以留空）", token);
        grid->Add(tokenField, true);

        // 单独的代理选择，与「高级 → 网络代理」的全局设置分开：默认直连，这样内网或本机的接口不会被系统
        // 代理挡住，也不影响检查更新等其他功能的代理设置。
        auto proxyMode =
            BindDropdown(context, "ai_service.proxy_mode",
                         Options({{"none", L"不使用代理（直连）"}, {"global", L"跟随「高级 → 网络代理」的设置"}}));
        proxyMode->SetHeight(40.0f);
        auto proxyField = std::make_shared<Field>(L"网络代理", proxyMode);
        proxyField->Add(MakeDescription(
            L"这里的选择只管语音润色和会议纪要总结的请求（含测试连接、查询模型），优先于「高级 → 网络代理」："
            L"选「直连」就一定直连，忽略系统 / 自定义 / 环境变量里的代理；选「跟随…」才走「高级 → 网络代理」。"
            L"模型下载、检查更新、数据同步仍按「高级 → 网络代理」。内网或本机的接口通常要直连。"));
        grid->Add(proxyField, true);

        column->Add(grid);
        return column;
    }

    VisualPtr BuildUsageSection()
    {
        auto column = std::make_shared<Column>(0.0f);
        auto heading = MakeTitle(L"使用这个接口的功能");
        heading->SetMargin({0.0f, 0.0f, 0.0f, 12.0f});
        column->Add(heading);

        TextStyle linkStyle = BodyStyle();
        linkStyle.wrap = true;
        auto polishLink =
            std::make_shared<Label>(L"语音润色（在「语音输入」页打开开关、设置提示词）", linkStyle, TextRole::Accent);
        IndexSettingTitle(polishLink, L"语音润色");
        polishLink->SetOnClick([this]() { context.host.NavigateTo("voice"); });
        column->Add(polishLink);

        auto meetingLink = std::make_shared<Label>(L"会议纪要总结（在「会议纪要」页打开开关、设置提示词）", linkStyle,
                                                   TextRole::Accent);
        IndexSettingTitle(meetingLink, L"会议纪要总结");
        meetingLink->SetMargin({0.0f, 6.0f, 0.0f, 0.0f});
        meetingLink->SetOnClick([this]() { context.host.NavigateTo("meeting-minutes"); });
        column->Add(meetingLink);
        return column;
    }

    VisualPtr Build()
    {
        PageBuilder page(L"AI 服务");

        {
            auto column = std::make_shared<Column>(0.0f);
            auto heading = MakeTitle(L"AI 服务");
            heading->SetMargin({0.0f, 0.0f, 0.0f, 12.0f});
            column->Add(heading);
            column->Add(MakeDescription(
                L"「语音润色」和「会议纪要总结」共用这里的对话接口：只连你填写的地址，内网地址也可以，不填就不会联网。"
                L"接口地址、模型和 Token 都由你填写，输入法不内置任何地址；两种服务商各存一组，切换不会互相覆盖。"
                L"AI 联想另有自己的设置页（联想要又小又快的模型，和润色、总结的取舍不同）。"));
            page.AddSection(column);
        }

        page.AddSection(BuildProviderSection());
        page.AddSection(BuildUsageSection());

        context.OnConfig([weak = weak_from_this()]() {
            if (auto page = weak.lock())
                page->Sync();
        });
        feedbackConfig = CurrentConfig();
        return page.Build();
    }
};

std::vector<std::shared_ptr<AiServicePage>> &KeepAlive()
{
    static std::vector<std::shared_ptr<AiServicePage>> pages;
    return pages;
}
} // namespace

VisualPtr BuildAiServicePage(PageContext &context)
{
    auto page = std::make_shared<AiServicePage>(context);
    KeepAlive().push_back(page);
    return page->Build();
}
} // namespace native_settings
