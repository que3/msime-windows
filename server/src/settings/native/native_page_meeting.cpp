#include "settings/native/native_page_meeting.h"

#include "settings/native/native_asr_model_list.h"
#include "settings/native/native_page_voice_fields.h"
#include "settings/native/native_settings_pill.h"

#include "ai/chat_protocol.h"

#include "msimeui/DeviceResources.h"
#include "msimeui/Window.h"

#include <memory>
#include <string>
#include <vector>

// 会议纪要设置页（SPEC3 §6.2）。识别模型的目录行与列表复用 AsrModelList（followMode）；本页另加录制内容、
// 说话人模型、识别时机、AI 总结、保存位置、以及到「快捷键」「AI 服务」「语音输入」页的跳转。页面不碰磁盘，
// 所有状态由宿主经 meeting_minutes.* 快照与 meetingAsr* / meetingSpeaker* / meetingOutputDir* 消息下发。
namespace native_settings
{
using namespace voice_fields;

namespace
{
std::shared_ptr<Label> Heading(std::wstring text, std::wstring searchDescription = {})
{
    auto title = MakeTitle(std::move(text), std::move(searchDescription));
    title->SetMargin({0.0f, 0.0f, 0.0f, 12.0f});
    return title;
}

std::shared_ptr<Label> SubHeading(std::wstring text, std::wstring searchDescription = {})
{
    auto title = MakeTitle(std::move(text), std::move(searchDescription));
    title->SetMargin({0.0f, 18.0f, 0.0f, 10.0f});
    return title;
}

std::shared_ptr<Label> SectionDescription(std::wstring text)
{
    auto label = MakeDescription(std::move(text));
    label->SetMargin({0.0f, -6.0f, 0.0f, 16.0f});
    return label;
}

std::shared_ptr<Label> RowText(std::wstring text, std::wstring searchDescription = {})
{
    auto label = std::make_shared<Label>(text, BodyStyle());
    IndexSettingTitle(label, std::move(text), std::move(searchDescription));
    return label;
}

VisualPtr BasicRow(VisualPtr left, VisualPtr right, float minHeight = 44.0f, float paddingY = 5.0f)
{
    auto row = std::make_shared<Row>(0.0f);
    row->SetJustify(Row::Justify::SpaceBetween);
    row->Add(std::move(left));
    if (right)
        row->Add(std::move(right));
    return std::make_shared<MinHeight>(row, minHeight, Thickness{0.0f, paddingY, 0.0f, paddingY});
}

Dropdown::Options GridDropdown()
{
    Dropdown::Options options;
    options.matchToggleWidth = true;
    options.minWidth = 0.0f;
    options.paddingRight = 12.0f;
    options.weight = DWRITE_FONT_WEIGHT_MEDIUM;
    return options;
}

// 一行可点的跳转链接。
std::shared_ptr<Label> JumpLink(PageContext &context, std::wstring text, std::string page, std::wstring searchTerms)
{
    TextStyle style = BodyStyle();
    style.wrap = true;
    auto link = std::make_shared<Label>(text, style, TextRole::Accent);
    IndexSettingTitle(link, std::move(searchTerms));
    link->SetOnClick([&context, page]() { context.host.NavigateTo(page); });
    return link;
}

// 页面根：把「被显示」「被画了一帧」告诉页面（模型状态轮询挂在这两个时机）。
class MeetingPageRoot : public msimeui::Container
{
  public:
    MeetingPageRoot(VisualPtr content, std::function<void()> onShown, std::function<void()> onRendered)
        : msimeui::Container(std::move(content)), onShown_(std::move(onShown)), onRendered_(std::move(onRendered))
    {
    }
    void Attach(msimeui::Window *window) override
    {
        msimeui::Container::Attach(window);
        if (window && onShown_)
            onShown_();
    }
    void Render(msimeui::DeviceResources &dr) override
    {
        msimeui::Container::Render(dr);
        if (onRendered_)
            onRendered_();
    }

  private:
    std::function<void()> onShown_;
    std::function<void()> onRendered_;
};

struct MeetingPage : std::enable_shared_from_this<MeetingPage>
{
    MeetingPage(PageContext &context, MeetingPageOptions options) : context(context), options(std::move(options))
    {
    }

    PageContext &context;
    MeetingPageOptions options;
    int localWrites = 0;
    std::shared_ptr<MeetingPageRoot> root;
    std::shared_ptr<AsrModelList> models;

