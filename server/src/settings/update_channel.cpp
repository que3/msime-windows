#include "settings/update_channel.h"

#include "utils/common_utils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <regex>

namespace update_channel
{
namespace
{
// 主版本只接受数字段；预发布标签是第一个 '-' 之后的全部内容，'+' 之后视为构建元数据和
// 版本比较无关，直接丢掉。允许前导的 v/V，因为标签和安装包名都这么写。
constexpr char kVersionPattern[] = R"(^\s*[vV]?(\d+(?:\.\d+)*)(?:-([0-9A-Za-z.-]+))?(?:\+[0-9A-Za-z.-]+)?\s*$)";
constexpr char kInstallerNamePattern[] = R"(^MetasequoiaIME_Setup_v[\w.-]+\.exe$)";
constexpr char kTagCharacters[] = R"([\w.+-]+)";

// 把一段字面文本转成正则里的字面量：仓库名里有 '.' 和 '-'。
std::string EscapeRegex(const std::string &literal)
{
    std::string escaped;
    escaped.reserve(literal.size() * 2);
    for (const char ch : literal)
    {
        if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_')
            escaped.push_back('\\');
        escaped.push_back(ch);
    }
    return escaped;
}

// https://github.com/<owner>/<repo> 的正则前缀。GitHub 不区分 owner/repo 的大小写，而 API
// 返回的是仓库当前的规范写法，所以匹配时用 icase，不把锁死大小写当成安全措施。
std::string RepositoryUrlPattern()
{
    return R"(https://github\.com/)" + EscapeRegex(kReleaseRepositorySlug);
}

bool JsonString(const nlohmann::json &object, const char *key, std::string &value)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string())
        return false;
    value = it->get<std::string>();
    return true;
}

// 可选的布尔字段：缺失按 fallback，类型不对返回 false 让调用方判整条数据无效。
bool JsonOptionalBool(const nlohmann::json &object, const char *key, bool fallback, bool &value)
{
    const auto it = object.find(key);
    if (it == object.end() || it->is_null())
    {
        value = fallback;
        return true;
    }
    if (!it->is_boolean())
        return false;
    value = it->get<bool>();
    return true;
}

// "sha256:<64 位十六进制>" → 小写十六进制；别的算法、别的形状返回空串。
std::string Sha256FromDigest(const std::string &digest)
{
    static const std::regex pattern(R"(^sha256:([0-9A-Fa-f]{64})$)");
    std::smatch match;
    if (!std::regex_match(digest, match, pattern))
        return {};
    std::string hex = match[1].str();
    std::transform(hex.begin(), hex.end(), hex.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return hex;
}

bool EqualsIgnoreCase(const std::string &left, const std::string &right)
{
    return left.size() == right.size() &&
           std::equal(left.begin(), left.end(), right.begin(),
                      [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); });
}

bool SplitPrerelease(const std::string &prerelease, std::vector<std::string> &identifiers)
{
    identifiers.clear();
    size_t start = 0;
    while (start <= prerelease.size())
    {
        const size_t dot = prerelease.find('.', start);
        const size_t end = dot == std::string::npos ? prerelease.size() : dot;
        if (end == start)
            return false; // 空的标识符（开头、结尾或连续两个点）
        identifiers.push_back(prerelease.substr(start, end - start));
        if (dot == std::string::npos)
            break;
        start = dot + 1;
    }
    return !identifiers.empty();
}

bool AllDigits(const std::string &text)
{
    if (text.empty())
        return false;
    // 同时挡住超长数字段：下面用 long 累加，超过 18 位必然溢出，直接判为无效，
    // 而不是抛 std::out_of_range 穿透到轮询线程里把 Server 打崩。
    if (text.size() > 18)
        return false;
    for (const unsigned char ch : text)
        if (!std::isdigit(ch))
            return false;
    return true;
}

bool ParseVersionNumber(const std::string &text, long &value)
{
    // 手动累加而不是 std::stol：后者在超范围时会抛异常，而这条路径上的输入来自网络，
    // 不能让它把常驻的 Server 打崩。18 位十进制数字不可能溢出 int64。
    if (!AllDigits(text))
        return false;
    value = 0;
    for (const char ch : text)
        value = value * 10 + (ch - '0');
    return true;
}

