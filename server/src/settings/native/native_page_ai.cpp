#include "settings/native/native_page_voice_fields.h"
#include "settings/native/native_page_model_combo.h"
#include "settings/native/native_settings_pill.h"

#include "ai/chat_protocol.h"

#include "msimeui/DeviceResources.h"
#include "msimeui/Scene.h"
#include "msimeui/Window.h"

#include <algorithm>
#include <map>

// 移植自旧网页设置页的 partials/ai-settings.html 与 modules/ai-settings.ts、
// ai-assistant-state.ts、model-fetch.ts、credential-test.ts，结构分三块：状态、服务商、提示词。
// 服务商只有 OpenAI 兼容和 Claude 两种，接口地址、模型、Token 全部由用户填写，页面不带任何默认地址。
namespace native_settings
{
using namespace voice_fields;

namespace
{
// An input in the 40px `.ai-grid` look.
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
    // `.ai-grid .dropdown-toggle`: full width and 40px tall; the menu stays right-aligned
    // and shrink-to-fit.
    Dropdown::Options settings;
    // Inside an `.ai-field`, whose font-weight: 500 the button and menu inherit.
    settings.weight = DWRITE_FONT_WEIGHT_MEDIUM;
    auto dropdown = std::make_shared<Dropdown>(std::move(options), settings);
    dropdown->SetHeight(40.0f);
    return dropdown;
}

std::string Trimmed(const std::string &text)
{
    return Narrow(Trim(Widen(text)));
}

struct AiPage : std::enable_shared_from_this<AiPage>
{
    explicit AiPage(PageContext &context) : context(context)
    {
    }

    PageContext &context;
    int localWrites = 0;

    std::string provider = ChatProtocol::kProviderOpenAi;
    std::string promptId = "custom_1";
    std::map<std::string, std::string> customPrompts = {{"custom_1", ""}, {"custom_2", ""}, {"custom_3", ""}};

    std::shared_ptr<StatusPill> pill;
    std::shared_ptr<Label> statusText;
    std::shared_ptr<Dropdown> providerDropdown;
    std::shared_ptr<ModelCombo> model;
    std::shared_ptr<InputBox> token;
    std::shared_ptr<InputBox> limit;
    std::shared_ptr<InputBox> endpoint;
    std::shared_ptr<Hideable> jsonModeField;
    std::shared_ptr<Hideable> promptSection;
    std::shared_ptr<Dropdown> promptSlot;
    std::shared_ptr<InputBox> prompt;
    std::shared_ptr<PlainButton> fetchButton;
    std::shared_ptr<StatusText> testStatus;
    std::shared_ptr<StatusText> fetchStatus;
    std::unique_ptr<CredentialTest> test;
    std::string pendingFetch;
    Json feedbackConfig;
    // 切换服务商后，配置要等宿主写盘并推回快照才算落地。这期间状态栏说「保存中」，
    // 免得「界面已经切好、后端还是旧服务商」的那几百毫秒被当成已经可用。
    bool saving = false;

    void Write(const std::string &path, Json value)
    {
        ++localWrites;
        context.model.Update(path, std::move(value));
        --localWrites;
    }

    // 接口地址、模型、Token 按服务商分槽保存。写的时候用 `<字段>@<服务商>` 指明目标，
    // 页面不必知道后端此刻的活动服务商是哪一个。
    void WriteProviderValue(const std::string &field, const std::string &value)
    {
        ++localWrites;
        context.model.Update("ai_assistant." + field + "@" + provider, value);
        --localWrites;
    }