    // 识别模型分区
    ModelNotice resolutionNote; // 跟随失效等说明（model_resolution.note / error）

    // 区分说话人
    std::shared_ptr<ToggleSwitch> speakerSwitch;
    std::shared_ptr<Label> speakerState;
    std::shared_ptr<Button> speakerDownload;
    std::shared_ptr<Button> speakerImport;
    std::shared_ptr<Button> speakerInstall;
    std::shared_ptr<Button> speakerRemove;
    std::shared_ptr<Hideable> speakerDownloadBox;
    std::shared_ptr<Hideable> speakerImportBox;
    std::shared_ptr<Hideable> speakerInstallBox;
    std::shared_ptr<Hideable> speakerRemoveBox;
    ModelNotice speakerDetail;

    // AI 总结
    std::shared_ptr<ToggleSwitch> aiSummary;
    ModelNotice aiHint;
    std::shared_ptr<InputBox> summaryModel;
    std::shared_ptr<InputBox> summaryPrompt;
    std::string summaryDefaultPrompt;

    // 保存
    std::shared_ptr<Label> outputPath;
    std::shared_ptr<StatusText> outputStatus;
    std::string pendingOutputRequest;

    void Write(const std::string &path, Json value)
    {
        ++localWrites;
        context.model.Update(path, std::move(value));
        --localWrites;
    }

    // ---- 页面显示 / 重绘：转给共用控件做磁盘状态轮询 ----
    void OnShown()
    {
        models->OnShown();
    }
    void OnRendered()
    {
        models->OnRendered();
    }

    // ---- 说话人模型 ----
    static bool IsBusyState(const std::string &state)
    {
        return state == "downloading" || state == "extracting" || state == "importing";
    }

    void SyncSpeaker()
    {
        const Json *sp = context.model.Find("meeting_minutes.speaker");
        const std::string state = sp && sp->is_object() ? sp->value("state", std::string("absent")) : "absent";
        const bool installed = sp && sp->is_object() && sp->value("modelInstalled", false);
        const bool busy = IsBusyState(state);
        const bool anyBusy = context.model.GetBool("meeting_minutes.local_asr_busy") || busy;
        std::wstring text = L"未安装（约 35 MB）";
        std::wstring detail;
        TextRole role = TextRole::Muted;
        if (state == "ready")
        {
            text = L"已安装";
            role = TextRole::Primary;
        }
        else if (state == "downloading")
        {
            text = L"下载中 " + std::to_wstring(sp->value("progress", 0)) + L"%";
            role = TextRole::Accent;
        }
        else if (state == "extracting")
        {
            text = L"解压中…";
            role = TextRole::Accent;
        }
        else if (state == "importing")
        {
            text = L"导入中…";
            role = TextRole::Accent;
        }
        else if (state == "error")
        {
            text = L"出错";
            role = TextRole::Danger;
            const std::string error = sp->value("error", std::string());
            detail = (error.empty() ? std::wstring(L"原因不明") : Widen(error)) +
                     L"。可以再试一次，或者用浏览器下好文件后点「导入…」。";
        }
        else if (state == "archive")
        {
            text = L"已找到文件";
            role = TextRole::Accent;
            detail = L"目录里已有说话人模型文件，点「安装」会校验并就位，不需要联网。";
        }
        speakerState->SetText(text);
        speakerState->SetRole(role);
        speakerDetail.Set(detail, state == "error" ? TextRole::Danger : TextRole::Muted);

        speakerDownloadBox->SetVisible(state != "ready" && state != "archive" && !busy);
        speakerImportBox->SetVisible(state != "ready" && state != "archive" && !busy);
        speakerInstallBox->SetVisible(state == "archive" && !busy);
        speakerRemoveBox->SetVisible(installed && !busy);
        speakerDownload->SetDisabled(anyBusy);
        speakerImport->SetDisabled(anyBusy);
        speakerInstall->SetDisabled(anyBusy);
    }

