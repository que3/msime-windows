#pragma once

// 待 AI 改造合并后删除。
//
// 云端语音识别（豆包流式）已经整体移除：语音识别只在本机做，这里不再有任何实现，也不发任何网络请求。
// settings/api_credential_test.cpp 里旧的 voice.asr 凭据测试还引用 DoubaoAsrClient::TestCredentials；
// 那个文件正由 AI 辅助的改造重写（voice.asr 测试随之删除）。在那之前，这个头文件只留一个恒定报错的空壳，
// 让工作树能编过。那边合并之后把这个文件整个删掉即可，没有别的引用。

#include <string>

class DoubaoAsrClient
{
  public:
    static std::string TestCredentials(const std::string &, bool, const std::string &, const std::string &,
                                       const std::string &)
    {
        return "云端语音识别已移除，语音输入只使用本地模型";
    }
};
