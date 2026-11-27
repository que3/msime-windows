#pragma once

// 本地识别模型的「目录行 + 模型列表」是语音输入页与会议纪要页共用的一段界面，抽到这里按「快照键 /
// 配置路径 / 消息名」参数化（SPEC3 §6.2）。语音页用 voice_input.* 的键和 localAsrModel* 消息；会议页用
// meeting_minutes.* 的键和 meetingAsrModel* 消息，并打开 followMode：模型列表顶部多一行「跟随语音输入」，
// 目录行用「跟随 / 自定」语义。两页看到的磁盘状态都由宿主经快照下发，页面不直接碰下载 / 目录代码。

#include "settings/native/native_page_voice_fields.h"
#include "settings/native/native_settings_pages.h"

#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace native_settings
{
// 列表行右侧的小按钮（与相邻页模型行的按钮同款，去掉 100px 的最小宽度）。
std::shared_ptr<Button> ModelRowButton(const wchar_t *text);

// 列表行的响应式布局：左边名称与状态、右边按钮、最右「?」图标；窄窗口里把按钮折到名称下面。
class ModelRowLayout : public msimeui::Panel
{
  public:
    static constexpr float kGap = 10.0f;
    static constexpr float kStackGap = 6.0f;
    static constexpr float kMinInfoWidth = 250.0f;

    ModelRowLayout(VisualPtr info, VisualPtr actions, VisualPtr tip, float stackedIndent);
    bool IsStacked() const
    {
        return stacked_;
    }

    SizeF Measure(const SizeF &availableSize) override;
    void Arrange(const RectF &finalRect) override;
    void Render(msimeui::DeviceResources &dr) override;

  private:
    float stackedIndent_ = 0.0f;
    bool stacked_ = false;
    SizeF info_ = {};
    SizeF actions_ = {};
    SizeF tip_ = {};
};

// 下载大小的人类可读写法。
std::wstring HumanModelSize(long long bytes);

// 一行说明或提醒，默认隐藏；有话要说时才占地方。
struct ModelNotice
{
    std::shared_ptr<Label> label;
    std::shared_ptr<Hideable> box;
    void Set(const std::wstring &text, TextRole role = TextRole::Danger);
};
ModelNotice MakeModelNotice(Thickness margin = {0.0f, 8.0f, 0.0f, 0.0f});

class AsrModelList : public std::enable_shared_from_this<AsrModelList>
{
  public:
    struct Bindings
    {
        // catalog / status / busy / dir / 下载直链 所在的快照对象键。
        std::string snapshotKey = "voice_input";
        // 选中模型写到哪个配置路径。
        std::string selectedModelPath = "voice_input.local_asr_model";
        // 向宿主要一遍磁盘状态的消息。
        std::string statusRequestMsg = "localAsrModelStatusRequest";
        // 目录行三个按钮用的请求 / 回执消息。
        std::string directoryRequestMsg = "localAsrModelDirectoryRequest";
        std::string directoryResponseMsg = "localAsrModelDirectoryResponse";
        std::string downloadMsg = "localAsrModelDownload";
        std::string importMsg = "localAsrModelImport";
        std::string deleteMsg = "localAsrModelDelete";

        // 会议纪要页：模型列表顶部多一行「跟随语音输入」（选它写空串），目录行用「跟随 / 自定」语义。
        bool followMode = false;
        // 浏览器下载的直链（语音页有，会议页不显示）。
        bool showBrowserLinks = true;
        // 「把别的 sherpa-onnx 目录丢进来会自动识别」那段说明（语音页有）。
        bool showCustomRules = true;

        std::wstring directoryTitle = L"模型目录";
        std::wstring directoryTitleSearch = L"模型保存位置";
        // 没改过时目录旁的小标签（语音页「默认」，会议页「跟随语音输入」）。
        std::wstring directoryDefaultTag = L"默认";
        // 把目录恢复成默认 / 跟随的按钮文字。
        std::wstring directoryResetLabel = L"恢复默认";
        std::wstring directoryNote = L"更改后不会移动已下载的模型；新文件夹里找不到的模型会显示为未安装。";
    };

    struct Options
    {
        std::function<bool()> onScreen;
        unsigned statusPollMs = 2000;
        unsigned tipHoverDelayMs = 300;
    };

    AsrModelList(PageContext &context, Bindings bindings, Options options);

    // 目录行（标题 + 路径 + 说明 + 警告 + 状态）。
    VisualPtr BuildDirectoryRow();
    // 模型列表（跟随行 + 各模型行 + 可选的浏览器直链与自定义说明）。
    VisualPtr BuildModelList();
    // 必须在创建后、Build* 之前调一次：注册目录回执监听。
    void RegisterMessages();

    // 页面收到配置快照时调。
    void Sync();
    // 页面根 Attach / Render 转过来，驱动磁盘状态轮询。
    void OnShown();
    void OnRendered();
    // 快照之外的目录回执消息。
    void OnDirectoryResponse(const Json &message);

    // 每次把快照同步进界面之后回调（页面刷新自己的摘要 / 警告）。
    void SetOnAfterSync(std::function<void()> cb)
    {
        onAfterSync_ = std::move(cb);
    }
    // 选中模型时写配置走这个回调（页面用它套上自己的 localWrites 守卫，避免写入立刻回灌 Sync）。
    // 不设置时直接走 context.model.Update。
    void SetWriter(std::function<void(const std::string &path, Json value)> writer)
    {
        writer_ = std::move(writer);
    }
    // 会议纪要页把「跟随语音输入（当前：X）」这句说明传进来显示在跟随行上。
    void SetFollowRowLabel(const std::wstring &label);

    // 当前选中的模型 id（followMode 下，空串表示「跟随语音输入」）。
    const std::string &SelectedModel() const
    {
        return selectedModel_;
    }
    // 选中模型在磁盘上的状态（"ready" / "downloading" / ... / "absent"）；没有对应行时返回空串。
    std::string SelectedModelState() const;
    // 选中模型的行标题；没有行时返回空串。
    std::wstring SelectedModelTitle() const;
    // 选中模型的行是否还在列表里（自定义目录被删时会隐藏）。
    bool SelectedRowPresent() const;
    // 模型行数（不含跟随行）。
    std::size_t RowCount() const
    {
        return modelRows_.size();
    }
    static bool IsBusyState(const std::string &state);

  private:
    struct ModelRow
    {
        std::string id;
        std::wstring title;
        std::string url;
        bool needsVad = false;
        bool custom = false;
        std::string folder;
        std::wstring meta;
        std::shared_ptr<RadioOption> radio;
        std::shared_ptr<Label> state;
        std::shared_ptr<Label> metaLabel;
        std::shared_ptr<Hideable> customTag;
        ModelNotice detail;
        std::shared_ptr<Button> download;
        std::shared_ptr<Button> import;
        std::shared_ptr<Button> install;
        std::shared_ptr<Button> openFolder;
        std::shared_ptr<Button> remove;
        std::shared_ptr<Hideable> downloadBox;
        std::shared_ptr<Hideable> importBox;
        std::shared_ptr<Hideable> installBox;
        std::shared_ptr<Hideable> openFolderBox;
        std::shared_ptr<Hideable> removeBox;
        std::shared_ptr<HelpTip> tip;
        std::shared_ptr<Hideable> rowBox;
    };

    std::string Path(const char *leaf) const;
    const Json *Snapshot() const;
    bool OnScreen() const;
    void RequestStatus();
    void ArmPoll();
    void OnPollTick();
    const ModelRow *FindRow(const std::string &id) const;
    const Json *StatusOf(const std::string &id) const;
    static std::string StateOf(const Json *status);
    void PostDirectory(const char *action);
    void SelectModel(const std::string &id);
    void AddModelRow(const Json &entry);
    void UpdateModels();
    void SyncModels();

    PageContext &context_;
    Bindings b_;
    Options options_;
    std::function<void()> onAfterSync_;
    std::function<void(const std::string &, Json)> writer_;

    // 跟随行（followMode）。
    std::shared_ptr<RadioOption> followRadio_;
    std::shared_ptr<Hideable> followRowBox_;
    std::wstring followRowLabel_ = L"跟随语音输入";

    std::shared_ptr<Label> directoryPath_;
    std::shared_ptr<Hideable> directoryDefaultTag_;
    std::shared_ptr<Button> directoryChange_;
    std::shared_ptr<Hideable> directoryResetBox_;
    ModelNotice directoryWarning_;
    std::shared_ptr<voice_fields::StatusText> directoryStatus_;
    std::string pendingDirectoryRequest_;

    std::shared_ptr<Column> modelList_;
    std::vector<ModelRow> modelRows_;
    std::string selectedModel_;
    bool anyBusy_ = false;
    std::string linkModelUrl_;
    std::string linkRuntimeUrl_;
    std::string linkVadUrl_;
    std::shared_ptr<Hideable> linkVadBox_;

    UINT_PTR pollTimer_ = 0;
    unsigned long long lastStatusRequest_ = 0;
    unsigned long long lastShown_ = 0;
    bool windowWasActive_ = false;
};
} // namespace native_settings