    // ---- AI 总结：没填齐「AI 服务」时的提示（与语音润色同一套判断）----
    void UpdateAiHint()
    {
        const SettingsModel &model = context.model;
        const std::string provider = ChatProtocol::NormalizeProvider(model.GetString("ai_service.provider", "openai"));
        const auto slot = [&](const char *map) {
            const Json *slots = model.Find(std::string("ai_service.") + map);
            if (!slots || !slots->is_object())
                return std::string();
            const auto found = slots->find(provider);
            return found != slots->end() && found->is_string() ? Narrow(Trim(Widen(found->get<std::string>())))
                                                               : std::string();
        };
        const bool incomplete =
            ChatProtocol::NormalizeEndpoint(ChatProtocol::KindOfProvider(provider), slot("endpoints")).empty() ||
            slot("models").empty();
        aiHint.Set(model.GetBool("meeting_minutes.ai_summary") && incomplete
                       ? L"还没有填写「AI 服务」，AI 总结暂时不会生成；接口地址和模型填好后才会生效。"
                       : L"",
                   TextRole::Muted);
    }

    // ---- 保存位置 ----
    void PostOutput(const char *action)
    {
        if (!pendingOutputRequest.empty())
            return;
        pendingOutputRequest = context.model.NewRequestId("meeting-output");
        outputStatus->Clear();
        context.model.Post("meetingOutputDirRequest", Json{{"requestId", pendingOutputRequest}, {"action", action}});
    }

    void OnOutputResponse(const Json &message)
    {
        if (pendingOutputRequest.empty() || message.value("requestId", std::string()) != pendingOutputRequest)
            return;
        pendingOutputRequest.clear();
        if (message.value("cancelled", false))
            return;
        const bool ok = message.value("ok", false);
        const std::string text = message.value("message", std::string());
        if (text.empty())
            outputStatus->Clear();
        else
            outputStatus->Set(Widen(text), ok ? "success" : "error");
    }

    // ---- 快照 -> 界面 ----
    void Sync()
    {
        if (localWrites > 0)
            return;
        const SettingsModel &model = context.model;
        models->Sync();

        // 跟随行文字与「跟随失效」说明。
        const Json *res = model.Find("meeting_minutes.model_resolution");
        std::string followLabel = "跟随语音输入";
        std::wstring noteText;
        if (res && res->is_object())
        {
            followLabel = res->value("follow_label", std::string("跟随语音输入"));
            // 没有可用识别模型时才在列表上方用醒目色提示；「跟随失效改用别的」的说明已经写在跟随行上。
            noteText = Widen(res->value("error", std::string()));
        }
        models->SetFollowRowLabel(Widen(followLabel));
        resolutionNote.Set(noteText, TextRole::Danger);

        SyncSpeaker();
        speakerSwitch->SetChecked(model.GetBool("meeting_minutes.speaker_separation"));
        aiSummary->SetChecked(model.GetBool("meeting_minutes.ai_summary"));
        UpdateAiHint();

        summaryDefaultPrompt = model.GetString("meeting_minutes.summary_default_prompt");
        if (!summaryModel->IsFocused())
            summaryModel->SetText(Widen(model.GetString("meeting_minutes.summary_model")));
        if (!summaryPrompt->IsFocused())
        {
            const std::string stored = model.GetString("meeting_minutes.summary_prompt");
            summaryPrompt->SetText(Widen(stored.empty() ? summaryDefaultPrompt : stored));
        }

        const std::string output = model.GetString("meeting_minutes.output_dir");
        const std::string defaultOutput = model.GetString("meeting_minutes.default_output_dir");
        outputPath->SetText(Widen(output.empty() ? defaultOutput : output));
    }

    // ---- 搭界面 ----

    // 1. 说明。
    void BuildIntro(PageBuilder &page)
    {
        auto column = std::make_shared<Column>(0.0f);
        auto heading = MakeTitle(L"会议纪要");
        heading->SetMargin({0.0f, 0.0f, 0.0f, 12.0f});
        column->Add(heading);
        column->Add(MakeDescription(
            L"会议纪要会同时录下麦克风和电脑正在播放的声音，在本机识别成文字并保存；开始 / 结束可以用悬浮工具栏"
            L"的「纪」按钮、快捷键或托盘菜单。录音和识别都在本机完成；只有打开「AI 纪要总结」时，识别出的文字"
            L"才会发给你在「AI 服务」页填写的地址。录下别人的讲话前请先征得对方同意。"));
        page.AddSection(column);
    }

