#include "tests/includes/test_framework.h"
#include "tests/includes/test_utf8_path.h"

#include "settings/native/native_settings_update_download.h"
#include "settings/update_channel.h"

#include <Windows.h>

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>

namespace
{
using update_channel::Compare;
using update_channel::Kind;
using update_channel::ReleaseCandidate;
using update_channel::ReleaseStatus;
using update_channel::Version;

Version Parsed(const std::string &text)
{
    Version version;
    REQUIRE(update_channel::Parse(text, version));
    return version;
}

// 测试里的地址一律从仓库常量拼出来：换仓库只改 kReleaseRepositorySlug，这些用例不该跟着改。
std::string ReleasePage(const std::string &tag)
{
    return update_channel::RepositoryUrl() + "/releases/tag/" + tag;
}

std::string AssetUrl(const std::string &tag, const std::string &name)
{
    return update_channel::RepositoryUrl() + "/releases/download/" + tag + "/" + name;
}

nlohmann::json Asset(const std::string &tag, const std::string &name, const std::string &digest)
{
    nlohmann::json asset = {{"name", name}, {"browser_download_url", AssetUrl(tag, name)}, {"size", 73400320}};
    if (!digest.empty())
        asset["digest"] = digest;
    return asset;
}

// GitHub Releases API（releases/latest）响应里更新检查用到的那几个字段。
nlohmann::json Release(const std::string &tag)
{
    return {{"tag_name", tag},
            {"html_url", ReleasePage(tag)},
            {"draft", false},
            {"prerelease", false},
            {"assets", nlohmann::json::array()}};
}

const std::string kDigest = "321b09fab2c86c1072ae35e56158d8616698af2416a8a0ffbed6dafecb6f2a38";

ReleaseStatus Resolve(const nlohmann::json &release, const std::string &current, ReleaseCandidate &candidate)
{
    return update_channel::ResolveLatestRelease(release.dump(), Parsed(current), candidate);
}
} // namespace

TEST_CASE(update_channel_classifies_each_release_line)
{
    // 正式版没有任何预发布标签；nightly 和 dev 由 dev-build-version.py 生成，形如
    // MAJOR.MINOR.PATCH-nightly.YYYYMMDD.<短提交>。
    REQUIRE(Parsed("0.7.1").kind == Kind::Release);
    REQUIRE(Parsed("v0.7.1").kind == Kind::Release);
    REQUIRE(Parsed("0.7.1-nightly.20261022.7fa6fb1a").kind == Kind::Nightly);
    REQUIRE(Parsed("0.7.1-dev.20261022.7fa6fb1a").kind == Kind::Dev);
    REQUIRE(Parsed("0.7.1-nightly.20261022.7fa6fb1a").prerelease == "nightly.20261022.7fa6fb1a");
    REQUIRE(Parsed("0.7.1-nightly.20261022.7fa6fb1a").label == "nightly");

    // 构建元数据不参与比较。
    REQUIRE(Parsed("0.7.1+build.5").text == "0.7.1");
}

TEST_CASE(update_channel_rejects_malformed_versions)
{
    Version version;
    REQUIRE(!update_channel::Parse("", version));
    REQUIRE(!version.valid);
    REQUIRE(!update_channel::Parse("abc", version));
    REQUIRE(!update_channel::Parse("0.x.1", version));
    REQUIRE(!update_channel::Parse("0.7.1-", version));
}

TEST_CASE(update_channel_orders_versions_inside_one_line)
{
    // 正式版高于同号的预发布版本，这是 semver 的定义，也是「nightly 不会把自己认成比正式版新」
    // 的前提：nightly 只和 nightly 比，正式版只和正式版比。
    REQUIRE(Compare(Parsed("0.7.1"), Parsed("0.7.0")) > 0);
    REQUIRE(Compare(Parsed("0.7.1"), Parsed("0.7.1-nightly.20261022.7fa6fb1a")) > 0);
    REQUIRE(Compare(Parsed("0.8.0"), Parsed("0.7.9")) > 0);
    // 三段补齐：0.7 等价于 0.7.0。
    REQUIRE(Compare(Parsed("0.7"), Parsed("0.7.0")) == 0);

    const auto nightly_a = Parsed("0.7.1-nightly.20261022.7fa6fb1a");
    const auto nightly_b = Parsed("0.7.1-nightly.20261023.abcd1234");
    REQUIRE(Compare(nightly_b, nightly_a) > 0);
    // 日期相同就比提交，数字段按数值比较，与字符串长度无关。
    REQUIRE(Compare(Parsed("0.7.1-nightly.20261022.b"), Parsed("0.7.1-nightly.20261022.aa")) > 0);
}

