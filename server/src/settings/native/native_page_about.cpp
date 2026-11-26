#include "settings/native/native_page_help_widgets.h"

#include "msime_version.h"
#include "settings/native/native_settings_update_download.h"
#include "settings/update_channel.h"

#include "msimeui/DeviceResources.h"
#include "msimeui/Window.h"

#include <shellapi.h>
#include <shobjidl.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <thread>

// partials/about-settings.html + modules/about-settings.ts + modules/update-manifest.ts;
// styles in styles/modules/document-settings.css (.about-*).
//
// 「检查更新」读的是本 fork 的 GitHub Releases（update_channel::kReleaseRepositorySlug），
// 不再有官网清单和下载镜像；发布页、许可、隐私几个链接也都指向那个仓库。
namespace native_settings
{
namespace
{
// 官网只在用户点击这一行时才在浏览器里打开，输入法自己不访问它。
constexpr char kWebsiteUrl[] = "https://msime.app/";
// The version the page shows (partials/about-settings.html), sourced from version.txt.
constexpr char kShownVersion[] = "v" MSIME_PRODUCT_VERSION;

// 许可与隐私说明指向更新来源仓库（update_channel::kReleaseRepositorySlug）里的文件。
// blob/HEAD 由 GitHub 解析到默认分支，不把分支名写死在程序里。
std::string RepositoryFileUrl(const char *file)
{
    return update_channel::RepositoryUrl() + "/blob/HEAD/" + file;
}

// 取最新发布的元数据；失败返回空串，由 ResolveLatestRelease 判成 Invalid。后台线程上跑。
std::string FetchLatestReleaseBody()
{
    std::string body;
    update_download::FetchLatestRelease(body);
    return body;
}

// `.about-link-row`: min-height 66px with a hairline under every row but the last.
class AboutRow : public msimeui::Panel
{
    // 内容超出 66px 时上下各留的空白（DIP），和行内文字到分割线的视觉距离相当。
    static constexpr float kRowPaddingY = 12.0f;

  public:
    AboutRow(VisualPtr left, VisualPtr right, bool last) : left_(std::move(left)), right_(std::move(right)), last_(last)
    {
        AddChild(left_);
        if (right_)
            AddChild(right_);
    }

    void SetOnClick(std::function<void()> handler, std::shared_ptr<Label> title)
    {
        onClick_ = std::move(handler);
        title_ = std::move(title);
    }

    SizeF Measure(const SizeF &availableSize) override
    {
        rightSize_ = right_ ? right_->MeasureInLayout(availableSize) : SizeF{};
        leftSize_ = left_->MeasureInLayout(
            {std::max(availableSize.width - (right_ ? rightSize_.width + 20.0f : 0.0f), 0.0f), availableSize.height});
        const float border = last_ ? 0.0f : CssBorder();
        // 单行内容在 66px 里垂直居中；内容一多（状态文字、「立即安装」按钮）就按内容撑高，
        // 但上下各留 kRowPaddingY，不能贴着上一条分割线或压到下一条上。
        const float content = std::max(leftSize_.height, rightSize_.height) + kRowPaddingY * 2.0f;
        return {availableSize.width, std::max(66.0f, content + border)};
    }

    void Arrange(const RectF &finalRect) override
    {
        bounds_ = finalRect;
        const float border = last_ ? 0.0f : CssBorder();
        const float height = finalRect.height - border;
        left_->ArrangeInLayout(
            {finalRect.x, finalRect.y + (height - leftSize_.height) * 0.5f, leftSize_.width, leftSize_.height});
        if (right_)
            right_->ArrangeInLayout({finalRect.x + finalRect.width - rightSize_.width,
                                     finalRect.y + (height - rightSize_.height) * 0.5f, rightSize_.width,
                                     rightSize_.height});
    }

