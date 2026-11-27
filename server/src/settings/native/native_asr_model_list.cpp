#include "settings/native/native_asr_model_list.h"

#include "msimeui/DeviceResources.h"
#include "msimeui/Window.h"

#include <algorithm>
#include <utility>

// 见 native_asr_model_list.h：语音页与会议纪要页共用的「目录行 + 模型列表」。代码由原语音页的本地模型
// 分区抽出，只把配置路径与消息名参数化；行为对语音页保持不变（同一套 voice_input.* 键与 localAsrModel*
// 消息），测试据此不变。
namespace native_settings
{
using namespace voice_fields;

std::shared_ptr<Button> ModelRowButton(const wchar_t *text)
{
    auto button = std::make_shared<Button>(text, ButtonKind::Secondary);
    button->SetMinWidth(60.0f);
    return button;
}

std::wstring HumanModelSize(long long bytes)
{
    if (bytes <= 0)
        return L"0 MB";
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    if (mb < 1.0)
        return std::to_wstring(std::max<long long>(1, bytes / 1024)) + L" KB";
    if (mb < 1024.0)
        return std::to_wstring(static_cast<long long>(mb + 0.5)) + L" MB";
    wchar_t buffer[32];
    swprintf(buffer, 32, L"%.1f GB", mb / 1024.0);
    return buffer;
}

void ModelNotice::Set(const std::wstring &text, TextRole role)
{
    label->SetText(text);
    label->SetRole(role);
    box->SetVisible(!text.empty());
}

ModelNotice MakeModelNotice(Thickness margin)
{
    ModelNotice notice;
    notice.label = std::make_shared<Label>(L"", CaptionStyle(), TextRole::Danger);
    notice.box = std::make_shared<Hideable>(notice.label, false);
    notice.box->SetMargin(margin);
    return notice;
}

namespace
{
// 一行说明（MakeDescription 的 margin -6/16 变体）。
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
} // namespace

// ---------------------------------------------------------------------------------
// ModelRowLayout
// ---------------------------------------------------------------------------------
ModelRowLayout::ModelRowLayout(VisualPtr info, VisualPtr actions, VisualPtr tip, float stackedIndent)
    : stackedIndent_(stackedIndent)
{
    AddChild(std::move(info));
    AddChild(std::move(actions));
    AddChild(std::move(tip));
}

SizeF ModelRowLayout::Measure(const SizeF &availableSize)
{
    const float width = availableSize.width;
    tip_ = children_[2]->MeasureInLayout(availableSize);
    actions_ = children_[1]->MeasureInLayout(availableSize);
    const float actionsSpace = actions_.width > 0.0f ? actions_.width + kGap : 0.0f;
    const float beside = width - tip_.width - kGap - actionsSpace;
    stacked_ = actions_.width > 0.0f && beside < kMinInfoWidth;
    const float infoWidth = std::max(stacked_ ? width - tip_.width - kGap : beside, 0.0f);
    info_ = {infoWidth, children_[0]->MeasureInLayout({infoWidth, availableSize.height}).height};
    const float height = stacked_ ? std::max(info_.height, tip_.height) + kStackGap + actions_.height
                                  : std::max({info_.height, actions_.height, tip_.height});
    return {width, height};
}

void ModelRowLayout::Arrange(const RectF &finalRect)
{
    bounds_ = finalRect;
    const float right = finalRect.x + finalRect.width;
    if (stacked_)
    {
        children_[0]->ArrangeInLayout({finalRect.x, finalRect.y, info_.width, info_.height});
        children_[2]->ArrangeInLayout({right - tip_.width, finalRect.y, tip_.width, tip_.height});
        children_[1]->ArrangeInLayout({finalRect.x + stackedIndent_,
                                       finalRect.y + std::max(info_.height, tip_.height) + kStackGap, actions_.width,
                                       actions_.height});
        return;
    }
    const auto centered = [&finalRect](const SizeF &size) {
        return finalRect.y + (finalRect.height - size.height) * 0.5f;
    };
    children_[0]->ArrangeInLayout({finalRect.x, centered(info_), info_.width, info_.height});
    children_[2]->ArrangeInLayout({right - tip_.width, centered(tip_), tip_.width, tip_.height});
    children_[1]->ArrangeInLayout(
        {right - tip_.width - kGap - actions_.width, centered(actions_), actions_.width, actions_.height});
}

void ModelRowLayout::Render(msimeui::DeviceResources &dr)
{
    for (const auto &child : children_)
        child->Render(dr);
}

// ---------------------------------------------------------------------------------
// AsrModelList
// ---------------------------------------------------------------------------------
AsrModelList::AsrModelList(PageContext &context, Bindings bindings, Options options)
    : context_(context), b_(std::move(bindings)), options_(std::move(options))
{
}

std::string AsrModelList::Path(const char *leaf) const
{
    return b_.snapshotKey + "." + leaf;
}

const Json *AsrModelList::Snapshot() const
{
    return context_.model.Find(b_.snapshotKey);
}

bool AsrModelList::IsBusyState(const std::string &state)
{
    return state == "downloading" || state == "extracting" || state == "importing";
}

void AsrModelList::SetFollowRowLabel(const std::wstring &label)
{
    followRowLabel_ = label.empty() ? std::wstring(L"跟随语音输入") : label;
    if (followRadio_)
        followRadio_->SetText(followRowLabel_);
}

const AsrModelList::ModelRow *AsrModelList::FindRow(const std::string &id) const
{
    for (const ModelRow &row : modelRows_)
    {
        if (row.id == id)
            return &row;
    }
    return nullptr;
}

const Json *AsrModelList::StatusOf(const std::string &id) const
{
    const Json *statuses = context_.model.Find(Path("local_asr_status"));
    if (!statuses || !statuses->is_object() || !statuses->contains(id))
        return nullptr;
    const Json &status = (*statuses)[id];
    return status.is_object() ? &status : nullptr;
}

std::string AsrModelList::StateOf(const Json *status)
{
    return status ? status->value("state", std::string("absent")) : std::string("absent");
}

std::string AsrModelList::SelectedModelState() const
{
    const ModelRow *row = FindRow(selectedModel_);
    return row ? StateOf(StatusOf(row->id)) : std::string();
}

std::wstring AsrModelList::SelectedModelTitle() const
{
    const ModelRow *row = FindRow(selectedModel_);
    return row ? row->title : std::wstring();
}

bool AsrModelList::SelectedRowPresent() const
{
    const ModelRow *row = FindRow(selectedModel_);
    return row && row->rowBox && row->rowBox->IsVisible();
}

// ---- 磁盘状态轮询（与语音页一致）----

bool AsrModelList::OnScreen() const
{
    if (options_.onScreen)
        return options_.onScreen();
    msimeui::Window *window = context_.host.Window();
    const HWND hwnd = window ? window->GetHandle() : nullptr;
    if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd))
        return false;
    return modelList_ && modelList_->GetParentVisual() != nullptr;
}

