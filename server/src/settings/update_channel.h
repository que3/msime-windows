#pragma once

// 版本发布通道。三个通道签名方式、发布节奏和承诺都不同（见 installer/README.md），
// 所以更新检查必须知道自己在跟哪一条走：release 只跟稳定的正式版比，nightly 只跟
// nightly 通道，dev 构建不参与自动更新。
//
// 版本字符串本身就带着通道，不需要额外的配置项：正式版是 MAJOR.MINOR.PATCH，
// nightly 与 dev 由 scripts/dev-build-version.py 生成，形如
// MAJOR.MINOR.PATCH-nightly.YYYYMMDD.<短提交>。
//
// 当前只在正式版上真正下载安装包，nightly 与 dev 的判断保留在这里，是为了让
// SupportsAutoUpdate 的语义完整；见 native_settings_update_download.h 的
// IsReleaseVersion。
//
// 更新来源是本 fork 自己的 GitHub Releases，不再有官网清单（msime.app/update.json）和
// 下载镜像：最新发布从 GitHub Releases API 读，见 ResolveLatestRelease。
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace update_channel
{
// 更新来源仓库（owner/repo）。换仓库只改这一处：API 地址、发布页地址，以及所有校验
// 「这个地址是不是本仓库的发布」的规则，全部由它拼出来。
inline constexpr char kReleaseRepositorySlug[] = "que3/msime-windows";

// 本 fork 的发布包没有公网受信任的代码签名，所以安装前不强制 Authenticode 校验，完整性
// 只靠 Release 资产的 SHA256（摘要不符仍然拒绝安装）。以后有了证书，把它改成 true 就恢复
// 「下载后与启动前各验一次签名」。
inline constexpr bool kReleasesAreSigned = false;

// https://github.com/<owner>/<repo>
std::string RepositoryUrl();
// https://github.com/<owner>/<repo>/releases
std::string ReleasesPageUrl();
// https://api.github.com/repos/<owner>/<repo>/releases/latest
// GitHub 的 latest 只指向非草稿、非预发布的 Release。
std::string LatestReleaseApiUrl();

enum class Kind
{
    Release,
    Nightly,
    Dev,
};

struct Version
{
    Kind kind = Kind::Release;
    bool valid = false;
    std::string text;        // 规范化后的版本号，三段数字加可选预发布标签
    std::vector<long> parts; // 主版本三段，缺失的段在比较时按 0 处理
    std::string prerelease;  // "nightly.20261022.abcdef123456" 或 "dev.…"；正式版为空
    std::string label;       // 预发布标签的第一个标识符：nightly / dev；正式版为空
};

// 解析形如 "0.7.1"、"0.7.1-nightly.20261022.abcdef123456"、"v0.7.1-dev.…" 的字符串。
// 空串、缺主版本段、非 10 进制数字一律判为无效。
bool Parse(const std::string &text, Version &version);

// 同一通道内的版本比较，返回 -1 / 0 / 1。
//
// 预发布版本的排序规则是 semver 的一个简化：主版本相同时，有预发布标签的版本排在
// 正式版之前；两个都有标签时按标识符逐段比较，数字段按数值、其它段按字典序，
// 段数少的一方算小。跨通道不定义大小关系，调用方必须先比对通道。
int Compare(const Version &left, const Version &right);

// 这次更新检查要不要参与。自动下载只在发布通道上生效：正式版跟上正式版，
// nightly 跟上 nightly，dev 构建永远不参与。
bool SupportsAutoUpdate(const Version &current);

// 判定结果对应的通道名，供界面判断要不要渲染自动下载的勾选框：
// "release" | "nightly" | ""（dev 或无法识别，不参与自动更新）。
const char *ChannelNameOf(const std::string &version);

// 从 Release 页面地址里取出 tag，用来和候选版本号交叉核对。不是本仓库 releases/tag/
// 形式的地址返回空串。仓库名大小写不敏感（GitHub 自己就不区分），tag 原样返回。
std::string TagFromReleaseUrl(const std::string &url);

// 安装包文件名合法性：MetasequoiaIME_Setup_v<版本>.exe，大小写不敏感。
bool IsInstallerName(const std::string &name);

// 这个地址是不是本仓库某个 Release 上的那个资产：
// https://github.com/<owner>/<repo>/releases/download/<tag>/<asset_name>。
// tag 与资产名必须逐字一致，别的仓库、别的主机一律不认。
bool IsReleaseAssetUrl(const std::string &url, const std::string &tag, const std::string &asset_name);

// GitHub Releases API 的一条发布，映射成更新检查要用的东西。
struct ReleaseCandidate
{
    std::string version;          // 规范化后的版本号（tag 去掉前缀 v），也用来命名下载目录
    std::string tag;              // 原始 tag，例如 v0.15.0
    std::string release_url;      // 发布页（html_url），用户可以在浏览器里打开
    std::string installer_name;   // 安装包资产名；没有可用的资产时为空
    std::string installer_url;    // 安装包下载地址（browser_download_url）
    std::string installer_sha256; // 资产 digest 里的 SHA256，小写十六进制；没有 digest 时为空
    std::uint64_t installer_size = 0;
    bool signed_installer = kReleasesAreSigned; // 是否要求 Authenticode
};

enum class ReleaseStatus
{
    Invalid, // 响应不可用：不是 JSON、草稿或预发布、tag 解析不出版本、发布页不是本仓库的
    UpToDate,  // 最新发布不比本机新
    Available, // 有新版本，candidate 已填好
};

// 把 GET LatestReleaseApiUrl() 的响应体映射成更新候选。纯函数，不联网、不读配置。
//
//   版本     = tag_name 去掉前缀 v，必须是正式版号（带 -beta 之类预发布标签的不认）；
//   发布页   = html_url，必须是本仓库 releases/tag/<tag_name>；
//   安装包   = assets[] 里名字是 MetasequoiaIME_Setup_v<版本>.exe 的那个（没有同名的，退而取
//              第一个符合 IsInstallerName 的），下载地址用它的 browser_download_url，
//              SHA256 用它的 digest（"sha256:<hex>"）。
//
// 任何一处不合法都判 Invalid，不让一条坏数据变成下载。本机是 dev / nightly 构建时只比
// 数字段（它们不参与自动下载，只在手动检查时回答「有没有更新的正式版」）。
//
// Available 不代表能自动下载：没有匹配的资产或它的下载地址不是本仓库的，installer_name 与
// installer_url 留空；资产没有 SHA256 digest，installer_sha256 留空。这两种情况调用方只能
// 提示有新版本并引导用户去发布页。用 CanAutoDownload 判断。
ReleaseStatus ResolveLatestRelease(const std::string &body, const Version &current, ReleaseCandidate &candidate);

// 候选是否具备自动下载的全部条件：资产名、本仓库的下载地址、SHA256 三样齐全。
bool CanAutoDownload(const ReleaseCandidate &candidate);

// 后台下载把安装包放在数据目录的 updates/<版本>/ 下。版本号直接当目录名，所以这里
// 先挡掉路径穿越；版本号不可用或数据目录未知时返回空。
std::filesystem::path InstallerDirectory(const std::string &version);

// 后台下载的进度。设置页靠它显示「正在下载 42%（约 12 分钟）」，Server 每收到一块
// 数据就更新一次。数值只用于展示，不参与任何安全判断。
struct DownloadProgress
{
    enum class State
    {
        Idle,        // 没在下载，也没有已完成的包
        Downloading, // 正在下载
        Ready,       // 已经下好并校验通过，等待用户安装
        Failed,      // 最近一次失败，reason 里是原因
    };

    State state = State::Idle;
    std::string version;          // 目标版本号
    std::uint64_t received = 0;   // 已收字节
    std::uint64_t total = 0;      // 服务端声明的总长；0 表示没声明
    std::string reason;           // Failed 时的中文原因
    std::uint64_t updated_at = 0; // 最后一次写入的 Unix 秒，用来判断状态是不是旧的
};

// 进度文件路径：数据目录下的 updates/progress.txt。数据目录不可用时返回空。
std::filesystem::path ProgressPath();

// 读进度。文件不存在或内容损坏时返回 Idle，绝不因此报错。
DownloadProgress ReadProgress();

// 写进度。走临时文件加改名，读的一侧不会看到半截内容。
void WriteProgress(const DownloadProgress &progress);
} // namespace update_channel