    // 2. 录制内容。
    void BuildCapture(PageBuilder &page)
    {
        auto column = std::make_shared<Column>(0.0f);
        column->Add(Heading(L"录制内容", L"录麦克风、系统声音还是两者"));
        Dropdown::Options narrow = GridDropdown();
        narrow.minWidth = 180.0f;
        column->Add(BasicRow(
            RowText(L"录制内容"),
            BindDropdown(context, "meeting_minutes.capture_sources",
                         Options({{"both", L"麦克风 + 系统声音"}, {"mic", L"仅麦克风"}, {"system", L"仅系统声音"}}),
                         narrow)));
        auto note = JumpLink(context, L"麦克风用的是「语音输入」页选择的录音设备。点这里前往。", "voice", L"录音设备");
        note->SetMargin({0.0f, 2.0f, 0.0f, 0.0f});
        column->Add(note);
        page.AddSection(column);
    }

    // 3. 识别模型（目录行 + 模型列表用共用控件 + 准入说明 + 说话人模型 + 识别时机）。
    void BuildModels(PageBuilder &page)
    {
        auto column = std::make_shared<Column>(0.0f);
        column->Add(Heading(L"识别模型", L"会议纪要用哪个本地识别模型、放在哪个目录"));
        column->Add(SectionDescription(
            L"默认跟随「语音输入」页的目录和模型。会议可能长达一小时，这里只列扛得住长录音的模型。"));
        column->Add(models->BuildDirectoryRow());
        resolutionNote = MakeModelNotice({0.0f, 6.0f, 0.0f, 4.0f});
        column->Add(resolutionNote.box);
        column->Add(models->BuildModelList());
        // 不合格模型的说明（SPEC3 §3.6）。
        auto excluded = MakeDescription(
            L"Fun-ASR-Nano 识别一小时录音要十几分钟、占用约 1.7 GB 内存，不适合会议纪要，没有列在这里。");
        excluded->SetMargin({0.0f, 8.0f, 0.0f, 0.0f});
        column->Add(excluded);

        BuildSpeaker(column);
        BuildTranscribeWhen(column);
        page.AddSection(column);
    }

    void BuildSpeaker(std::shared_ptr<Column> &column)
    {
        auto divider = std::make_shared<Divider>(Divider::Kind::Option);
        divider->SetMargin({0.0f, 16.0f, 0.0f, 8.0f});
        column->Add(divider);
        speakerSwitch = std::make_shared<ToggleSwitch>(true);
        speakerSwitch->SetOnChanged([this](bool on) { Write("meeting_minutes.speaker_separation", on); });
        column->Add(MakeRow(L"区分说话人",
                            L"把不同人的发言分开标注。需要下面的说话人模型；没下载也会把「我」和「对方」分开。",
                            speakerSwitch));

        // 说话人模型一行：标题 + 大小 + 状态 + 按钮 + 「?」。
        auto title = std::make_shared<Label>(L"说话人模型", BodyStyle());
        IndexSettingTitle(title, L"说话人模型", L"区分不同人的声音");
        TextStyle stateStyle = CaptionStyle();
        stateStyle.wrap = false;
        speakerState = std::make_shared<Label>(L"未安装（约 35 MB）", stateStyle, TextRole::Muted);
        auto info = std::make_shared<Column>(0.0f);
        info->Add(title);
        auto second = std::make_shared<Row>(6.0f);
        second->SetAlign(Row::Align::Start);
        second->Add(speakerState);
        info->Add(second);
        speakerDetail = MakeModelNotice({0.0f, 0.0f, 0.0f, 0.0f});
        info->Add(speakerDetail.box);

        speakerDownload = ModelRowButton(L"下载");
        speakerDownload->SetOnClick([this]() { context.model.Post("meetingSpeakerModelDownload"); });
        speakerInstall = ModelRowButton(L"安装");
        speakerInstall->SetOnClick([this]() { context.model.Post("meetingSpeakerModelDownload"); });
        speakerImport = ModelRowButton(L"导入…");
        speakerImport->SetOnClick([this]() { context.model.Post("meetingSpeakerModelImport"); });
        speakerRemove = ModelRowButton(L"删除");
        speakerRemove->SetOnClick([this]() {
            context.host.Confirm(L"删除说话人模型？以后要用需要重新下载。", [this](bool confirmed) {
                if (confirmed)
                    context.model.Post("meetingSpeakerModelDelete");
            });
        });
        speakerDownloadBox = std::make_shared<Hideable>(speakerDownload, true);
        speakerInstallBox = std::make_shared<Hideable>(speakerInstall, false);
        speakerImportBox = std::make_shared<Hideable>(speakerImport, true);
        speakerRemoveBox = std::make_shared<Hideable>(speakerRemove, false);
        auto actions = std::make_shared<Row>(8.0f);
        actions->Add(speakerDownloadBox);
        actions->Add(speakerInstallBox);
        actions->Add(speakerImportBox);
        actions->Add(speakerRemoveBox);

        auto tip = std::make_shared<HelpTip>(
            L"约 35 MB。根据声音特征把不同人的发言分开标注（对方 1、对方 2…），AI 总结时能分清是谁说的。"
            L"只在本机运行。不下载也能用：纪要仍会把你（麦克风）和对方（电脑播放的声音）分开。");
        tip->SetHoverDelay(options.tipHoverDelayMs);
        auto line = std::make_shared<ModelRowLayout>(info, actions, tip, 0.0f);
        column->Add(std::make_shared<MinHeight>(line, 0.0f, Thickness{0.0f, 9.0f, 0.0f, 9.0f}));
    }