    // 「测试连接」和「查询模型」共用的请求配置，字段含义见 settings/api_credential_test.h。
    Json CurrentConfig() const
    {
        std::string jsonMode = "auto";
        if (const Json *stored = context.model.Find("ai_assistant.json_mode"); stored && stored->is_string())
            jsonMode = stored->get<std::string>();
        // 探测复用真实联想的请求构造器，提示词、输出格式和候选数都会进请求体。少传任何一项，
        // 探测就会按默认值发请求，测的便不是用户眼前这份配置。提示词取页面本地持有的那一份：
        // 刚改完就点测试时，宿主镜像里还是旧值。空槽位传空串，宿主会换成默认提示词。
        const auto custom = customPrompts.find(promptId);
        std::string proxyMode = "none";
        if (const Json *stored = context.model.Find("ai_assistant.proxy_mode"); stored && stored->is_string())
            proxyMode = stored->get<std::string>();
        return Json{{"provider", provider},
                    {"token", Trimmed(Narrow(token->GetText()))},
                    {"endpoint", Trimmed(Narrow(endpoint->GetText()))},
                    {"model", Trimmed(Narrow(model->Input()->GetText()))},
                    {"json_mode", jsonMode},
                    // 测试连接 / 查询模型按当前的每功能代理选择走（none 直连 | global 跟随全局）。
                    {"proxy", proxyMode},
                    {"prompt", custom == customPrompts.end() ? std::string() : custom->second},
                    // 兜底与 Sync() 保持一致：快照尚未到达时 GetInt 会回 0，
                    // 那样探测和 CredentialTest 的配置快照比对会误报「配置已变更」。
                    {"candidate_limit", std::to_string(context.model.GetInt("ai_assistant.candidate_limit", 3))}};
    }