void AsrModelList::RequestStatus()
{
    const ULONGLONG now = GetTickCount64();
    if (lastStatusRequest_ != 0 && now - lastStatusRequest_ < 250)
        return;
    lastStatusRequest_ = now;
    context_.model.Post(b_.statusRequestMsg);
}

void AsrModelList::ArmPoll()
{
    if (pollTimer_)
        return;
    std::weak_ptr<AsrModelList> weak = weak_from_this();
    pollTimer_ = SetTimeout(options_.statusPollMs, [weak]() {
        if (auto self = weak.lock())
        {
            self->pollTimer_ = 0;
            self->OnPollTick();
        }
    });
}

void AsrModelList::OnPollTick()
{
    if (!anyBusy_ && !OnScreen())
        return;
    RequestStatus();
    ArmPoll();
}

void AsrModelList::OnShown()
{
    const ULONGLONG now = GetTickCount64();
    if (lastShown_ != 0 && now - lastShown_ < 250)
        return;
    lastShown_ = now;
    RequestStatus();
    ArmPoll();
}

void AsrModelList::OnRendered()
{
    msimeui::Window *window = context_.host.Window();
    const HWND hwnd = window ? window->GetHandle() : nullptr;
    const bool active = hwnd && GetForegroundWindow() == hwnd;
    if (active && !windowWasActive_)
    {
        std::weak_ptr<AsrModelList> weak = weak_from_this();
        SetTimeout(0, [weak]() {
            if (auto self = weak.lock())
                self->RequestStatus();
        });
    }
    windowWasActive_ = active;
    ArmPoll();
}

// ---- 目录行 ----

void AsrModelList::PostDirectory(const char *action)
{
    if (!pendingDirectoryRequest_.empty())
        return;
    pendingDirectoryRequest_ = context_.model.NewRequestId("model-dir");
    directoryStatus_->Clear();
    context_.model.Post(b_.directoryRequestMsg, Json{{"requestId", pendingDirectoryRequest_}, {"action", action}});
}