TEST_CASE(update_channel_auto_update_only_runs_on_release_lines)
{
    // dev 构建永远不参与自动更新：它的版本号每天变，比较结果没有意义。
    REQUIRE(update_channel::SupportsAutoUpdate(Parsed("0.7.1")));
    REQUIRE(update_channel::SupportsAutoUpdate(Parsed("0.7.1-nightly.20261022.7fa6fb1a")));
    REQUIRE(!update_channel::SupportsAutoUpdate(Parsed("0.7.1-dev.20261022.7fa6fb1a")));
    Version invalid;
    REQUIRE(!update_channel::SupportsAutoUpdate(invalid));

    // 认不出的预发布标签不属于任何通道，不能被当成正式版参与自动下载。
    Version beta;
    REQUIRE(!update_channel::Parse("0.7.1-beta.3", beta));
    REQUIRE(!update_channel::SupportsAutoUpdate(beta));

    // 界面用这个名字决定渲染不渲染勾选框。
    REQUIRE_EQ(std::string(update_channel::ChannelNameOf("0.7.1")), std::string("release"));
    REQUIRE_EQ(std::string(update_channel::ChannelNameOf("0.7.1-nightly.20261022.7fa6fb1a")), std::string("nightly"));
    REQUIRE_EQ(std::string(update_channel::ChannelNameOf("0.7.1-dev.20261022.7fa6fb1a")), std::string());
    REQUIRE_EQ(std::string(update_channel::ChannelNameOf("0.7.1-beta.3")), std::string());
}

TEST_CASE(update_channel_survives_absurd_version_numbers)
{
    // 版本号来自网络。超长数字段过去会让 std::stol 抛 out_of_range，穿透到轮询线程里
    // 把常驻的 Server 打崩；现在必须只是「解析失败」。
    Version version;
    REQUIRE(!update_channel::Parse("999999999999999999999999.1", version));
    REQUIRE(!update_channel::Parse("1.99999999999999999999999.1", version));
    REQUIRE(update_channel::Parse("20261022.7.1", version));
    REQUIRE(version.parts.size() == 3);
}

TEST_CASE(update_channel_derives_every_address_from_the_repository_slug)
{
    // 仓库只写在 kReleaseRepositorySlug 一处，下面三个地址都由它拼出来。
    const std::string slug = update_channel::kReleaseRepositorySlug;
    REQUIRE(slug.find('/') != std::string::npos);
    REQUIRE_EQ(update_channel::RepositoryUrl(), "https://github.com/" + slug);
    REQUIRE_EQ(update_channel::ReleasesPageUrl(), "https://github.com/" + slug + "/releases");
    REQUIRE_EQ(update_channel::LatestReleaseApiUrl(), "https://api.github.com/repos/" + slug + "/releases/latest");
    // 不再有官网清单和镜像。
    REQUIRE(update_channel::LatestReleaseApiUrl().find("msime.app") == std::string::npos);
}