int CompareIdentifier(const std::string &left, const std::string &right)
{
    const bool leftNumeric = AllDigits(left);
    const bool rightNumeric = AllDigits(right);
    if (leftNumeric && rightNumeric)
    {
        // 先比长度再比字典序，避免长数字溢出 long；前导零按数值处理。
        std::string a = left;
        std::string b = right;
        while (a.size() > 1 && a.front() == '0')
            a.erase(a.begin());
        while (b.size() > 1 && b.front() == '0')
            b.erase(b.begin());
        if (a.size() != b.size())
            return a.size() < b.size() ? -1 : 1;
        if (a != b)
            return a < b ? -1 : 1;
        return 0;
    }
    // 数字标识符恒小于字母标识符，这是 semver 的定义。
    if (leftNumeric != rightNumeric)
        return leftNumeric ? -1 : 1;
    if (left == right)
        return 0;
    return left < right ? -1 : 1;
}

// 进度文件里的数字字段。读不通就当 0，那种文件不值得报错。
std::uint64_t ParseUnsigned(const std::string &text)
{
    std::uint64_t value = 0;
    if (text.empty())
        return 0;
    for (const char ch : text)
    {
        if (ch < '0' || ch > '9')
            return 0;
        value = value * 10 + static_cast<std::uint64_t>(ch - '0');
    }
    return value;
}
} // namespace

bool Parse(const std::string &text, Version &version)
{
    version = Version{};
    static const std::regex pattern(kVersionPattern);
    std::smatch match;
    if (!std::regex_match(text, match, pattern))
        return false;

    version.valid = true;
    const std::string core = match[1].str();
    size_t start = 0;
    while (start <= core.size())
    {
        const size_t dot = core.find('.', start);
        const std::string segment = dot == std::string::npos ? core.substr(start) : core.substr(start, dot - start);
        long number = 0;
        if (!ParseVersionNumber(segment, number))
        {
            version = Version{};
            return false;
        }
        version.parts.push_back(number);
        if (dot == std::string::npos)
            break;
        start = dot + 1;
    }
    version.text = core;
    if (match[2].matched)
    {
        version.prerelease = match[2].str();
        version.text += "-" + version.prerelease;
        const size_t dot = version.prerelease.find('.');
        version.label = version.prerelease.substr(0, dot);
    }
    if (version.label == "nightly")
        version.kind = Kind::Nightly;
    else if (version.label == "dev")
        version.kind = Kind::Dev;
    else if (!version.label.empty())
    {
        // 认不出的预发布标签（例如 -beta）不属于任何通道，不参与更新比较。
        version = Version{};
        return false;
    }
    else
    {
        version.kind = Kind::Release;
    }
    return true;
}

int Compare(const Version &left, const Version &right)
{
    const size_t length = (std::max)(left.parts.size(), right.parts.size());
    for (size_t i = 0; i < length; ++i)
    {
        const long l = i < left.parts.size() ? left.parts[i] : 0;
        const long r = i < right.parts.size() ? right.parts[i] : 0;
        if (l != r)
            return l < r ? -1 : 1;
    }
    // 主版本相同：无预发布标签的一方更大，所以 0.7.1 > 0.7.1-nightly.…。
    if (left.prerelease.empty() != right.prerelease.empty())
        return left.prerelease.empty() ? 1 : -1;
    if (left.prerelease.empty())
        return 0;

    std::vector<std::string> a;
    std::vector<std::string> b;
    SplitPrerelease(left.prerelease, a);
    SplitPrerelease(right.prerelease, b);
    const size_t count = (std::min)(a.size(), b.size());
    for (size_t i = 0; i < count; ++i)
    {
        const int order = CompareIdentifier(a[i], b[i]);
        if (order != 0)
            return order;
    }
    if (a.size() != b.size())
        return a.size() < b.size() ? -1 : 1;
    return 0;
}

bool SupportsAutoUpdate(const Version &current)
{
    return current.valid && current.kind != Kind::Dev;
}