void AsrModelList::OnDirectoryResponse(const Json &message)
{
    if (pendingDirectoryRequest_.empty() || message.value("requestId", std::string()) != pendingDirectoryRequest_)
        return;
    pendingDirectoryRequest_.clear();
    if (message.value("cancelled", false))
        return;
    const bool ok = message.value("ok", false);
    const std::string text = message.value("message", std::string());
    if (text.empty())
        directoryStatus_->Clear();
    else
        directoryStatus_->Set(Widen(text), ok ? "success" : "error");
}

void AsrModelList::SelectModel(const std::string &id)
{
    selectedModel_ = id;
    if (followRadio_)
        followRadio_->SetChecked(id.empty());
    for (ModelRow &row : modelRows_)
        row.radio->SetChecked(row.id == id);
    if (writer_)
        writer_(b_.selectedModelPath, id);
    else
        context_.model.Update(b_.selectedModelPath, id);
    UpdateModels();
}

// ---- 模型行 ----

void AsrModelList::AddModelRow(const Json &entry)
{
    ModelRow row;
    row.id = entry["id"].get<std::string>();
    row.title = Widen(entry.value("title", row.id));
    row.url = entry.value("url", std::string());
    row.needsVad = entry.value("needsVad", false);
    row.custom = entry.value("custom", false);
    row.folder = entry.value("folder", std::string());
    if (row.custom)
    {
        row.meta = Widen(entry.value("typeText", std::string()));
        const long long bytes = entry.value("sizeBytes", 0LL);
        if (bytes > 0)
            row.meta += (row.meta.empty() ? L"" : L" · ") + HumanModelSize(bytes);
    }
    else
    {
        const std::string size = entry.value("sizeHint", std::string());
        const std::string memory = entry.value("memoryHint", std::string());
        if (!size.empty())
            row.meta = L"下载" + Widen(size);
        if (!memory.empty())
            row.meta += (row.meta.empty() ? L"" : L" · ") + (L"运行时内存" + Widen(memory));
    }

    const std::string id = row.id;
    const std::wstring title = row.title;
    const bool custom = row.custom;
    SettingsModel *model = &context_.model;
    row.radio = std::make_shared<RadioOption>(row.title, false);
    row.radio->SetOnSelected([this, id]() { SelectModel(id); });

    constexpr float kTextIndent = 38.0f;
    TextStyle stateStyle = CaptionStyle();
    stateStyle.wrap = false;
    row.state = std::make_shared<Label>(L"未安装", stateStyle, TextRole::Muted);
    row.metaLabel =
        std::make_shared<Label>(row.meta.empty() ? std::wstring() : L"· " + row.meta, CaptionStyle(), TextRole::Muted);
    auto second = std::make_shared<Row>(6.0f);
    second->SetAlign(Row::Align::Start);
    second->SetMargin({kTextIndent, 0.0f, 0.0f, 0.0f});
    TextStyle tagStyle = CaptionStyle();
    tagStyle.wrap = false;
    auto tag = std::make_shared<Label>(L"自定义", tagStyle, TextRole::Accent);
    row.customTag = std::make_shared<Hideable>(tag, custom);
    second->Add(row.customTag);
    second->Add(row.state);
    second->Add(row.metaLabel, 1.0f);
    row.detail = MakeModelNotice({kTextIndent, 0.0f, 0.0f, 0.0f});

    auto info = std::make_shared<Column>(0.0f);
    info->Add(row.radio);
    info->Add(second);
    info->Add(row.detail.box);

    row.download = ModelRowButton(L"下载");
    const std::string downloadMsg = b_.downloadMsg;
    const std::string importMsg = b_.importMsg;
    const std::string deleteMsg = b_.deleteMsg;
    const std::string directoryRequestMsg = b_.directoryRequestMsg;
    row.download->SetOnClick([this, model, id, downloadMsg]() {
        if (!FindRow(selectedModel_))
            SelectModel(id);
        model->Post(downloadMsg, Json{{"modelId", id}});
    });
    row.install = ModelRowButton(L"安装");
    row.install->SetOnClick([this, model, id, downloadMsg]() {
        if (!FindRow(selectedModel_))
            SelectModel(id);
        model->Post(downloadMsg, Json{{"modelId", id}});
    });
    row.import = ModelRowButton(L"导入…");
    row.import->SetOnClick([model, id, importMsg]() { model->Post(importMsg, Json{{"modelId", id}}); });
    row.openFolder = ModelRowButton(L"打开文件夹");
    row.openFolder->SetOnClick([model, id, directoryRequestMsg]() {
        model->Post(directoryRequestMsg,
                    Json{{"requestId", model->NewRequestId("open-custom")}, {"action", "openCustom"}, {"modelId", id}});
    });
    row.remove = ModelRowButton(L"删除");
    row.remove->SetOnClick([this, model, id, title, deleteMsg]() {
        context_.host.Confirm(L"删除本地语音模型“" + title + L"”？以后要用需要重新下载。",
                              [model, id, deleteMsg](bool confirmed) {
                                  if (confirmed)
                                      model->Post(deleteMsg, Json{{"modelId", id}});
                              });
    });
    row.downloadBox = std::make_shared<Hideable>(row.download, !custom);
    row.importBox = std::make_shared<Hideable>(row.import, !custom);
    row.installBox = std::make_shared<Hideable>(row.install, false);
    row.openFolderBox = std::make_shared<Hideable>(row.openFolder, custom);
    row.removeBox = std::make_shared<Hideable>(row.remove, false);
    auto actions = std::make_shared<Row>(8.0f);
    actions->Add(row.downloadBox);
    actions->Add(row.installBox);
    actions->Add(row.importBox);
    actions->Add(row.openFolderBox);
    actions->Add(row.removeBox);

    row.tip = std::make_shared<HelpTip>(Widen(entry.value("advantage", std::string())));
    row.tip->SetHoverDelay(options_.tipHoverDelayMs);

    auto line = std::make_shared<ModelRowLayout>(info, actions, row.tip, kTextIndent);
    auto block = std::make_shared<Column>(0.0f);
    // 跟随行（followMode）在最前，模型行之间以及首个模型行与跟随行之间都要有分隔线。
    if (!modelRows_.empty() || followRadio_)
        block->Add(std::make_shared<Divider>(Divider::Kind::Option));
    block->Add(std::make_shared<MinHeight>(line, 0.0f, Thickness{0.0f, 9.0f, 0.0f, 9.0f}));
    row.rowBox = std::make_shared<Hideable>(block, true);
    modelList_->Add(row.rowBox);
    modelRows_.push_back(std::move(row));
}