TEST_CASE(update_channel_reads_the_tag_out_of_a_release_url)
{
    REQUIRE(update_channel::TagFromReleaseUrl(ReleasePage("v0.7.1")) == "v0.7.1");
    REQUIRE(update_channel::TagFromReleaseUrl(ReleasePage("0.7.1-nightly.20261022.7fa6fb1a")) ==
            "0.7.1-nightly.20261022.7fa6fb1a");
    // GitHub 不区分 owner/repo 的大小写，API 返回的是仓库当前的规范写法；tag 原样保留。
    std::string shouting = update_channel::RepositoryUrl();
    for (size_t i = std::string("https://github.com/").size(); i < shouting.size(); ++i)
        shouting[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(shouting[i])));
    REQUIRE(update_channel::TagFromReleaseUrl(shouting + "/releases/tag/v0.7.1") == "v0.7.1");
    // 别的仓库（包括上游）、别的主机、别的路径形状一律不认。
    REQUIRE(update_channel::TagFromReleaseUrl("https://example.com/releases/tag/v1").empty());
    REQUIRE(update_channel::TagFromReleaseUrl("https://github.com/metasequoiaime/MSIME-Windows/releases/tag/v0.7.1")
                .empty());
    REQUIRE(update_channel::TagFromReleaseUrl(update_channel::RepositoryUrl() + "-evil/releases/tag/v1").empty());
    REQUIRE(update_channel::TagFromReleaseUrl(update_channel::RepositoryUrl() + "/releases/latest").empty());
    REQUIRE(update_channel::TagFromReleaseUrl(ReleasePage("v1") + "/../x").empty());
}

TEST_CASE(update_channel_only_accepts_asset_urls_of_the_same_release)
{
    const std::string name = "MetasequoiaIME_Setup_v0.15.1.exe";
    REQUIRE(update_channel::IsReleaseAssetUrl(AssetUrl("v0.15.1", name), "v0.15.1", name));
    // 另一个 tag、另一个文件名、另一个仓库或主机、带查询串，都不是「这次发布的这个资产」。
    REQUIRE(!update_channel::IsReleaseAssetUrl(AssetUrl("v0.15.0", name), "v0.15.1", name));
    REQUIRE(!update_channel::IsReleaseAssetUrl(AssetUrl("v0.15.1", "setup.exe"), "v0.15.1", name));
    REQUIRE(!update_channel::IsReleaseAssetUrl(
        "https://github.com/metasequoiaime/MSIME-Windows/releases/download/v0.15.1/" + name, "v0.15.1", name));
    REQUIRE(
        !update_channel::IsReleaseAssetUrl("https://dl.msime.app/gh/" + AssetUrl("v0.15.1", name), "v0.15.1", name));
    REQUIRE(!update_channel::IsReleaseAssetUrl(AssetUrl("v0.15.1", name) + "?x=1", "v0.15.1", name));
    REQUIRE(!update_channel::IsReleaseAssetUrl("http://github.com/" +
                                                   std::string(update_channel::kReleaseRepositorySlug) +
                                                   "/releases/download/v0.15.1/" + name,
                                               "v0.15.1", name));
    REQUIRE(!update_channel::IsReleaseAssetUrl(AssetUrl("v0.15.1", name), "", name));
}

TEST_CASE(update_release_maps_a_normal_release_to_a_downloadable_candidate)
{
    nlohmann::json release = Release("v0.15.1");
    // 资产顺序不该影响结果：完整包排在轻量包和别的附件后面也要被选中。
    release["assets"].push_back(Asset("v0.15.1", "SHA256SUMS.txt", "sha256:" + std::string(64, 'b')));
    release["assets"].push_back(
        Asset("v0.15.1", "MetasequoiaIME_Setup_v0.15.1_light.exe", "sha256:" + std::string(64, 'c')));
    release["assets"].push_back(Asset("v0.15.1", "MetasequoiaIME_Setup_v0.15.1.exe", "sha256:" + kDigest));

    ReleaseCandidate candidate;
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Available);
    REQUIRE_EQ(candidate.version, std::string("0.15.1"));
    REQUIRE_EQ(candidate.tag, std::string("v0.15.1"));
    REQUIRE_EQ(candidate.release_url, ReleasePage("v0.15.1"));
    REQUIRE_EQ(candidate.installer_name, std::string("MetasequoiaIME_Setup_v0.15.1.exe"));
    REQUIRE_EQ(candidate.installer_url, AssetUrl("v0.15.1", "MetasequoiaIME_Setup_v0.15.1.exe"));
    REQUIRE_EQ(candidate.installer_sha256, kDigest);
    REQUIRE_EQ(candidate.installer_size, std::uint64_t{73400320});
    // 本 fork 的发布包没有受信任签名：不强制 Authenticode，完整性只靠摘要。
    REQUIRE(candidate.signed_installer == update_channel::kReleasesAreSigned);
    REQUIRE(!candidate.signed_installer);
    REQUIRE(update_channel::CanAutoDownload(candidate));
    // 映射出来的东西正好是下载器要的那一条通道。
    const auto channels = native_settings::update_download::ChannelUrls(candidate.release_url, candidate.installer_url,
                                                                        candidate.installer_name);
    REQUIRE_EQ(channels.size(), size_t{1});
    REQUIRE_EQ(channels[0], candidate.installer_url);

    // digest 里的十六进制大写也认，统一成下载器要求的小写。
    std::string upper = kDigest;
    for (char &ch : upper)
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    release["assets"][2]["digest"] = "sha256:" + upper;
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Available);
    REQUIRE_EQ(candidate.installer_sha256, kDigest);
}

