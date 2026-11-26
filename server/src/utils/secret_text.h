#pragma once

#include <string>

// 用户填写的密钥类文本（Token、API Key、Secret）的通用判定。凭据测试、出厂配置检查等多处要用同一口径，
// 所以放在 utils 而不是某个服务的目录里。纯函数、仅头文件，测试不必链接别的翻译单元。
namespace SecretText
{
// 去掉首尾的 ASCII 空白（空格、Tab、回车、换行）：从网页控制台复制密钥时最常带上的就是它们。
inline std::string TrimSecret(const std::string &value)
{
    const auto is_space = [](unsigned char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
    size_t begin = 0;
    while (begin < value.size() && is_space(static_cast<unsigned char>(value[begin])))
        ++begin;
    size_t end = value.size();
    while (end > begin && is_space(static_cast<unsigned char>(value[end - 1])))
        --end;
    return value.substr(begin, end - begin);
}

// 去掉空白后是不是一条真的密钥。空串、出厂模板里的占位符都不算：
//   - "<YOUR_...>" 这类尖括号占位符，规则与 VoiceInput::IsPlaceholderToken 相同。曾经只认 "<YOUR_OWN_" 前缀，
//     模板里换了写法的占位符就被当成真密钥带着发了请求；
//   - "FAKESECRET_" 开头的测试占位值。
inline bool IsUsableSecret(const std::string &value)
{
    const std::string trimmed = TrimSecret(value);
    if (trimmed.empty())
        return false;
    if (trimmed.front() == '<' && trimmed.back() == '>')
        return false;
    return trimmed.find("FAKESECRET_") != 0;
}
} // namespace SecretText