void AsrModelList::UpdateModels()
{
    const bool hostBusy = context_.model.GetBool(Path("local_asr_busy"));
    anyBusy_ = hostBusy;
    for (const ModelRow &row : modelRows_)
        anyBusy_ = anyBusy_ || IsBusyState(StateOf(StatusOf(row.id)));

    for (ModelRow &row : modelRows_)
    {
        const Json *status = StatusOf(row.id);
        const std::string state = StateOf(status);
        const bool installed = status && status->value("modelInstalled", false);
        const bool busy = IsBusyState(state);
        std::wstring text = L"未安装";
        std::wstring detail;
        TextRole role = TextRole::Muted;
        if (state == "ready")
        {
            text = L"已安装";
            role = TextRole::Primary;
        }
        else if (state == "downloading")
        {
            text = L"下载中 " + std::to_wstring(status->value("progress", 0)) + L"%";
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
            const std::string error = status->value("error", std::string());
            detail = (error.empty() ? std::wstring(L"原因不明") : Widen(error)) +
                     L"。可以再试一次，或者用浏览器下好压缩包后点「导入…」。";
        }
        else if (state == "crashed")
        {
            text = L"已暂停";
            role = TextRole::Danger;
            detail = L"上次加载这个模型时程序异常退出，已暂停使用。请检查模型文件是否完整；确认没问题后，"
                     L"删除它目录里的 .load-crashed 标记文件（或整个目录）再试。";
        }
        else if (state == "archive")
        {
            text = L"已找到压缩包";
            role = TextRole::Accent;
            detail = L"模型目录里已有这个模型的压缩包，点「安装」会校验并解压，不需要联网。";
        }
        else if (installed)
        {
            text = L"未装全";
            const std::string missing = status->value("detail", std::string());
            detail = (missing.empty() ? std::wstring(L"还缺运行库或断句模型") : Widen(missing)) +
                     (row.custom ? L"。先下载任意一个内置模型就会把它们一起装好。" : L"，点「下载」补齐。");
        }
        else if (row.custom)
        {
            text = L"不可用";
            role = TextRole::Muted;
        }
        row.state->SetText(text);
        row.state->SetRole(role);
        row.detail.Set(detail, (state == "error" || state == "crashed") ? TextRole::Danger : TextRole::Muted);
        row.radio->SetChecked(row.id == selectedModel_);

        row.downloadBox->SetVisible(!row.custom && state != "ready" && state != "archive" && !busy);
        row.installBox->SetVisible(!row.custom && state == "archive" && !busy);
        row.importBox->SetVisible(!row.custom && state != "ready" && state != "archive" && !busy);
        row.removeBox->SetVisible(!row.custom && installed && !busy);
        row.download->SetDisabled(anyBusy_);
        row.install->SetDisabled(anyBusy_);
        row.import->SetDisabled(anyBusy_);
    }

    if (followRadio_)
        followRadio_->SetChecked(selectedModel_.empty());

    const ModelRow *link = FindRow(selectedModel_);
    if (!link && !modelRows_.empty())
        link = &modelRows_.front();
    linkModelUrl_ = link ? link->url : std::string();
    if (linkVadBox_)
        linkVadBox_->SetVisible(link && link->needsVad);

    if (directoryChange_)
        directoryChange_->SetDisabled(anyBusy_);
    if (onAfterSync_)
        onAfterSync_();
    if (anyBusy_)
        ArmPoll();
}

