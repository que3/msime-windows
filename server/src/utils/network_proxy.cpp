#include "utils/network_proxy.h"

#include "config/ime_config.h"

#include <cwctype>

#pragma comment(lib, "winhttp.lib")

namespace NetworkProxy
{
namespace
{

// 本机地址永远直连：自建的大模型服务常跑在 localhost，让它们绕回代理只会失败。
constexpr char kCurlNoProxy[] = "localhost,127.0.0.1,::1";

std::string Narrow(const std::wstring &wide)
{
    if (wide.empty())
        return {};
    const int bytes =
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string narrow(bytes > 0 ? static_cast<size_t>(bytes) : 0, '\0');
    if (bytes > 0)
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), narrow.data(), bytes, nullptr,
                            nullptr);
    return narrow;
}

std::wstring Widen(const std::string &narrow)
{
    if (narrow.empty())
        return {};
    const int chars = MultiByteToWideChar(CP_UTF8, 0, narrow.data(), static_cast<int>(narrow.size()), nullptr, 0);
    std::wstring wide(chars > 0 ? static_cast<size_t>(chars) : 0, L'\0');
    if (chars > 0)
        MultiByteToWideChar(CP_UTF8, 0, narrow.data(), static_cast<int>(narrow.size()), wide.data(), chars);
    return wide;
}

// custom 模式且地址有效时返回 host:port，否则空串（空串 = 走 system 或 none 的逻辑）。
std::string CustomServer(const NetworkProxyConfig &config)
{
    return config.mode == "custom" ? config.server : std::string();
}

// 当前用户的静态系统代理（Internet 选项 → 手动设置代理）。PAC 与自动检测不在这里解析：
// libcurl 没有 PAC 引擎，WinHTTP 一侧由 AUTOMATIC_PROXY 自己处理。
std::string SystemStaticProxy()
{
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ie{};
    if (!WinHttpGetIEProxyConfigForCurrentUser(&ie))
        return {};
    std::string proxy;
    if (ie.lpszProxy != nullptr)
        proxy = PickHttpsProxyFromWindowsList(ie.lpszProxy);
    if (ie.lpszProxy != nullptr)
        GlobalFree(ie.lpszProxy);
    if (ie.lpszProxyBypass != nullptr)
        GlobalFree(ie.lpszProxyBypass);
    if (ie.lpszAutoConfigUrl != nullptr)
        GlobalFree(ie.lpszAutoConfigUrl);
    return proxy;
}

} // namespace

std::string PickHttpsProxyFromWindowsList(const std::wstring &proxy_list)
{
    std::string plain;
    std::string https;
    std::string http;
    size_t pos = 0;
    while (pos < proxy_list.size())
    {
        size_t end = pos;
        while (end < proxy_list.size() && proxy_list[end] != L';' && !std::iswspace(proxy_list[end]))
            ++end;
        const std::wstring entry = proxy_list.substr(pos, end - pos);
        pos = end + 1;
        if (entry.empty())
            continue;
        const size_t equals = entry.find(L'=');
        if (equals == std::wstring::npos)
        {
            if (plain.empty())
                plain = NormalizeNetworkProxyServer(Narrow(entry));
            continue;
        }
        std::wstring scheme = entry.substr(0, equals);
        for (wchar_t &ch : scheme)
            ch = static_cast<wchar_t>(std::towlower(ch));
        const std::string server = NormalizeNetworkProxyServer(Narrow(entry.substr(equals + 1)));
        if (scheme == L"https" && https.empty())
            https = server;
        else if (scheme == L"http" && http.empty())
            http = server;
    }
    if (!plain.empty())
        return plain;
    return https.empty() ? http : https;
}

HINTERNET OpenWinHttpSession(const wchar_t *user_agent)
{
    const NetworkProxyConfig config = GetConfiguredNetworkProxy();
    const std::string custom = CustomServer(config);
    if (!custom.empty())
    {
        const std::wstring server = Widen(custom);
        return WinHttpOpen(user_agent, WINHTTP_ACCESS_TYPE_NAMED_PROXY, server.c_str(), L"<local>", 0);
    }
    if (config.mode == "none")
        return WinHttpOpen(user_agent, WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    return WinHttpOpen(user_agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                       0);
}

void ApplyToCurl(CURL *curl, bool force_direct)
{
    if (curl == nullptr)
        return;
    // Schannel 默认要求证书吊销检查成功：CRL / OCSP 服务器连不上，整个 TLS 握手就失败。内网和受限网络里
    // 那些吊销服务器正好是访问不到的，表现就是「接口明明通，HTTPS 却连不上」。证书链和主机名照常校验，
    // 只是吊销信息取不到时不因此判失败（上游 #1475 / #1581）。放在最前面：直连分支同样需要它。
    curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, static_cast<long>(CURLSSLOPT_REVOKE_BEST_EFFORT));
    if (force_direct)
    {
        // 这次请求强制直连，和 none 模式一样：空串是 libcurl 约定的「显式不用代理」，连 HTTPS_PROXY 等
        // 环境变量和系统代理一并屏蔽。给选了「不使用代理（直连）」的 AI 联想 / 语音润色用。
        curl_easy_setopt(curl, CURLOPT_PROXY, "");
        return;
    }
    const NetworkProxyConfig config = GetConfiguredNetworkProxy();
    std::string server = CustomServer(config);
    if (server.empty() && config.mode == "none")
    {
        // 空串是 libcurl 约定的「显式不用代理」，连 HTTPS_PROXY 等环境变量一并屏蔽。
        curl_easy_setopt(curl, CURLOPT_PROXY, "");
        return;
    }
    if (server.empty())
        server = SystemStaticProxy();
    if (server.empty())
        return; // 系统没设静态代理：保持 libcurl 默认（直连，或沿用环境变量）。
    const std::string url = "http://" + server;
    curl_easy_setopt(curl, CURLOPT_PROXY, url.c_str());
    curl_easy_setopt(curl, CURLOPT_NOPROXY, kCurlNoProxy);
}

} // namespace NetworkProxy