    void Render(msimeui::DeviceResources &dr) override
    {
        if (title_)
        {
            // 颜色在这里取，换主题时也跟得上；但只在真的变了才设。Label::SetColor 每次都会
            // InvalidateVisual，在 Render 里无条件调用会让窗口刚画完又被标脏，陷入每秒上千帧
            // 的重绘循环——WM_PAINT 优先于 WM_TIMER，整个设置窗口的计时器都会因此饿死。
            const D2D1_COLOR_F color = hovered_ ? CurrentPalette().accentStrong : CurrentPalette().text;
            if (!titleColorSet_ || color.r != titleColor_.r || color.g != titleColor_.g || color.b != titleColor_.b ||
                color.a != titleColor_.a)
            {
                titleColor_ = color;
                titleColorSet_ = true;
                title_->SetColor(color);
            }
        }
        left_->Render(dr);
        if (right_)
            right_->Render(dr);
        if (!last_)
        {
            const float border = CssBorder();
            FillRect(dr, {bounds_.x, bounds_.y + bounds_.height - border, bounds_.width, border},
                     CurrentPalette().border);
        }
    }

    msimeui::Visual *FindVisualAt(const PointF &point) override
    {
        if (onClick_)
            return HitTest(point) ? this : nullptr;
        return msimeui::Panel::FindVisualAt(point);
    }

    bool OnMouseDown(const POINT &point, WPARAM) override
    {
        pressed_ = onClick_ && window_ && HitTest(window_->ClientPixelsToDips(point));
        return pressed_;
    }

    bool OnMouseUp(const POINT &point, WPARAM) override
    {
        if (!pressed_)
            return false;
        pressed_ = false;
        if (window_ && HitTest(window_->ClientPixelsToDips(point)) && onClick_)
        {
            // A handler that closes the dialog destroys this row and onClick_ mid-call.
            const auto handler = onClick_;
            handler();
        }
        return true;
    }

    void OnMouseEnter() override
    {
        hovered_ = true;
        InvalidateVisual();
    }

    void OnMouseLeave() override
    {
        hovered_ = false;
        pressed_ = false;
        InvalidateVisual();
    }

    HCURSOR GetCursor() const override
    {
        return LoadCursor(nullptr, onClick_ ? IDC_HAND : IDC_ARROW);
    }

  private:
    VisualPtr left_;
    VisualPtr right_;
    bool last_ = false;
    SizeF leftSize_ = {};
    SizeF rightSize_ = {};
    std::function<void()> onClick_;
    std::shared_ptr<Label> title_;
    // 上一次给标题设的颜色，见 Render。
    D2D1_COLOR_F titleColor_ = {};
    bool titleColorSet_ = false;
    bool hovered_ = false;
    bool pressed_ = false;
};

// `.about-mark`: 52px tile with the 32px logo.
class AboutMark : public msimeui::Visual
{
  public:
    SizeF Measure(const SizeF &) override
    {
        return {52.0f, 52.0f};
    }
    void Arrange(const RectF &finalRect) override
    {
        bounds_ = finalRect;
    }
    void Render(msimeui::DeviceResources &dr) override
    {
        const Palette &p = CurrentPalette();
        FillRounded(dr, bounds_, 11.0f, p.surfaceSunken);
        StrokeRounded(dr, bounds_, 11.0f, p.border, 1.0f);
        logo_.Arrange({bounds_.x + 10.0f, bounds_.y + 10.0f, 32.0f, 32.0f});
        logo_.Render(dr);
    }