void AsrModelList::SyncModels()
{
    const SettingsModel &model = context_.model;
    std::set<std::string> present;
    if (const Json *catalog = model.Find(Path("local_asr_catalog")); catalog && catalog->is_array())
    {
        for (const Json &entry : *catalog)
        {
            if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_string())
                continue;
            const std::string id = entry["id"].get<std::string>();
            present.insert(id);
            if (!FindRow(id))
                AddModelRow(entry);
        }
    }
    for (ModelRow &row : modelRows_)
    {
        if (row.rowBox)
            row.rowBox->SetVisible(present.count(row.id) != 0);
    }
    linkRuntimeUrl_ = model.GetString(Path("local_asr_runtime_url"));
    linkVadUrl_ = model.GetString(Path("local_asr_vad_url"));
    selectedModel_ = model.GetString(b_.selectedModelPath);

    const std::string path = model.GetString(Path("local_asr_dir.path"));
    const bool isDefault = model.GetBool(Path("local_asr_dir.isDefault"), true);
    if (directoryPath_)
        directoryPath_->SetText(Widen(path));
    if (directoryDefaultTag_)
        directoryDefaultTag_->SetVisible(isDefault);
    if (directoryResetBox_)
        directoryResetBox_->SetVisible(!isDefault);
    const Json *writable = model.Find(Path("local_asr_dir.writable"));
    directoryWarning_.Set(writable && writable->is_boolean() && !writable->get<bool>()
                              ? L"这个文件夹无法写入，模型下载不进去。请点「更改…」换一个。"
                              : L"");
    UpdateModels();
}

void AsrModelList::Sync()
{
    SyncModels();
}

// ---- 搭界面 ----

VisualPtr AsrModelList::BuildDirectoryRow()
{
    auto column = std::make_shared<Column>(0.0f);
    auto directoryTitle = RowText(b_.directoryTitle, b_.directoryTitleSearch);
    TextStyle tagStyle = CaptionStyle();
    tagStyle.wrap = false;
    directoryDefaultTag_ =
        std::make_shared<Hideable>(std::make_shared<Label>(b_.directoryDefaultTag, tagStyle, TextRole::Muted), true);
    auto titleRow = std::make_shared<Row>(8.0f);
    titleRow->Add(directoryTitle);
    titleRow->Add(directoryDefaultTag_);
    directoryChange_ = ModelRowButton(L"更改…");
    directoryChange_->SetOnClick([this]() { PostDirectory("choose"); });
    auto reset = ModelRowButton(b_.directoryResetLabel.c_str());
    reset->SetOnClick([this]() { PostDirectory("reset"); });
    directoryResetBox_ = std::make_shared<Hideable>(reset, false);
    auto open = ModelRowButton(L"打开文件夹");
    open->SetOnClick([this]() { PostDirectory("open"); });
    auto directoryActions = std::make_shared<Row>(8.0f);
    directoryActions->SetWrap(true, 6.0f);
    directoryActions->Add(directoryChange_);
    directoryActions->Add(directoryResetBox_);
    directoryActions->Add(open);
    auto directoryHead = std::make_shared<Row>(12.0f);
    directoryHead->SetWrap(true, 8.0f);
    directoryHead->SetJustify(Row::Justify::SpaceBetween);
    directoryHead->Add(titleRow);
    directoryHead->Add(directoryActions);
    column->Add(directoryHead);

    TextStyle pathStyle = BodyStyle();
    pathStyle.size = 13.0f;
    pathStyle.wrap = true;
    directoryPath_ = std::make_shared<Label>(L"", pathStyle, TextRole::Secondary);
    directoryPath_->SetMargin({0.0f, 6.0f, 0.0f, 0.0f});
    column->Add(directoryPath_);
    auto directoryNote = MakeDescription(b_.directoryNote);
    directoryNote->SetMargin({0.0f, 4.0f, 0.0f, 0.0f});
    column->Add(directoryNote);
    directoryWarning_ = MakeModelNotice({0.0f, 6.0f, 0.0f, 0.0f});
    column->Add(directoryWarning_.box);
    directoryStatus_ = std::make_shared<StatusText>();
    directoryStatus_->SetMargin({0.0f, 6.0f, 0.0f, 0.0f});
    column->Add(directoryStatus_);

    auto divider = std::make_shared<Divider>(Divider::Kind::Option);
    divider->SetMargin({0.0f, 14.0f, 0.0f, 6.0f});
    column->Add(divider);
    return column;
}