    void BuildTranscribeWhen(std::shared_ptr<Column> &column)
    {
        auto divider = std::make_shared<Divider>(Divider::Kind::Option);
        divider->SetMargin({0.0f, 10.0f, 0.0f, 8.0f});
        column->Add(divider);
        Dropdown::Options narrow = GridDropdown();
        narrow.minWidth = 220.0f;
        auto dropdown = std::make_shared<Dropdown>(
            Options({{"live", L"边录边识别（结束后很快出结果）"}, {"after", L"结束后再识别（会议中不占 CPU）"}}),
            narrow);
        dropdown->SetHeight(40.0f);
        dropdown->SetOnChanged([this](size_t, const DropdownOption &option) {
            Write("meeting_minutes.transcribe_while_recording", option.value == "live");
        });
        std::weak_ptr<MeetingPage> weak = weak_from_this();
        context.OnConfig([weak, dropdown]() {
            if (auto page = weak.lock())
                dropdown->SetValue(page->context.model.GetBool("meeting_minutes.transcribe_while_recording") ? "live"
                                                                                                             : "after");
        });
        column->Add(BasicRow(RowText(L"识别时机", L"边录边识别或结束后再识别"), dropdown));
        column->Add(MakeDescription(L"边录边识别：会议中会占用一部分 CPU，结束后几乎立刻出结果。"
                                    L"结束后再识别：会议中不占 CPU，结束后要等几分钟。"));
    }