const char *ChannelNameOf(const std::string &version)
{
    Version parsed;
    if (!Parse(version, parsed) || !SupportsAutoUpdate(parsed))
        return "";
    return parsed.kind == Kind::Nightly ? "nightly" : "release";
}

std::string RepositoryUrl()
{
    return std::string("https://github.com/") + kReleaseRepositorySlug;
}

std::string ReleasesPageUrl()
{
    return RepositoryUrl() + "/releases";
}

std::string LatestReleaseApiUrl()
{
    return std::string("https://api.github.com/repos/") + kReleaseRepositorySlug + "/releases/latest";
}

std::string TagFromReleaseUrl(const std::string &url)
{
    static const std::regex pattern("^" + RepositoryUrlPattern() + "/releases/tag/(" + kTagCharacters + ")$",
                                    std::regex::icase);
    std::smatch match;
    if (!std::regex_match(url, match, pattern))
        return {};
    return match[1].str();
}

bool IsInstallerName(const std::string &name)
{
    static const std::regex pattern(kInstallerNamePattern, std::regex::icase);
    return name.size() <= 120 && std::regex_match(name, pattern);
}

bool IsReleaseAssetUrl(const std::string &url, const std::string &tag, const std::string &asset_name)
{
    static const std::regex pattern(
        "^" + RepositoryUrlPattern() + "/releases/download/(" + kTagCharacters + R"()/([^/?#]+)$)", std::regex::icase);
    std::smatch match;
    // 仓库部分大小写不敏感，tag 与文件名必须逐字一致。
    return !tag.empty() && !asset_name.empty() && std::regex_match(url, match, pattern) && match[1].str() == tag &&
           match[2].str() == asset_name;
}

ReleaseStatus ResolveLatestRelease(const std::string &body, const Version &current, ReleaseCandidate &candidate)
{
    candidate = ReleaseCandidate{};
    if (!current.valid)
        return ReleaseStatus::Invalid;
    const nlohmann::json release = nlohmann::json::parse(body, nullptr, false);
    if (!release.is_object())
        return ReleaseStatus::Invalid;

    // latest 接口本来就不返回草稿和预发布；哪天有人把地址换成 releases 列表的第一项，
    // 这两个标志就是唯一的防线。
    bool draft = false;
    bool prerelease = false;
    if (!JsonOptionalBool(release, "draft", false, draft) ||
        !JsonOptionalBool(release, "prerelease", false, prerelease) || draft || prerelease)
    {
        return ReleaseStatus::Invalid;
    }

    std::string tag;
    std::string release_url;
    if (!JsonString(release, "tag_name", tag) || !JsonString(release, "html_url", release_url))
        return ReleaseStatus::Invalid;
    Version latest;
    // Parse 会拒绝 -beta 这类不属于任何通道的标签；nightly / dev 的 tag 也不是正式发布。
    if (!Parse(tag, latest) || !latest.valid || latest.kind != Kind::Release)
        return ReleaseStatus::Invalid;
    // 发布页必须是本仓库的、且就是这个 tag 的页面，避免响应里塞一个任意地址让用户去点。
    if (TagFromReleaseUrl(release_url) != tag)
        return ReleaseStatus::Invalid;

    // 正式版与正式版按完整规则比；dev / nightly 只比数字段，同号的正式版不算「更新」。
    Version baseline = current;
    if (baseline.kind != Kind::Release)
    {
        baseline.prerelease.clear();
        baseline.label.clear();
    }
    if (Compare(latest, baseline) <= 0)
        return ReleaseStatus::UpToDate;

    candidate.version = latest.text;
    candidate.tag = tag;
    candidate.release_url = release_url;

    const auto assets = release.find("assets");
    if (assets == release.end() || !assets->is_array())
        return ReleaseStatus::Available;
    // 同一个 Release 上可能还挂着轻量包、带符号的包；自动更新只要完整包，它的名字是确定的。
    const std::string expected_name = "MetasequoiaIME_Setup_v" + latest.text + ".exe";
    const nlohmann::json *chosen = nullptr;
    for (const nlohmann::json &asset : *assets)
    {
        std::string name;
        if (!asset.is_object() || !JsonString(asset, "name", name) || !IsInstallerName(name))
            continue;
        if (EqualsIgnoreCase(name, expected_name))
        {
            chosen = &asset;
            break;
        }
        if (chosen == nullptr)
            chosen = &asset;
    }
    if (chosen == nullptr)
        return ReleaseStatus::Available;

    std::string name;
    std::string url;
    JsonString(*chosen, "name", name);
    if (!JsonString(*chosen, "browser_download_url", url) || !IsReleaseAssetUrl(url, tag, name))
        return ReleaseStatus::Available;
    candidate.installer_name = name;
    candidate.installer_url = url;
    std::string digest;
    if (JsonString(*chosen, "digest", digest))
        candidate.installer_sha256 = Sha256FromDigest(digest);
    const auto size = chosen->find("size");
    if (size != chosen->end() && size->is_number_unsigned())
        candidate.installer_size = size->get<std::uint64_t>();
    return ReleaseStatus::Available;
}