VisualPtr AsrModelList::BuildModelList()
{
    SettingsModel *model = &context_.model;
    auto column = std::make_shared<Column>(0.0f);

    modelList_ = std::make_shared<Column>(0.0f);
    // followMode：模型列表顶部的「跟随语音输入」行（选它写空串）。
    if (b_.followMode)
    {
        followRadio_ = std::make_shared<RadioOption>(followRowLabel_, selectedModel_.empty());
        followRadio_->SetOnSelected([this]() { SelectModel(std::string()); });
        auto block = std::make_shared<Column>(0.0f);
        block->Add(std::make_shared<MinHeight>(followRadio_, 0.0f, Thickness{0.0f, 9.0f, 0.0f, 9.0f}));
        followRowBox_ = std::make_shared<Hideable>(block, true);
        modelList_->Add(followRowBox_);
    }
    column->Add(modelList_);

    if (b_.showCustomRules)
    {
        auto rules = MakeDescription(
            L"把别的 sherpa-onnx 模型目录直接放进上面的模型目录，也会自动出现在这个列表里（标「自定义」）。"
            L"识别靠目录里的文件和目录名：含 encoder、decoder、joiner 和 tokens.txt 的按 Transducer（目录名带 "
            L"streaming 为流式，否则整句）；含 model 和 tokens.txt、且目录名带 sense-voice 或 paraformer 的，"
            L"分别按 SenseVoice、Paraformer。认不出来的目录不会列出。");
        rules->SetMargin({0.0f, 10.0f, 0.0f, 0.0f});
        column->Add(rules);
    }

    if (b_.showBrowserLinks)
    {
        auto link = [model](const wchar_t *text, std::string *url) {
            TextStyle style = CaptionStyle();
            style.wrap = false;
            auto label = std::make_shared<Label>(text, style, TextRole::Accent);
            label->SetOnClick([model, url]() {
                if (!url->empty())
                    model->Post("openExternalUrl", *url);
            });
            return label;
        };
        TextStyle linkCaption = CaptionStyle();
        linkCaption.wrap = false;
        auto links = std::make_shared<Row>(14.0f);
        links->SetWrap(true, 2.0f);
        links->SetMargin({0.0f, 10.0f, 0.0f, 0.0f});
        links->Add(std::make_shared<Label>(L"浏览器下载：", linkCaption, TextRole::Muted));
        links->Add(link(L"所选模型的压缩包", &linkModelUrl_));
        links->Add(link(L"运行库", &linkRuntimeUrl_));
        linkVadBox_ = std::make_shared<Hideable>(link(L"断句模型 silero_vad.onnx", &linkVadUrl_), false);
        links->Add(linkVadBox_);
        column->Add(links);
    }
    return column;
}

void AsrModelList::RegisterMessages()
{
    std::weak_ptr<AsrModelList> weak = weak_from_this();
    context_.OnMessage(b_.directoryResponseMsg, [weak](const Json &message) {
        if (auto self = weak.lock())
            self->OnDirectoryResponse(message);
    });
}
} // namespace native_settings