TEST_CASE(update_release_without_a_matching_asset_only_points_at_the_release_page)
{
    nlohmann::json release = Release("v0.15.1");
    release["assets"].push_back(Asset("v0.15.1", "source.zip", "sha256:" + kDigest));
    release["assets"].push_back(Asset("v0.15.1", "setup.exe", "sha256:" + kDigest));

    ReleaseCandidate candidate;
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Available);
    REQUIRE_EQ(candidate.version, std::string("0.15.1"));
    REQUIRE_EQ(candidate.release_url, ReleasePage("v0.15.1"));
    REQUIRE(candidate.installer_name.empty());
    REQUIRE(candidate.installer_url.empty());
    REQUIRE(candidate.installer_sha256.empty());
    REQUIRE(!update_channel::CanAutoDownload(candidate));

    // 没有 assets 字段、或者它不是数组，同样只是「有新版本，去发布页」。
    release.erase("assets");
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Available);
    REQUIRE(!update_channel::CanAutoDownload(candidate));
    release["assets"] = "oops";
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Available);
    REQUIRE(!update_channel::CanAutoDownload(candidate));

    // 名字对、下载地址却指向别处的资产不能用：不让一条响应把下载带到别的主机上。
    release["assets"] = nlohmann::json::array();
    nlohmann::json foreign = Asset("v0.15.1", "MetasequoiaIME_Setup_v0.15.1.exe", "sha256:" + kDigest);
    foreign["browser_download_url"] = "https://example.com/MetasequoiaIME_Setup_v0.15.1.exe";
    release["assets"].push_back(foreign);
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Available);
    REQUIRE(candidate.installer_url.empty());
    REQUIRE(!update_channel::CanAutoDownload(candidate));
}

TEST_CASE(update_release_asset_without_a_digest_is_never_downloaded_automatically)
{
    nlohmann::json release = Release("v0.15.1");
    release["assets"].push_back(Asset("v0.15.1", "MetasequoiaIME_Setup_v0.15.1.exe", ""));

    ReleaseCandidate candidate;
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Available);
    // 新版本是真的，安装包也认得出来，只是没有可核对的摘要。
    REQUIRE_EQ(candidate.installer_name, std::string("MetasequoiaIME_Setup_v0.15.1.exe"));
    REQUIRE(candidate.installer_sha256.empty());
    REQUIRE(!update_channel::CanAutoDownload(candidate));

    // null、别的算法、长度不对、类型不对，都等于没有。
    for (const nlohmann::json &digest :
         {nlohmann::json(nullptr), nlohmann::json("md5:d41d8cd98f00b204e9800998ecf8427e"),
          nlohmann::json("sha256:abcd"), nlohmann::json(kDigest), nlohmann::json(42)})
    {
        release["assets"][0]["digest"] = digest;
        REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Available);
        REQUIRE(candidate.installer_sha256.empty());
        REQUIRE(!update_channel::CanAutoDownload(candidate));
    }
}

TEST_CASE(update_release_ignores_drafts_and_prereleases)
{
    nlohmann::json release = Release("v0.15.1");
    release["assets"].push_back(Asset("v0.15.1", "MetasequoiaIME_Setup_v0.15.1.exe", "sha256:" + kDigest));
    ReleaseCandidate candidate;
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Available);

    release["prerelease"] = true;
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Invalid);
    REQUIRE(candidate.version.empty());
    release["prerelease"] = false;
    release["draft"] = true;
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Invalid);
    // 标志的类型不对时不猜，整条不用。
    release["draft"] = "false";
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Invalid);
}