bool CanAutoDownload(const ReleaseCandidate &candidate)
{
    return !candidate.installer_name.empty() && !candidate.installer_url.empty() &&
           candidate.installer_sha256.size() == 64;
}

std::filesystem::path InstallerDirectory(const std::string &version)
{
    // 版本号直接当目录名，必须先挡掉路径穿越：只允许字母数字和 . + -，不能以点开头。
    static const std::regex safe(R"(^[0-9A-Za-z][0-9A-Za-z.+-]*$)");
    if (!std::regex_match(version, safe))
        return {};
    const std::wstring data = CommonUtils::get_ime_data_path_w();
    if (data.empty())
        return {};
    return std::filesystem::path(data) / std::filesystem::path(L"updates") / std::filesystem::path(version);
}

std::filesystem::path ProgressPath()
{
    const std::wstring data = CommonUtils::get_ime_data_path_w();
    if (data.empty())
        return {};
    return std::filesystem::path(data) / std::filesystem::path(L"updates") / std::filesystem::path(L"progress.txt");
}

DownloadProgress ReadProgress()
{
    DownloadProgress progress;
    const std::filesystem::path path = ProgressPath();
    if (path.empty())
        return progress;
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return progress;

    std::map<std::string, std::string> fields;
    std::string line;
    while (std::getline(file, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const size_t equals = line.find('=');
        if (equals == std::string::npos)
            continue;
        fields[line.substr(0, equals)] = line.substr(equals + 1);
    }

    const std::string state = fields["state"];
    if (state == "downloading")
        progress.state = DownloadProgress::State::Downloading;
    else if (state == "ready")
        progress.state = DownloadProgress::State::Ready;
    else if (state == "failed")
        progress.state = DownloadProgress::State::Failed;
    else
        return progress; // 认不出来的状态按 Idle 处理，宁可不显示也不显示错

    progress.version = fields["version"];
    progress.reason = fields["reason"];
    progress.received = ParseUnsigned(fields["received"]);
    progress.total = ParseUnsigned(fields["total"]);
    progress.updated_at = ParseUnsigned(fields["updated_at"]);
    return progress;
}

void WriteProgress(const DownloadProgress &progress)
{
    const std::filesystem::path path = ProgressPath();
    if (path.empty())
        return;
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::string text;
    switch (progress.state)
    {
    case DownloadProgress::State::Downloading:
        text += "state=downloading\n";
        break;
    case DownloadProgress::State::Ready:
        text += "state=ready\n";
        break;
    case DownloadProgress::State::Failed:
        text += "state=failed\n";
        break;
    case DownloadProgress::State::Idle:
    default:
        text += "state=idle\n";
        break;
    }
    text += "version=" + progress.version + "\n";
    text += "received=" + std::to_string(progress.received) + "\n";
    text += "total=" + std::to_string(progress.total) + "\n";
    text += "reason=" + progress.reason + "\n";
    text += "updated_at=" + std::to_string(progress.updated_at) + "\n";

    std::filesystem::path temporary = path;
    temporary += L".tmp";
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        if (!file)
            return;
        file << text;
    }
    // 改名是原子的：读的一侧要么看到旧内容，要么看到完整的新内容。
    if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        std::filesystem::remove(temporary, ec);
}
} // namespace update_channel