    // 当前服务商在快照里的一个槽位值（`ai_assistant.<字段>s` 以服务商 id 为键）。
    std::string Slot(const char *map) const
    {
        const Json *slots = context.model.Find(std::string("ai_assistant.") + map);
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

    // 页首摘要与各字段的可见状态都从这里推，避免两处各写一遍条件。
    void SyncLayout()
    {
        // 控件在 Build 末尾才全部就绪；OnConfig 注册时会立刻跑一次 Sync，这里统一做空指针保护。
        // response_format 是 OpenAI 的扩展字段，Claude 的 Messages API 没有，选 Claude 时不显示。
        if (jsonModeField)
            jsonModeField->SetVisible(ChatProtocol::KindOfProvider(provider) == ChatProtocol::Kind::OpenAi);
        if (promptSection)
            promptSection->SetVisible(context.model.GetBool("ai_assistant.enabled"));
        if (fetchButton)
            fetchButton->SetDisabled(!pendingFetch.empty());
        RefreshStatus();
    }

    void RefreshStatus()
    {
        if (!pill || !statusText || !endpoint || !model)
            return;
        const std::wstring name = AiProviderLabel(provider);
        const std::wstring modelText = Trim(model->Input()->GetText());
        const bool hasEndpoint =
            !ChatProtocol::NormalizeEndpoint(ChatProtocol::KindOfProvider(provider), Narrow(endpoint->GetText()))
                 .empty();
        const bool enabled = context.model.GetBool("ai_assistant.enabled");
        const bool ready = enabled && hasEndpoint && !modelText.empty();
        const std::wstring detail = saving              ? std::wstring(L"保存中")
                                    : !hasEndpoint      ? std::wstring(L"未填接口地址")
                                    : modelText.empty() ? std::wstring(L"未填模型")
                                                        : modelText;
        pill->Set(name + L" · " + detail, !saving && ready ? "success" : "pending");
        statusText->SetText(!enabled ? L"尚未启用；下面的配置保存后，打开总开关才会生效。"
                            : !hasEndpoint ? L"已打开总开关，但接口地址还没填：没有地址就不会发出任何请求。"
                            : modelText.empty()
                                ? L"已打开总开关，但模型还没填：没有模型名就不会发出任何请求。"
                                : L"已启用。每次输入完整拼音后，拼音、上文和候选数量会发给下面填的接口地址。");
    }

    void RefreshFeedback()
    {
        const bool hasTest = !testStatus->GetText().empty();
        const bool hasModels = !fetchStatus->GetText().empty();
        // Each operation keeps its own record; identical messages stay on separate rows so the
        // attribution is never lost.
        const bool twoRows = hasTest && hasModels;
        testStatus->SetDisplayPrefix(twoRows ? L"连接测试：" : L"");
        fetchStatus->SetDisplayPrefix(twoRows ? L"模型查询：" : L"");
        testStatus->SetVisible(hasTest);
        fetchStatus->SetVisible(hasModels);
        const float topPadding = twoRows ? 4.0f : 0.0f;
        if (testStatus->GetPadding().top != topPadding)
            testStatus->SetPadding({0.0f, topPadding, 0.0f, 0.0f});
    }

    void ClearModelMenu(bool clearModels = true)
    {
        pendingFetch.clear();
        fetchButton->SetDisabled(false);
        fetchButton->SetText(L"查询模型");
        if (clearModels)
            model->SetModels({});
        fetchStatus->Clear();
    }

    void ClearFeedback(bool clearModels = true)
    {
        test->Reset();
        ClearModelMenu(clearModels);
        feedbackConfig = CurrentConfig();
    }

    void SwitchProvider(const std::string &next)
    {
        if (next == provider)
            return;
        provider = next;
        Write("ai_assistant.provider", provider);
        saving = true;
        providerDropdown->SetValue(provider);
        ApplyProviderFields();
        ClearFeedback();
        SyncLayout();
    }

    void SwitchPrompt(const std::string &id)
    {
        customPrompts[promptId] = Narrow(prompt->GetText());
        Write("ai_assistant.prompt_" + promptId, customPrompts[promptId]);
        promptId = id;
        prompt->SetText(Widen(customPrompts[id]));
        ClearFeedback(false);
    }

    void Fetch()
    {
        if (!pendingFetch.empty())
            return;
        pendingFetch = context.model.NewRequestId("models");
        fetchButton->SetDisabled(true);
        fetchButton->SetText(L"获取中…");
        fetchStatus->Set(L"正在向接口查询模型列表…", "pending");
        context.model.Post("apiModelList",
                           Json{{"requestId", pendingFetch}, {"service", "ai.assistant"}, {"config", CurrentConfig()}});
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
            // 宿主的失败说明里已经带了「请直接填写模型名」。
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
        // 首帧快照可能早于控件构建完成，和 SyncLayout 一样先确认控件已就绪。
        if (!providerDropdown || !endpoint || !model || !token || !limit || !promptSlot || !prompt)
            return;
        const SettingsModel &m = context.model;
        // 快照回来了，说明上次的写入已经落地，状态栏可以显示最终结果。
        saving = false;
        provider = ChatProtocol::NormalizeProvider(m.GetString("ai_assistant.provider", ChatProtocol::kProviderOpenAi));
        providerDropdown->SetValue(provider);
        ApplyProviderFields();
        limit->SetText(std::to_wstring(m.GetInt("ai_assistant.candidate_limit", 3)));
        promptId = m.GetString("ai_assistant.prompt_id", "custom_1");
        if (customPrompts.count(promptId) == 0)
            promptId = "custom_1";
        customPrompts["custom_1"] = m.GetString("ai_assistant.prompt_custom_1");
        customPrompts["custom_2"] = m.GetString("ai_assistant.prompt_custom_2");
        customPrompts["custom_3"] = m.GetString("ai_assistant.prompt_custom_3");
        promptSlot->SetValue(promptId);
        prompt->SetText(Widen(customPrompts[promptId]));
        const Json config = CurrentConfig();
        if (feedbackConfig != config)
            ClearFeedback();
        feedbackConfig = config;
        SyncLayout();
    }

    VisualPtr BuildProviderSection()
    {
        auto column = std::make_shared<Column>(0.0f);
        auto heading = MakeTitle(L"服务商");
        heading->SetMargin({0.0f, 0.0f, 0.0f, 18.0f});
        column->Add(heading);
        auto description =
            MakeDescription(L"支持两种对话接口：OpenAI 兼容的 Chat Completions，和 Claude 的 Messages API。"
                            L"接口地址、模型和 Token 都由你填写，输入法不内置任何地址；两种服务商各存一组，"
                            L"切换不会互相覆盖。");
        description->SetMargin({0.0f, -10.0f, 0.0f, 16.0f});
        column->Add(description);

        auto grid = std::make_shared<FormGrid>();
        std::vector<DropdownOption> providerOptions;
        for (const auto &[id, name] : AiProviderChoices())
            providerOptions.push_back({name, id});
        providerDropdown = GridDropdown(std::move(providerOptions));
        providerDropdown->SetValue(provider);
        providerDropdown->SetOnChanged([this](size_t, const DropdownOption &option) { SwitchProvider(option.value); });
        grid->Add(std::make_shared<Field>(L"服务提供商", providerDropdown));

        model = std::make_shared<ModelCombo>();
        model->SetOnPicked([this](const std::wstring &value) {
            WriteProviderValue("model", Narrow(value));
            ClearFeedback(false);
            RefreshStatus();
        });
        model->SetOnFetch([this]() { Fetch(); });
        model->Input()->SetPlaceholder(AiModelPlaceholder());
        model->Input()->SetOnEdited([this](const std::wstring &) { ClearFeedback(false); });
        model->Input()->SetOnCommit([this](const std::wstring &text) {
            WriteProviderValue("model", Trimmed(Narrow(text)));
            RefreshStatus();
        });
        fetchButton = std::make_shared<PlainButton>(L"查询模型", ModelFetchButtonStyle());
        fetchButton->SetOnClick([this]() { Fetch(); });
        auto modelRow = std::make_shared<Row>(8.0f);
        modelRow->SetAlign(Row::Align::Stretch);
        modelRow->Add(model, 1.0f);
        modelRow->Add(fetchButton);
        auto testButton = std::make_shared<PlainButton>(L"测试连接", CredentialButtonStyle());
        testStatus = std::make_shared<StatusText>();
        auto actions = std::make_shared<Row>(10.0f);
        actions->Add(testButton);
        fetchStatus = std::make_shared<StatusText>();
        testStatus->SetOnChanged([this]() { RefreshFeedback(); });
        fetchStatus->SetOnChanged([this]() { RefreshFeedback(); });
        auto modelField = std::make_shared<Field>(L"模型", modelRow);
        auto tail = std::make_shared<Column>(0.0f);
        tail->Add(std::make_shared<MinHeight>(actions, 20.0f));
        auto feedbackRows = std::make_shared<Column>(0.0f);
        feedbackRows->Add(fetchStatus);
        feedbackRows->Add(testStatus);
        // Reserve one line; distinct records may expand the area to two labelled rows.
        auto feedback = std::make_shared<MinHeight>(feedbackRows, 20.0f);
        feedback->SetMargin({0.0f, 7.0f, 0.0f, 0.0f});
        tail->Add(feedback);
        modelField->Add(tail);
        grid->Add(modelField);
        test = std::make_unique<CredentialTest>(
            context, testButton, testStatus, []() { return std::string("ai.assistant"); },
            [this]() { return CurrentConfig(); });
        context.OnMessage("apiModelListResult", [weak = weak_from_this()](const Json &message) {
            if (auto page = weak.lock())
                page->OnModels(message);
        });

        endpoint = GridInput();
        endpoint->SetPlaceholder(AiEndpointPlaceholder(provider));
        endpoint->SetOnEdited([this](const std::wstring &) { ClearFeedback(); });
        endpoint->SetOnCommit([this](const std::wstring &text) {
            WriteProviderValue("endpoint", Trimmed(Narrow(text)));
            RefreshStatus();
        });
        auto endpointField = std::make_shared<Field>(L"接口地址", endpoint);
        endpointField->Add(MakeDescription(L"必填，可以是内网或本机地址。只填到主机或 /v1 时会自动补全路径；"
                                           L"这个地址会收到你的输入内容和 Token，只填你信任的服务。"));
        grid->Add(endpointField, true);

        token = GridInput(true);
        token->SetPlaceholder(L"可留空");
        token->SetOnEdited([this](const std::wstring &) { ClearFeedback(); });
        token->SetOnCommit([this](const std::wstring &text) { WriteProviderValue("token", Trimmed(Narrow(text))); });
        auto tokenField = std::make_shared<Field>(L"API Token", token);
        tokenField->Add(MakeDescription(L"接口不鉴权时留空。"));
        grid->Add(tokenField);

        limit = GridInput();
        limit->SetPlaceholder(L"1-10，默认 3");
        limit->SetOnCommit([this](const std::wstring &text) {
            int value = 3;
            try
            {
                value = std::stoi(Trimmed(Narrow(text)));
            }
            catch (...)
            {
                value = 3;
            }
            value = std::clamp(value, 1, 10);
            limit->SetText(std::to_wstring(value));
            Write("ai_assistant.candidate_limit", value);
            ClearFeedback(false);
        });
        auto limitField = std::make_shared<Field>(L"候选数量", limit);
        limitField->Add(MakeDescription(L"每次输入最多要几条建议，范围 1-10；AI 行最多显示 9 条（数字键只有 1-9）。"));
        grid->Add(limitField);

        // AI 建议显示在候选下方单独的一行里，不占候选的位置；这里选用键盘怎么选它。
        auto rowSelect = BindDropdown(context, "ai_assistant.row_select_mode",
                                      Options({{"tab", L"Tab 切换"}, {"ctrl", L"Ctrl+Enter / Ctrl+数字"}}));
        rowSelect->SetHeight(40.0f);
        auto rowSelectField = std::make_shared<Field>(L"AI 行的选择方式", rowSelect);
        rowSelectField->Add(MakeDescription(
            L"AI 建议显示在候选下方单独一行。Tab 切换：这一行出现后按 Tab 切过去，数字键、空格选词，再按 Tab 返回。"
            L"Ctrl+Enter / Ctrl+数字：直接选第一条 / 第 N 条，候选窗显示期间这两组按键归输入法。鼠标点击随时可选。"));
        grid->Add(rowSelectField);

        auto jsonMode = BindDropdown(context, "ai_assistant.json_mode",
                                     Options({{"auto", L"自动"}, {"force", L"强制 JSON"}, {"off", L"关闭"}}));
        jsonMode->SetHeight(40.0f);
        auto jsonModeColumn = std::make_shared<Field>(L"输出格式", jsonMode);
        jsonModeColumn->Add(MakeDescription(L"请求里是否带 response_format。自动与关闭都不带，由提示词约束输出；"
                                            L"确认服务支持 JSON 模式时可选强制，不支持的服务会因此拒绝请求。"));
        jsonModeField = std::make_shared<Hideable>(jsonModeColumn);
        grid->Add(jsonModeField);

        // AI 联想自己的代理选择，与「高级 → 网络代理」的全局设置分开：默认直连，这样内网或本机的接口不会
        // 被系统代理挡住，也不影响检查更新等其他功能的代理设置。
        auto proxyMode =
            BindDropdown(context, "ai_assistant.proxy_mode",
                         Options({{"none", L"不使用代理（直连）"}, {"global", L"跟随「高级 → 网络代理」的设置"}}));
        proxyMode->SetHeight(40.0f);
        auto proxyField = std::make_shared<Field>(L"网络代理", proxyMode);
        proxyField->Add(MakeDescription(
            L"这里的选择只管 AI 联想自己的请求（含测试连接、查询模型），优先于「高级 → 网络代理」："
            L"选「直连」就一定直连，忽略系统 / 自定义 / 环境变量里的代理；选「跟随…」才走「高级 → 网络代理」。"
            L"模型下载、检查更新、数据同步仍按「高级 → 网络代理」。内网或本机的接口通常要直连。"));
        grid->Add(proxyField);

        column->Add(grid);
        return column;
    }

    VisualPtr Build()
    {
        PageBuilder page(L"AI 联想");

        // 状态区：总开关、当前配置摘要、数据去向。
        {
            auto column = std::make_shared<Column>(0.0f);
            pill = std::make_shared<StatusPill>();
            std::weak_ptr<AiPage> weakPage = weak_from_this();
            auto toggle = BindToggle(context, "ai_assistant.enabled", [weakPage](bool) {
                if (auto page = weakPage.lock())
                    page->SyncLayout();
            });
            auto header = MakeRow(L"启用 AI 联想", L"关闭后不再向接口发送任何请求，已保存的配置保持不变。", toggle);
            header->SetMargin({0.0f, 0.0f, 0.0f, 14.0f});
            column->Add(header);
            auto pillRow = std::make_shared<Row>(10.0f);
            pillRow->SetAlign(Row::Align::Center);
            pillRow->Add(pill);
            column->Add(pillRow);

            TextStyle caption;
            caption.size = kFontCaption;
            statusText = std::make_shared<Label>(L"", caption, TextRole::Muted);
            statusText->SetMargin({0.0f, 10.0f, 0.0f, 0.0f});
            column->Add(statusText);

            auto privacy = MakeDescription(
                L"开启并填好接口地址后，每次输入完整拼音都会把拼音、本焦点会话最近上屏的文本（最多 1024 字节）"
                L"和候选数量发给你填的接口地址，不会发往别处。像密码、密钥的连续英文数字串会被剔除；"
                L"中文正文原样发送。宿主标记为敏感字段的输入框不发送。关闭总开关即可停止。");
            privacy->SetMargin({0.0f, 10.0f, 0.0f, 0.0f});
            column->Add(privacy);
            page.AddSection(column);
        }

        page.AddSection(BuildProviderSection());

        // 提示词：跟服务商配置分开，只在已启用时才有意义。
        {
            auto column = std::make_shared<Column>(0.0f);
            auto heading = MakeTitle(L"自定义提示词");
            heading->SetMargin({0.0f, 0.0f, 0.0f, 16.0f});
            column->Add(heading);
            Dropdown::Options slotOptions;
            slotOptions.fixedWidth = 168.0f;
            slotOptions.weight = DWRITE_FONT_WEIGHT_MEDIUM;
            promptSlot = std::make_shared<Dropdown>(
                Options({{"custom_1", L"自定义一"}, {"custom_2", L"自定义二"}, {"custom_3", L"自定义三"}}),
                slotOptions);
            promptSlot->SetOnChanged([this](size_t, const DropdownOption &option) {
                Write("ai_assistant.prompt_id", option.value);
                SwitchPrompt(option.value);
            });
            auto header = std::make_shared<Field>(L"提示词槽位", promptSlot);
            header->SetWidth(168.0f);
            header->SetHorizontalAlignment(msimeui::HorizontalAlignment::Leading);
            header->SetMargin({0.0f, 0.0f, 0.0f, 16.0f});
            column->Add(header);
            InputBox::Options promptOptions;
            TextStyle font = BodyStyle();
            font.size = kFontDefault;
            promptOptions.font = font;
            promptOptions.multiline = true;
            promptOptions.height = 200.0f;
            promptOptions.lineHeight = 1.65f;
            promptOptions.scrollbar = InputBox::Options::Scrollbar::Thin;
            prompt = std::make_shared<InputBox>(promptOptions);
            prompt->SetMargin({0.0f, 0.0f, 0.0f, 4.5f});
            prompt->SetOnCommit([this](const std::wstring &text) {
                customPrompts[promptId] = Narrow(text);
                Write("ai_assistant.prompt_" + promptId, customPrompts[promptId]);
                ClearFeedback(false);
            });
            column->Add(prompt);
            auto hint =
                MakeDescription(L"三个槽位各存一份提示词，切换只改当前生效的那一个；槽位留空时使用内置的默认提示词。"
                                L"自己写提示词时请保留输出约定 {\"candidates\":[{\"text\":\"…\"}]}。");
            hint->SetMargin({0.0f, 6.0f, 0.0f, 0.0f});
            column->Add(hint);
            promptSection = std::make_shared<Hideable>(column);
        }
        page.AddRaw(promptSection, 18.0f);

        SyncLayout();
        feedbackConfig = CurrentConfig();
        context.OnConfig([weak = weak_from_this()]() {
            if (auto page = weak.lock())
                page->Sync();
        });
        return page.Build();
    }
};

std::vector<std::shared_ptr<AiPage>> &KeepAlive()
{
    static std::vector<std::shared_ptr<AiPage>> pages;
    return pages;
}
} // namespace

VisualPtr BuildAiPage(PageContext &context)
{
    auto page = std::make_shared<AiPage>(context);
    KeepAlive().push_back(page);
    return page->Build();
}
} // namespace native_settings