TEST_CASE(update_release_rejects_tags_that_are_not_release_versions)
{
    ReleaseCandidate candidate;
    // 固定 tag、预发布标签、nightly / dev 版本号，都不是可以比较的正式版。
    for (const char *tag :
         {"nightly", "latest", "release-1", "v0.16.0-beta.1", "0.16.0-nightly.20261022.7fa6fb1a", "v", ""})
    {
        REQUIRE(Resolve(Release(tag), "0.15.0", candidate) == ReleaseStatus::Invalid);
        REQUIRE(candidate.version.empty());
    }
    // 字段缺失或类型不对同理，而且不能抛异常：这条路径跑在常驻进程的轮询线程上。
    nlohmann::json release = Release("v0.16.0");
    release["tag_name"] = 16;
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Invalid);
    release = Release("v0.16.0");
    release.erase("html_url");
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Invalid);
    // 发布页必须是本仓库这个 tag 的页面。
    release = Release("v0.16.0");
    release["html_url"] = "https://github.com/metasequoiaime/MSIME-Windows/releases/tag/v0.16.0";
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Invalid);
    release["html_url"] = ReleasePage("v0.17.0");
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::Invalid);
    // 不是 JSON、不是对象、API 的报错体（限流时是 {"message": ...}）。
    for (const char *body : {"", "not json", "[]", "null", R"({"message":"API rate limit exceeded"})"})
        REQUIRE(update_channel::ResolveLatestRelease(body, Parsed("0.15.0"), candidate) == ReleaseStatus::Invalid);
}

TEST_CASE(update_release_that_is_not_newer_is_up_to_date)
{
    nlohmann::json release = Release("v0.15.0");
    release["assets"].push_back(Asset("v0.15.0", "MetasequoiaIME_Setup_v0.15.0.exe", "sha256:" + kDigest));
    ReleaseCandidate candidate;
    REQUIRE(Resolve(release, "0.15.0", candidate) == ReleaseStatus::UpToDate);
    REQUIRE(candidate.version.empty());
    REQUIRE(!update_channel::CanAutoDownload(candidate));
    REQUIRE(Resolve(release, "0.15.1", candidate) == ReleaseStatus::UpToDate);
    REQUIRE(Resolve(release, "1.0.0", candidate) == ReleaseStatus::UpToDate);
    // 上游的版本号更小：从上游 0.14.1 升到本 fork 的 0.15.0 算更新。
    REQUIRE(Resolve(release, "0.14.1", candidate) == ReleaseStatus::Available);

    // dev / nightly 构建只比数字段：同号的正式版不算更新，更高的才算。
    REQUIRE(Resolve(release, "0.15.0-dev.20261022.7fa6fb1a", candidate) == ReleaseStatus::UpToDate);
    REQUIRE(Resolve(release, "0.14.9-nightly.20261022.7fa6fb1a", candidate) == ReleaseStatus::Available);
    // 本机版本认不出来时不下结论。
    REQUIRE(update_channel::ResolveLatestRelease(release.dump(), Version{}, candidate) == ReleaseStatus::Invalid);
}