    // 4. AI 纪要总结。
    void BuildSummary(PageBuilder &page)
    {
        auto column = std::make_shared<Column>(0.0f);
        aiSummary = std::make_shared<ToggleSwitch>(false);
        aiSummary->SetOnChanged([this](bool on) {
            Write("meeting_minutes.ai_summary", on);
            UpdateAiHint();
        });
        auto header = std::make_shared<SettingRow>(MakeTitle(L"AI 纪要总结", L"用 AI 把转写整理成纪要"), aiSummary);
        header->SetMargin({0.0f, 0.0f, 0.0f, 12.0f});
        column->Add(header);
        column->Add(SectionDescription(
            L"打开后，识别出的文字会发给你在「AI 服务」页填写的接口，整理成会议纪要。默认关闭：不打开就没有任何"
            L"内容离开本机。"));
        auto link = JumpLink(context, L"接口地址、模型、Token 在「AI 服务」页设置。点这里前往。", "ai-service",
                             L"AI 服务 接口地址 模型 Token");
        column->Add(link);
        aiHint = MakeModelNotice({0.0f, 10.0f, 0.0f, 0.0f});
        column->Add(aiHint.box);

        // 总结用的模型（留空 = 用 AI 服务页的模型）。
        InputBox::Options modelOptions;
        modelOptions.height = 40.0f;
        summaryModel = std::make_shared<InputBox>(modelOptions);
        summaryModel->SetPlaceholder(L"留空则用「AI 服务」页的模型");
        summaryModel->SetOnCommit(
            [this](const std::wstring &text) { Write("meeting_minutes.summary_model", Narrow(Trim(text))); });
        auto grid = std::make_shared<FormGrid>();
        auto modelField = std::make_shared<Field>(L"总结用的模型（可留空）", summaryModel);
        modelField->Add(
            MakeDescription(L"润色要快的小模型、总结要好一点的模型，可以分开。留空就用「AI 服务」页的模型。"));
        grid->Add(modelField, true);
        column->Add(grid);

        // 提示词（显示内置默认，可改，可恢复默认）。
        auto reset = std::make_shared<PlainButton>(L"恢复默认", PromptResetButtonStyle());
        reset->SetMargin({0.0f, 0.0f, 0.0f, 1.0f});
        reset->SetOnClick([this]() {
            summaryPrompt->SetText(Widen(summaryDefaultPrompt));
            Write("meeting_minutes.summary_prompt", "");
        });
        auto promptHeader = std::make_shared<Row>(16.0f);
        promptHeader->SetAlign(Row::Align::End);
        promptHeader->SetMargin({0.0f, 18.0f, 0.0f, 10.0f});
        auto promptLabel = std::make_shared<Label>(L"总结提示词", FieldTextStyle());
        IndexSettingTitle(promptLabel, L"总结提示词");
        promptHeader->Add(promptLabel, 1.0f);
        promptHeader->Add(reset);
        column->Add(promptHeader);

        InputBox::Options promptBoxOptions;
        TextStyle promptFont = BodyStyle();
        promptFont.size = kFontDefault;
        promptBoxOptions.font = promptFont;
        promptBoxOptions.multiline = true;
        promptBoxOptions.height = 220.0f;
        promptBoxOptions.lineHeight = 1.65f;
        promptBoxOptions.resizable = true;
        summaryPrompt = std::make_shared<InputBox>(promptBoxOptions);
        summaryPrompt->SetOnCommit([this](const std::wstring &text) {
            const std::string value = Narrow(text);
            // 与内置默认一致就存空串（空 = 用内置默认），升级换了默认提示词也能跟上。
            Write("meeting_minutes.summary_prompt", value == summaryDefaultPrompt ? std::string() : value);
        });
        summaryPrompt->SetMargin({0.0f, 0.0f, 0.0f, 4.5f});
        column->Add(summaryPrompt);
        page.AddSection(column);
    }

    // 5. 保存。
    void BuildSaving(PageBuilder &page)
    {
        auto column = std::make_shared<Column>(0.0f);
        column->Add(Heading(L"保存", L"纪要文件存放位置、格式、是否保留录音"));

        auto titleRow = std::make_shared<Row>(8.0f);
        titleRow->Add(RowText(L"保存位置", L"纪要文件存放文件夹"));
        auto change = ModelRowButton(L"更改…");
        change->SetOnClick([this]() { PostOutput("choose"); });
        auto resetDir = ModelRowButton(L"恢复默认");
        resetDir->SetOnClick([this]() { PostOutput("reset"); });
        auto open = ModelRowButton(L"打开文件夹");
        open->SetOnClick([this]() { PostOutput("open"); });
        auto actions = std::make_shared<Row>(8.0f);
        actions->SetWrap(true, 6.0f);
        actions->Add(change);
        actions->Add(resetDir);
        actions->Add(open);
        auto head = std::make_shared<Row>(12.0f);
        head->SetWrap(true, 8.0f);
        head->SetJustify(Row::Justify::SpaceBetween);
        head->Add(titleRow);
        head->Add(actions);
        column->Add(head);
        TextStyle pathStyle = BodyStyle();
        pathStyle.size = 13.0f;
        pathStyle.wrap = true;
        outputPath = std::make_shared<Label>(L"", pathStyle, TextRole::Secondary);
        outputPath->SetMargin({0.0f, 6.0f, 0.0f, 0.0f});
        column->Add(outputPath);
        outputStatus = std::make_shared<StatusText>();
        outputStatus->SetMargin({0.0f, 6.0f, 0.0f, 0.0f});
        column->Add(outputStatus);

        auto divider = std::make_shared<Divider>(Divider::Kind::Option);
        divider->SetMargin({0.0f, 12.0f, 0.0f, 6.0f});
        column->Add(divider);

        Dropdown::Options narrow = GridDropdown();
        narrow.minWidth = 160.0f;
        column->Add(BasicRow(RowText(L"文件格式", L"txt 或 md"),
                             BindDropdown(context, "meeting_minutes.file_format",
                                          Options({{"txt", L"纯文本（.txt）"}, {"md", L"Markdown（.md）"}}), narrow)));

        auto keep = std::make_shared<Column>(0.0f);
        keep->Add(RowText(L"保留录音文件"));
        auto keepDesc = MakeDescription(L"整理成功后保留两路录音（一小时约 230 MB）；默认关闭，整理成功后删除。");
        keepDesc->SetMargin({0.0f, 2.0f, 0.0f, 0.0f});
        keep->Add(keepDesc);
        column->Add(std::make_shared<MinHeight>(
            std::make_shared<SettingRow>(keep, BindToggle(context, "meeting_minutes.keep_audio")), 50.0f,
            Thickness{0.0f, 5.0f, 0.0f, 5.0f}));
        page.AddSection(column);
    }

