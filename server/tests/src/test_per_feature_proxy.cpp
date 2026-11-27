// 每功能网络代理（SPEC2 §4，含用户后续澄清）：AI 联想和语音润色各自的 proxy_mode 优先于「高级 →
// 网络代理」的全局设置——none 一律直连（忽略系统 / 自定义 / 环境变量代理），global 完全走全局解析出来
// 的代理；模型下载、检查更新、数据同步永远只看全局设置。
//
// 这里把全局代理设成自定义代理，指向回环上的假服务（它既当代理又回 200），再用非回环的假地址发请求：
//   - 直连（force_direct / proxy = none）时请求去解析那个假地址 -> 解析失败，代理一个请求都收不到；
//   - 走全局代理（force_direct = false / proxy = global）时请求被发到代理服务器，代理因此收到请求。
// 回环地址会被 CURLOPT_NOPROXY 放行，观察不到代理，所以这里用非回环的 .invalid 地址。
#include "tests/includes/local_chat_server.h"
#include "tests/includes/test_framework.h"
#include "tests/includes/test_utf8_path.h"

#include "ai/chat_completions.h"
#include "ai/chat_protocol.h"
#include "config/ime_config.h"
#include "settings/api_credential_test.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace
{
namespace fs = std::filesystem;
using namespace std::chrono_literals;

// 经 CRT 设置环境变量（引擎用 _wdupenv_s 读 CRT 的那份环境）。析构时还原。
class ScopedEnv
{
  public:
    ScopedEnv(const wchar_t *name, const std::wstring &value) : name_(name)
    {
        wchar_t buffer[32768];
        const DWORD length = GetEnvironmentVariableW(name, buffer, 32768);
        had_previous_ = length != 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
        previous_.assign(buffer, length);
        _wputenv_s(name, value.c_str());
    }
    ~ScopedEnv()
    {
        _wputenv_s(name_.c_str(), had_previous_ ? previous_.c_str() : L"");
    }
    ScopedEnv(const ScopedEnv &) = delete;
    ScopedEnv &operator=(const ScopedEnv &) = delete;

  private:
    std::wstring name_;
    std::wstring previous_;
    bool had_previous_ = false;
};

// 隔离的配置目录；析构时把全局代理恢复成「跟随系统」，不影响同进程里后面的用例。
class ProxySandbox
{
  public:
    explicit ProxySandbox(const std::string &proxy_host_port)
        : root_(test::TempRoot() / (std::wstring(L"msime-proxy-") + std::to_wstring(GetCurrentProcessId()))),
          local_app_data_(L"LOCALAPPDATA", root_.wstring()),
          config_env_(L"METASEQUOIA_IME_CONFIG_DIR", root_.wstring()),
          data_env_(L"METASEQUOIA_IME_DATA_DIR", root_.wstring())
    {
        std::error_code error;
        fs::remove_all(root_, error);
        fs::create_directories(root_, error);
        // 先放一份带 [network] 段的 config.toml，InitImeConfig 直接加载它（目录里没有出厂模板，不会被合并覆盖）。
        {
            std::ofstream out(root_ / L"config.toml", std::ios::binary | std::ios::trunc);
            REQUIRE(static_cast<bool>(out));
            const std::string seed = "[network]\nproxy_mode = \"system\"\nproxy_server = \"\"\n";
            out.write(seed.data(), static_cast<std::streamsize>(seed.size()));
        }
        InitImeConfig();
        REQUIRE(SetConfiguredNetworkString("proxy_mode", "custom"));
        REQUIRE(SetConfiguredNetworkString("proxy_server", proxy_host_port));
    }
    ~ProxySandbox()
    {
        SetConfiguredNetworkString("proxy_mode", "system");
        SetConfiguredNetworkString("proxy_server", "");
        std::error_code error;
        fs::remove_all(root_, error);
    }

  private:
    fs::path root_;
    ScopedEnv local_app_data_;
    ScopedEnv config_env_;
    ScopedEnv data_env_;
};

std::string HostPort(const std::string &base)
{
    // base 形如 http://127.0.0.1:PORT
    const std::size_t scheme = base.find("://");
    return scheme == std::string::npos ? base : base.substr(scheme + 3);
}

ApiCredentialTest::Request AssistantRequest(const std::string &endpoint, const std::string &proxy)
{
    ApiCredentialTest::Request request;
    request.service = "ai.assistant";
    request.config = {{"provider", "openai"}, {"endpoint", endpoint}, {"model", "m"}, {"proxy", proxy}};
    return request;
}
} // namespace

// none：功能自己选了直连，就算全局是自定义代理也绕开它，请求直接去解析那个假地址（解析失败），代理收不到。
TEST_CASE(per_feature_proxy_none_bypasses_the_global_custom_proxy)
{
    LocalChatServer proxy;
    ProxySandbox sandbox(HostPort(proxy.Base()));

    const auto result =
        ApiCredentialTest::Run(AssistantRequest("http://ai-direct.invalid./v1/chat/completions", "none"));
    REQUIRE(!result.ok); // 直连到不存在的主机 -> 失败
    // 关键：代理一个请求都没收到，证明 none 没有走全局的自定义代理。
    REQUIRE(!proxy.WaitForRequests(1, 400ms));
}

// 「下载类」的全局路径：同一个全局自定义代理下，不带每功能直连标志的请求照走代理（模型下载、检查更新同此路径）。
TEST_CASE(global_path_still_uses_the_custom_proxy_when_a_feature_chose_direct)
{
    LocalChatServer proxy;
    ProxySandbox sandbox(HostPort(proxy.Base()));

    // force_direct = false：等同于模型下载 / 检查更新走的全局代理路径。
    const auto reply =
        ChatCompletions::FetchContent(ChatProtocol::Kind::OpenAi, "http://downloads.invalid./v1/chat/completions", "",
                                      "{}", ChatCompletions::kDefaultTimeoutMs, {}, false);
    REQUIRE(static_cast<bool>(reply.content)); // 经代理拿到了假服务的回复
    REQUIRE(proxy.WaitForRequests(1));
    const auto requests = proxy.Requests();
    REQUIRE_EQ(requests.size(), std::size_t{1});
    // 代理收到的是指向非回环地址的绝对 URI 请求，证明确实经过了代理。
    REQUIRE(requests[0].find("downloads.invalid") != std::string::npos);
}

// global：功能选了「跟随全局」，请求就经全局的自定义代理发出，代理因此收到它。
TEST_CASE(per_feature_proxy_global_routes_through_the_custom_proxy)
{
    LocalChatServer proxy;
    proxy.SetReplyText(R"({"candidates":[{"text":"经代理"}]})");
    ProxySandbox sandbox(HostPort(proxy.Base()));

    const auto result =
        ApiCredentialTest::Run(AssistantRequest("http://ai-proxied.invalid./v1/chat/completions", "global"));
    REQUIRE(result.ok); // 经代理连上了假服务并拿到候选
    REQUIRE(proxy.WaitForRequests(1));
    const auto requests = proxy.Requests();
    REQUIRE_EQ(requests.size(), std::size_t{1});
    REQUIRE(requests[0].find("ai-proxied.invalid") != std::string::npos);
}