TEST_CASE(update_check_puts_installers_under_the_data_directory)
{
    namespace fs = std::filesystem;
    const fs::path root = test::TempRoot() / L"update-check-directory";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    REQUIRE(!ec);

    // 数据目录由环境变量决定；测试里指向临时目录，避免碰到真实安装的位置。
    const std::wstring previous = [&] {
        DWORD needed = GetEnvironmentVariableW(L"METASEQUOIA_IME_DATA_DIR", nullptr, 0);
        std::wstring value(needed, L'\0');
        if (needed != 0)
            GetEnvironmentVariableW(L"METASEQUOIA_IME_DATA_DIR", value.data(), needed);
        if (needed != 0 && !value.empty() && value.back() == L'\0')
            value.pop_back();
        SetEnvironmentVariableW(L"METASEQUOIA_IME_DATA_DIR", root.c_str());
        return value;
    }();

    // 安装包落在 updates/<版本>/，跨进程、跨设置窗口关闭都还在。
    const fs::path directory = update_channel::InstallerDirectory("0.11.1");
    REQUIRE(!directory.empty());
    REQUIRE(directory == root / L"updates" / L"0.11.1");

    // 版本号当目录名之前先过路径穿越检查。
    REQUIRE(update_channel::InstallerDirectory("..\\..\\windows").empty());
    REQUIRE(update_channel::InstallerDirectory("../..").empty());
    REQUIRE(update_channel::InstallerDirectory(".hidden").empty());
    REQUIRE(update_channel::InstallerDirectory("").empty());

    SetEnvironmentVariableW(L"METASEQUOIA_IME_DATA_DIR", previous.empty() ? nullptr : previous.c_str());
    fs::remove_all(root, ec);
}

TEST_CASE(update_progress_round_trips_through_the_data_directory)
{
    namespace fs = std::filesystem;
    const fs::path root = test::TempRoot() / L"update-progress";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    REQUIRE(!ec);

    const std::wstring previous = [&] {
        DWORD needed = GetEnvironmentVariableW(L"METASEQUOIA_IME_DATA_DIR", nullptr, 0);
        std::wstring value(needed, L'\0');
        if (needed != 0)
            GetEnvironmentVariableW(L"METASEQUOIA_IME_DATA_DIR", value.data(), needed);
        if (needed != 0 && !value.empty() && value.back() == L'\0')
            value.pop_back();
        SetEnvironmentVariableW(L"METASEQUOIA_IME_DATA_DIR", root.c_str());
        return value;
    }();

    const fs::path path = update_channel::ProgressPath();
    REQUIRE(!path.empty());
    REQUIRE(path == root / L"updates" / L"progress.txt");

    // 没有文件时是 Idle，而不是上一次的错误。
    REQUIRE(update_channel::ReadProgress().state == update_channel::DownloadProgress::State::Idle);

    update_channel::DownloadProgress writing;
    writing.state = update_channel::DownloadProgress::State::Downloading;
    writing.version = "0.11.2";
    writing.received = 42 * 1024 * 1024;
    writing.total = 108 * 1024 * 1024;
    writing.updated_at = 1700000000;
    update_channel::WriteProgress(writing);

    const update_channel::DownloadProgress read_back = update_channel::ReadProgress();
    REQUIRE(read_back.state == update_channel::DownloadProgress::State::Downloading);
    REQUIRE_EQ(read_back.version, std::string("0.11.2"));
    REQUIRE_EQ(read_back.received, std::uint64_t{42 * 1024 * 1024});
    REQUIRE_EQ(read_back.total, std::uint64_t{108 * 1024 * 1024});
    REQUIRE_EQ(read_back.updated_at, std::uint64_t{1700000000});

    // 三种终态也要能读回来，页面靠它决定显示哪句话。
    writing.state = update_channel::DownloadProgress::State::Ready;
    writing.reason.clear();
    update_channel::WriteProgress(writing);
    REQUIRE(update_channel::ReadProgress().state == update_channel::DownloadProgress::State::Ready);

    writing.state = update_channel::DownloadProgress::State::Failed;
    writing.reason = "所有下载通道都失败了";
    update_channel::WriteProgress(writing);
    const update_channel::DownloadProgress failed = update_channel::ReadProgress();
    REQUIRE(failed.state == update_channel::DownloadProgress::State::Failed);
    REQUIRE_EQ(failed.reason, std::string("所有下载通道都失败了"));

    // 内容坏了按 Idle 处理，不抛异常：一个展示用的文件不值得让页面出错。
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << "state=nonsense\nversion=oops\n";
    }
    REQUIRE(update_channel::ReadProgress().state == update_channel::DownloadProgress::State::Idle);

    SetEnvironmentVariableW(L"METASEQUOIA_IME_DATA_DIR", previous.empty() ? nullptr : previous.c_str());
    fs::remove_all(root, ec);
}