  private:
    BitmapImage logo_{AssetPath(L"msime.png"), 32.0f, 32.0f};
};

CssButton::Style DialogButtonStyle(bool primary)
{
    // .about-dialog-button: min-width 76px, padding 7px 13px, radius 6px, 12px.
    CssButton::Style style;
    style.look = primary ? CssButton::Look::Accent : CssButton::Look::Secondary;
    style.minWidth = 76.0f;
    style.paddingX = 13.0f;
    style.paddingY = 7.0f;
    style.fontSize = 12.0f;
    return style;
}

struct AboutState
{
    std::shared_ptr<CssButton> check;
    // 后台已下载好安装包时出现在「自动下载更新」一行的「立即安装」。只有正式版才有。
    std::shared_ptr<CssButton> install;
    // 每秒读一次后台进度。放在这里是为了让它跟页面同生共死：页面根节点（OwnerBox）持有
    // AboutState，页面销毁时定时器随之析构并 KillTimer。放在局部变量里会在建页结束时就被
    // 析构，进度只在打开页面那一刻读一次。
    std::unique_ptr<UiTimer> progressTimer;
    std::shared_ptr<Label> status;
    std::shared_ptr<Hideable> statusBox;
};

// 收尾：恢复按钮，把结论写给用户看。下载版复用它。
inline void FinishUpdateDownload(const std::shared_ptr<AboutState> &state, const bool ok, const std::wstring &message)
{
    state->check->SetDisabled(false);
    state->check->SetText(L"检查更新");
    if (state->install)
        state->install->SetDisabled(false);
    state->status->SetText(message);
    state->status->SetRole(ok ? TextRole::Accent : TextRole::Danger);
    state->statusBox->SetVisible(true);
}

// 当前构建的版本号，按 update_channel 的规则解析。和 Server 判断「比本机新」用的是同一套。
bool CurrentChannelVersion(update_channel::Version &current)
{
    return update_channel::Parse(MSIME_PRODUCT_VERSION, current) && current.valid;
}

// 进度文件里的版本是否真比本机新。装完新版本后 Server 要等下一轮轮询才会把进度收回
// Idle，这段时间里不能再显示「等待安装」。
bool IsNewerThanCurrent(const std::string &version)
{
    update_channel::Version current;
    update_channel::Version recorded;
    return CurrentChannelVersion(current) && update_channel::Parse(version, recorded) && recorded.valid &&
           recorded.kind == current.kind && update_channel::Compare(recorded, current) > 0;
}

// 后台进度是不是「正在下载」且还新鲜。Server 每收一块就刷新 updated_at；超过两分钟没动
// 说明那一轮已经死了（进程被杀、机器睡眠），不能拿它挡住用户手动下载。
bool BackgroundIsDownloading(const update_channel::DownloadProgress &progress, const std::string &version)
{
    if (progress.state != update_channel::DownloadProgress::State::Downloading || progress.version != version)
        return false;
    const auto now = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    return progress.updated_at <= now && now - progress.updated_at < 120;
}

// 下载线程上的收尾：先用发布资产的摘要重新核对一遍磁盘上的文件，摘要对不上就拒绝
// 安装；发布包带受信任签名时（require_signature，本 fork 不带）还要在启动前验证签名，
// 再拉起安装程序。整段都在后台线程上跑：100 MB 的摘要加一遍 WinVerifyTrust（杀毒
// 软件还会跟着扫）放在窗口线程上会让设置窗口卡住好几秒。只读句柄一直拿到安装程序
// 退出，向导回读 setup.exe 期间别人改不了也删不掉。接下来是 UAC 和 Inno Setup 自己
// 的界面，每一步仍由用户确认。
//
// 返回「状态\n说明」：状态是 ok / err / cancel，交给窗口线程显示。
std::string VerifyAndLaunchInstaller(const std::filesystem::path &path, const std::string &expected_digest,
                                     const bool require_signature)
{
    HANDLE file = INVALID_HANDLE_VALUE;
    if (!update_download::OpenVerifiedInstaller(path, expected_digest, file))
        return "err\n安装包在打开前核对失败，请重试";
    const update_download::SignatureCheck signature =
        require_signature ? update_download::VerifyAuthenticode(path) : update_download::SignatureCheck::Valid;
    if (signature == update_download::SignatureCheck::Invalid)
    {
        CloseHandle(file);
        std::error_code ec;
        std::filesystem::remove(path, ec);
        return "err\n安装包签名校验失败，请从发布页手动下载";
    }
    if (signature == update_download::SignatureCheck::Unverifiable)
    {
        // 本机暂时建不起信任链，不是文件的问题；文件留着，下次点「检查更新」直接复用。
        CloseHandle(file);
        return "err\n暂时无法验证安装包签名（可能是网络或系统证书问题），请稍后重试";
    }
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    info.lpVerb = L"open";
    info.lpFile = path.c_str();
    const std::filesystem::path working_directory = path.parent_path();
    info.lpDirectory = working_directory.c_str();
    info.nShow = SW_SHOWNORMAL;
    const bool opened = ShellExecuteExW(&info) != FALSE;
    const DWORD launch_error = opened ? ERROR_SUCCESS : GetLastError();
    if (SUCCEEDED(com))
        CoUninitialize();
    if (!opened)
    {
        CloseHandle(file);
        // 用户在 UAC 里点了「否」：是用户的选择，不当成错误。
        if (launch_error == ERROR_CANCELLED)
            return "cancel\n已取消安装，需要时可再次点击「检查更新」";
        return "err\n安装包已下载，但无法自动打开，请重试";
    }
    update_download::HoldInstallerUntilExit(file, info.hProcess);
    return "ok\n安装包已下载并通过校验，已打开安装程序";
}

void ShowUpdateDialog(PageContext &context, const update_channel::ReleaseCandidate &release)
{
    SettingsModel *model = &context.model;
    HostServices *host = &context.host;
    auto column = std::make_shared<Column>(0.0f);
    column->Add(MakeLabel(L"发现新版本", DocStyle(16.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD), TextRole::Primary));
    auto message = MakeLabel(L"水杉 IME v" + Widen(release.version) + L" 已发布，是否前往下载？",
                             DocStyle(13.0f, DWRITE_FONT_WEIGHT_NORMAL, 1.65f, true), TextRole::Muted);
    message->SetMargin({0.0f, 10.0f, 0.0f, 0.0f});
    column->Add(message);

    // describeInstallerTrust
    if (!release.signed_installer)
    {
        auto warning = MakeLabel(L"安装包没有代码签名，SmartScreen 可能会拦截。"
                                 L"下载后请务必核对校验值，确认它就是发布页上的那一份。",
                                 DocStyle(13.0f, DWRITE_FONT_WEIGHT_NORMAL, 1.65f, true), TextRole::Danger);
        warning->SetMargin({0.0f, 10.0f, 0.0f, 0.0f});
        column->Add(warning);
    }
    if (update_download::IsSha256Hex(release.installer_sha256))
    {
        auto label = MakeLabel(L"下载后请核对 SHA256：", DocStyle(13.0f, DWRITE_FONT_WEIGHT_NORMAL, 1.65f, true),
                               TextRole::Muted);
        label->SetMargin({0.0f, 10.0f, 0.0f, 6.0f});
        column->Add(label);
        const std::wstring file =
            release.installer_name.empty() ? L"MetasequoiaIME_Setup_v<版本>.exe" : Widen(release.installer_name);
        TextStyle code = MonoStyle(11.0f);
        code.lineHeight = 1.5f;
        code.wrap = true;
        column->Add(MakeLabel(L"Get-FileHash .\\" + file + L" -Algorithm SHA256", code, TextRole::Primary));
        auto digestLabel = MakeLabel(Widen(release.installer_sha256), code, TextRole::Primary);
        digestLabel->SetMargin({0.0f, 6.0f, 0.0f, 0.0f});
        column->Add(digestLabel);
    }

    auto actions = std::make_shared<Row>(9.0f);
    actions->SetJustify(Row::Justify::End);
    actions->SetMargin({0.0f, 18.0f, 0.0f, 0.0f});
    auto later = std::make_shared<CssButton>(L"稍后", DialogButtonStyle(false));
    later->SetOnClick([host]() { host->CloseModal(); });
    actions->Add(later);
    auto download = std::make_shared<CssButton>(L"前往下载", DialogButtonStyle(true));
    const std::string releaseUrl = release.release_url;
    download->SetOnClick([host, model, releaseUrl]() {
        host->CloseModal();
        model->Post("openExternalUrl", Json(releaseUrl));
    });
    actions->Add(download);
    column->Add(actions);
    context.host.ShowModal(column);
}

// 手动检查：只回答「有没有新版本」，新版本由用户自己到发布页下载。
void CheckForUpdate(PageContext &context, const std::shared_ptr<AboutState> &state)
{
    const auto setStatus = [state](const std::wstring &message, TextRole role) {
        state->status->SetText(message);
        state->status->SetRole(role);
        state->statusBox->SetVisible(!message.empty());
    };
    update_channel::Version current;
    if (!CurrentChannelVersion(current))
    {
        setStatus(L"无法识别当前版本", TextRole::Danger);
        return;
    }
    state->check->SetDisabled(true);
    state->check->SetText(L"正在检查…");
    setStatus(L"", TextRole::Muted);
    PageContext *ctx = &context;
    RunInBackground(
        context.host.Hwnd(), []() { return FetchLatestReleaseBody(); },
        [ctx, state, current, setStatus](const std::string &body) {
            state->check->SetDisabled(false);
            state->check->SetText(L"检查更新");
            update_channel::ReleaseCandidate release;
            switch (update_channel::ResolveLatestRelease(body, current, release))
            {
            case update_channel::ReleaseStatus::Invalid:
                setStatus(L"检查失败，请稍后重试", TextRole::Danger);
                return;
            case update_channel::ReleaseStatus::UpToDate:
                setStatus(L"已是最新版本", TextRole::Accent);
                return;
            case update_channel::ReleaseStatus::Available:
                break;
            }
            setStatus(L"发现新版本 v" + Widen(release.version), TextRole::Accent);
            ShowUpdateDialog(*ctx, release);
        });
}

// 下载并校验安装包。只在正式版上真正下载，非正式版退回到 CheckForUpdate。
void DownloadUpdate(PageContext &context, const std::shared_ptr<AboutState> &state)
{
    update_channel::Version current;
    if (!CurrentChannelVersion(current))
    {
        state->status->SetText(L"无法识别当前版本");
        state->status->SetRole(TextRole::Danger);
        state->statusBox->SetVisible(true);
        return;
    }
    // 安装包下载只在正式版上开放。nightly 与 dev 构建点这个按钮仍然要能知道有没有
    // 新版本，但不去下载：它们的版本号每天变，下载下来也没有可以比较的版本。
    // 所以非正式版走 CheckForUpdate，结果落在同一块状态文字里。
    if (!update_download::IsReleaseVersion(MSIME_PRODUCT_VERSION))
    {
        CheckForUpdate(context, state);
        return;
    }
    state->check->SetDisabled(true);
    state->check->SetText(L"正在检查…");
    if (state->install)
        state->install->SetDisabled(true);
    state->status->SetText(L"正在检查更新");
    state->status->SetRole(TextRole::Muted);
    state->statusBox->SetVisible(true);

    PageContext *ctx = &context;
    std::weak_ptr<AboutState> weak = state;
    RunInBackground(
        context.host.Hwnd(), []() { return FetchLatestReleaseBody(); },
        [ctx, state, weak, current](const std::string &body) {
            update_channel::ReleaseCandidate release;
            switch (update_channel::ResolveLatestRelease(body, current, release))
            {
            case update_channel::ReleaseStatus::Invalid:
                FinishUpdateDownload(state, false, L"检查更新失败，请稍后重试");
                return;
            case update_channel::ReleaseStatus::UpToDate:
                FinishUpdateDownload(state, true, L"已是最新版本");
                return;
            case update_channel::ReleaseStatus::Available:
                break;
            }

            const std::wstring shown = Widen(release.version);
            if (!update_channel::CanAutoDownload(release) || !update_download::IsSha256Hex(release.installer_sha256))
            {
                // 这次发布没挂安装包，或者安装包没有可核对的 SHA256：不自动下载，
                // 让用户自己去发布页。
                if (state->install)
                    state->install->SetDisabled(false);
                state->check->SetDisabled(false);
                state->check->SetText(L"检查更新");
                state->status->SetText(L"发现新版本 v" + shown + L"，请到发布页下载");
                state->status->SetRole(TextRole::Accent);
                state->statusBox->SetVisible(true);
                ShowUpdateDialog(*ctx, release);
                return;
            }

            // Server 的后台下载把安装包放在数据目录的 updates/<版本>/ 下，目录名用的是
            // update_channel 规范化后的版本号。同一版本已经下好就直接复用，不重复下载；
            // 后台正在下就别再并行下一份，等它下完在「立即安装」那里装。
            if (BackgroundIsDownloading(update_channel::ReadProgress(), release.version))
            {
                FinishUpdateDownload(state, true,
                                     L"发现新版本 v" + shown + L"，后台正在下载，完成后可点击下方「立即安装」");
                state->status->SetRole(TextRole::Muted);
                return;
            }
            std::filesystem::path prepared;
            const std::filesystem::path directory = update_channel::InstallerDirectory(release.version);
            if (!directory.empty())
                prepared = directory / std::filesystem::u8path(release.installer_name);
            std::error_code exists_error;
            const bool reuse = !prepared.empty() && std::filesystem::is_regular_file(prepared, exists_error);
            state->check->SetText(reuse ? L"正在核对…" : L"正在下载…");
            state->status->SetText(reuse ? L"v" + shown + L" 已在后台下载好，正在核对安装包"
                                         : L"正在下载 v" + shown + L"，稍等几分钟");
            state->status->SetRole(TextRole::Muted);

            update_download::Request request;
            request.current_version = MSIME_PRODUCT_VERSION;
            request.release_url = release.release_url;
            request.installer_url = release.installer_url;
            request.installer_name = release.installer_name;
            request.installer_sha256 = release.installer_sha256;
            request.directory = update_download::DefaultDirectory();
            const bool signed_installer = release.signed_installer;
            // 下载、核对与拉起安装程序都在后台线程上跑，进度只能靠结束后一次性回报；
            // 返回一个编码过的结果串（状态\n说明）交给窗口线程。
            RunInBackground(
                ctx->host.Hwnd(),
                [request, signed_installer, prepared]() {
                    // 后台下好的那份摘要对得上就直接用；对不上（没下完、被换掉）就照常下载
                    // 到临时目录，不去动 Server 的文件。
                    if (!prepared.empty() && update_download::FileMatchesDigest(prepared, request.installer_sha256))
                        return VerifyAndLaunchInstaller(prepared, request.installer_sha256, signed_installer);
                    const update_download::Result result = update_download::Download(request);
                    if (result.outcome != update_download::Outcome::Ok)
                        return std::string("err\n") +
                               (result.message.empty() ? std::string("下载失败") : result.message);
                    update_download::PruneOldInstallers(request.directory, request.installer_name);
                    return VerifyAndLaunchInstaller(result.path, request.installer_sha256, signed_installer);
                },
                [weak](const std::string &encoded) {
                    const std::shared_ptr<AboutState> locked = weak.lock();
                    if (!locked)
                        return;
                    const size_t split = encoded.find('\n');
                    const std::string status = encoded.substr(0, split);
                    const std::string note = split == std::string::npos ? std::string() : encoded.substr(split + 1);
                    if (status == "cancel")
                    {
                        FinishUpdateDownload(locked, true, Widen(note));
                        locked->status->SetRole(TextRole::Muted);
                        return;
                    }
                    FinishUpdateDownload(locked, status == "ok", Widen(note.empty() ? std::string("下载失败") : note));
                });
        });
}
} // namespace

VisualPtr BuildAboutPage(PageContext &context)
{
    PageBuilder page(L"关于");
    page.SetTitleRole(TextRole::Secondary);
    SettingsModel *model = &context.model;
    const auto openUrl = [model](const std::string &url) { model->Post("openExternalUrl", Json(url)); };

    // .about-hero: mark, then eyebrow / title / text, gap 20px. The eyebrow is uppercased.
    auto heroRow = std::make_shared<Row>(20.0f);
    heroRow->Add(std::make_shared<AboutMark>());
    heroRow->Add(MakeDocumentHero(L"METASEQUOIA IME", L"水杉 IME", L"为现代 Windows 桌面体验打造的开放中文输入法。"),
                 1.0f);
    page.AddRaw(std::make_shared<PaddedSection>(heroRow, Thickness{28.0f, 26.0f, 28.0f, 26.0f}));

    // .about-links: no vertical padding, rows of 66px.
    auto state = std::make_shared<AboutState>();
    auto links = std::make_shared<Column>(0.0f);
    {
        auto left = std::make_shared<Column>(0.0f);
        left->Add(MakeLabel(L"当前版本", DocStyle(13.0f, DWRITE_FONT_WEIGHT_MEDIUM), TextRole::Primary));
        auto version = MakeLabel(Widen(kShownVersion), DocStyle(12.0f), TextRole::Muted);
        version->SetMargin({0.0f, 5.0f, 0.0f, 0.0f});
        left->Add(version);
        state->status = MakeLabel(L"", DocStyle(11.0f), TextRole::Muted);
        state->status->SetMinHeight(16.0f);
        state->statusBox = std::make_shared<Hideable>(state->status, false);
        state->statusBox->SetMargin({0.0f, 3.0f, 0.0f, 0.0f});
        left->Add(state->statusBox);
        // .about-update-button: padding 7px 13px, fully rounded, 12px; border-strong on
        // hover and pressed down 1px, like .default-ime-button.
        CssButton::Style style;
        style.paddingX = 13.0f;
        style.paddingY = 7.0f;
        style.radius = 99.0f;
        style.fontSize = 12.0f;
        style.transitionMs = 150.0;
        style.pressShift = true;
        style.disabledOpacity = 0.65f;
        state->check = std::make_shared<CssButton>(L"检查更新", style);
        PageContext *ctx = &context;
        std::weak_ptr<AboutState> weak = state;
        state->check->SetOnClick([ctx, weak]() {
            if (auto locked = weak.lock())
                DownloadUpdate(*ctx, locked);
        });
        links->Add(std::make_shared<AboutRow>(left, state->check, false));
    }
    // 自动下载是一个独立设置行，不塞进上面的按钮行：它改的是后台行为，和「现在检查一次」
    // 是两件事。只有正式版参与自动更新，dev 与 nightly 渲染出来只会是个勾了也没用的开关。
    if (update_download::IsReleaseVersion(MSIME_PRODUCT_VERSION))
    {
        auto left = std::make_shared<Column>(0.0f);
        left->Add(MakeLabel(L"自动下载更新", DocStyle(13.0f, DWRITE_FONT_WEIGHT_MEDIUM), TextRole::Primary));
        auto detail = MakeLabel(L"发现新版本时由输入法后台下载并校验，下载完成后在这里提示安装，不会弹窗打扰",
                                DocStyle(12.0f), TextRole::Muted);
        detail->SetMargin({0.0f, 5.0f, 0.0f, 0.0f});
        left->Add(detail);
        // 后台进度：Server 每收到一块数据就更新一次 progress.txt，这里定时读。
        // 页面不显示时定时器也会继续跑，但只读一个小文件，不值得为它做启停。
        auto progressLabel = MakeLabel(L"", DocStyle(11.0f), TextRole::Muted);
        auto progressBox = std::make_shared<Hideable>(progressLabel, false);
        progressBox->SetMargin({0.0f, 3.0f, 0.0f, 0.0f});
        left->Add(progressBox);
        // 下载好之后的「立即安装」。走和「检查更新」同一条路：重新取发布信息拿摘要，发现
        // 数据目录里已有这一版就直接核对、拉起安装程序，不会再下一遍。这期间又发布了更新的
        // 版本时，它会去下那个更新的版本，这正是想要的结果。
        CssButton::Style installStyle;
        installStyle.look = CssButton::Look::Accent;
        // 比「检查更新」小一号：它挂在说明文字下面，是行内的次级动作。
        installStyle.paddingX = 10.0f;
        installStyle.paddingY = 3.0f;
        installStyle.radius = 99.0f;
        installStyle.fontSize = 11.0f;
        installStyle.transitionMs = 150.0;
        installStyle.pressShift = true;
        installStyle.disabledOpacity = 0.65f;
        state->install = std::make_shared<CssButton>(L"立即安装", installStyle);
        {
            PageContext *ctx = &context;
            std::weak_ptr<AboutState> weakState = state;
            state->install->SetOnClick([ctx, weakState]() {
                const std::shared_ptr<AboutState> locked = weakState.lock();
                if (locked && !locked->install->IsDisabled())
                    DownloadUpdate(*ctx, locked);
            });
        }
        auto installBox = std::make_shared<Hideable>(state->install, false);
        installBox->SetMargin({0.0f, 6.0f, 0.0f, 0.0f});
        auto installRow = std::make_shared<Row>(0.0f);
        installRow->Add(installBox);
        left->Add(installRow);
        // 只持有弱引用：timer 每跑一次就拿一次标签，页面没了就不再碰它，也不会拖住页面。
        std::weak_ptr<Label> weakLabel = progressLabel;
        std::weak_ptr<Hideable> weakBox = progressBox;
        std::weak_ptr<Hideable> weakInstallBox = installBox;
        const auto refresh = [model, weakLabel, weakBox, weakInstallBox]() {
            const std::shared_ptr<Label> label = weakLabel.lock();
            const std::shared_ptr<Hideable> box = weakBox.lock();
            const std::shared_ptr<Hideable> install = weakInstallBox.lock();
            if (!label || !box || !install)
                return false;
            update_channel::DownloadProgress progress = update_channel::ReadProgress();
            // 进度里的版本已经不比本机新（刚装完，Server 还没轮到收尾），按没有处理。
            if (progress.state != update_channel::DownloadProgress::State::Idle &&
                !IsNewerThanCurrent(progress.version))
                progress.state = update_channel::DownloadProgress::State::Idle;
            // 自动下载关着时这一行不再提示任何更新状态：进度、失败原因和「立即安装」都收起。
            // 已经下好的安装包留在数据目录，「检查更新」发现同一版本时仍会直接复用它。
            if (!model->GetBool("appearance.auto_download_update", false))
                progress.state = update_channel::DownloadProgress::State::Idle;
            install->SetVisible(progress.state == update_channel::DownloadProgress::State::Ready);
            std::wstring text;
            TextRole role = TextRole::Muted;
            switch (progress.state)
            {
            case update_channel::DownloadProgress::State::Downloading: {
                text = L"正在下载 v" + Widen(progress.version);
                if (progress.total > 0)
                {
                    const auto percent = static_cast<unsigned>(progress.received * 100 / progress.total);
                    text += L"：" + std::to_wstring(percent) + L"%";
                }
                else if (progress.received > 0)
                {
                    text += L"：" + std::to_wstring(progress.received / (1024 * 1024)) + L" MB";
                }
                break;
            }
            case update_channel::DownloadProgress::State::Ready:
                text = L"新版本 v" + Widen(progress.version) + L" 已下载并通过校验，点击「立即安装」开始更新";
                role = TextRole::Accent;
                break;
            case update_channel::DownloadProgress::State::Failed:
                text = L"上次自动下载失败：" + Widen(progress.reason);
                role = TextRole::Danger;
                break;
            case update_channel::DownloadProgress::State::Idle:
            default:
                break;
            }
            label->SetText(text);
            label->SetRole(role);
            box->SetVisible(!text.empty());
            return true;
        };
        refresh();
        // 每秒读一次进度：后台下载的百分比、下载完成后出现「立即安装」都靠它。tick 里只拿
        // 弱引用，不会反过来拖住页面。
        state->progressTimer = std::make_unique<UiTimer>(context.host.Hwnd(), 1000, [refresh]() { refresh(); });
        // 建页时配置快照可能还没到，开关读到的是默认值；快照到了、或用户拨了开关，立刻重算
        // 一次，不必等下一秒。
        context.OnConfig([refresh]() { refresh(); });
        links->Add(std::make_shared<AboutRow>(
            left, BindToggle(context, "appearance.auto_download_update", [refresh](bool) { refresh(); }), false));
    }
    struct Link
    {
        const wchar_t *title;
        const wchar_t *detail;
        const char *url;
    };
    const std::string licenseUrl = RepositoryFileUrl("LICENSE");
    const std::string privacyUrl = RepositoryFileUrl("PRIVACY.md");
    const Link documents[] = {
        // The space before the detail <span> belongs to the title text.
        {L"官网 ", L"msime.app", kWebsiteUrl},
        {L"开源许可协议", nullptr, licenseUrl.c_str()},
        {L"隐私政策", nullptr, privacyUrl.c_str()},
    };
    for (size_t i = 0; i < std::size(documents); ++i)
    {
        auto title = MakeLabel(documents[i].title, DocStyle(13.0f, DWRITE_FONT_WEIGHT_MEDIUM), TextRole::Primary);
        auto titleRow = std::make_shared<Row>(8.0f);
        titleRow->SetAlign(Row::Align::End);
        titleRow->Add(title);
        if (documents[i].detail)
            titleRow->Add(MakeLabel(documents[i].detail, DocStyle(12.0f), TextRole::Muted));
        auto arrow = MakeLabel(L"↗", DocStyle(16.0f), TextRole::Muted);
        auto row = std::make_shared<AboutRow>(titleRow, arrow, i + 1 == std::size(documents));
        const std::string url = documents[i].url;
        row->SetOnClick([openUrl, url]() { openUrl(url); }, title);
        links->Add(row);
    }
    auto linksSection = std::make_shared<PaddedSection>(links, Thickness{24.0f, 0.0f, 24.0f, 0.0f});
    page.AddRaw(linksSection);
    // The button's handler only holds the state weakly (the state holds the button), so
    // the page has to own it or the first click finds it gone.
    return std::make_shared<OwnerBox>(page.Build(), state);
}
} // namespace native_settings