    // 6. 快捷键跳转。
    void BuildHotkeyPointer(PageBuilder &page)
    {
        auto column = std::make_shared<Column>(0.0f);
        column->Add(Heading(L"快捷键", L"会议纪要的开始 / 结束快捷键在「快捷键」页设置"));
        column->Add(JumpLink(context, L"会议纪要的开始 / 结束快捷键在「快捷键」页设置。点这里前往。", "shortcut",
                             L"会议纪要 快捷键"));
        page.AddSection(column);
    }

    VisualPtr Build()
    {
        PageBuilder page(L"会议纪要");
        std::weak_ptr<MeetingPage> weak = shared_from_this();

        AsrModelList::Bindings bindings;
        bindings.snapshotKey = "meeting_minutes";
        bindings.selectedModelPath = "meeting_minutes.model";
        bindings.statusRequestMsg = "meetingAsrModelStatusRequest";
        bindings.directoryRequestMsg = "meetingAsrModelDirectoryRequest";
        bindings.directoryResponseMsg = "meetingAsrModelDirectoryResponse";
        bindings.downloadMsg = "meetingAsrModelDownload";
        bindings.importMsg = "meetingAsrModelImport";
        bindings.deleteMsg = "meetingAsrModelDelete";
        bindings.followMode = true;
        bindings.showBrowserLinks = false;
        bindings.showCustomRules = false;
        bindings.directoryTitle = L"识别模型目录";
        bindings.directoryTitleSearch = L"会议纪要模型目录";
        bindings.directoryDefaultTag = L"跟随语音输入";
        bindings.directoryResetLabel = L"恢复跟随语音输入";
        bindings.directoryNote = L"跟随语音输入时，和语音输入用同一个目录、同一份模型；点「更改…」后，纪要用自己的"
                                 L"目录。目录相同的模型不会重复下载。";
        AsrModelList::Options modelOptions;
        modelOptions.onScreen = options.onScreen;
        modelOptions.statusPollMs = options.statusPollMs;
        modelOptions.tipHoverDelayMs = options.tipHoverDelayMs;
        models = std::make_shared<AsrModelList>(context, bindings, modelOptions);
        models->SetWriter([weak](const std::string &path, Json value) {
            if (auto page = weak.lock())
                page->Write(path, std::move(value));
        });
        models->RegisterMessages();

        context.OnMessage("meetingOutputDirResponse", [weak](const Json &message) {
            if (auto page = weak.lock())
                page->OnOutputResponse(message);
        });

        BuildIntro(page);
        BuildCapture(page);
        BuildModels(page);
        BuildSummary(page);
        BuildSaving(page);
        BuildHotkeyPointer(page);

        context.OnConfig([weak]() {
            if (auto page = weak.lock())
                page->Sync();
        });
        root = std::make_shared<MeetingPageRoot>(
            page.Build(),
            [weak]() {
                if (auto page = weak.lock())
                    page->OnShown();
            },
            [weak]() {
                if (auto page = weak.lock())
                    page->OnRendered();
            });
        return root;
    }
};

std::vector<std::shared_ptr<MeetingPage>> &KeepAlive()
{
    static std::vector<std::shared_ptr<MeetingPage>> pages;
    return pages;
}
} // namespace

VisualPtr BuildMeetingPage(PageContext &context, MeetingPageOptions options)
{
    auto page = std::make_shared<MeetingPage>(context, std::move(options));
    KeepAlive().push_back(page);
    return page->Build();
}

VisualPtr BuildMeetingPage(PageContext &context)
{
    return BuildMeetingPage(context, MeetingPageOptions{});
}
} // namespace native_settings
