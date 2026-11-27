#pragma once

#include <string>
#include <unordered_map>
#include <vector>

// 设置页「测试连接」与「查询模型」的宿主侧实现。两种对话接口（OpenAI 兼容 / Claude）的地址规范化、
// 请求头、请求体和回复解析全部走 ai/chat_protocol.h，这里只决定测什么、怎么验收。
//
// 页面发给宿主（engine/contracts/webview/messages.json）：
//   {"type":"apiCredentialTest","data":{"requestId":"<id>","service":"<service>","config":{...}}}
//   {"type":"apiModelList",     "data":{"requestId":"<id>","service":"<service>","config":{...}}}
// 宿主回给页面：
//   {"type":"apiCredentialTestResult","requestId":"<id>","ok":<bool>,"message":"<给用户看的一句话>"}
//   {"type":"apiModelListResult","requestId":"<id>","ok":<bool>,"message":"...","models":["<模型 id>",...]}
//
// service 只有两个。config 是一层扁平对象，值必须是字符串（其它类型的键会被宿主丢掉）：
//
//   "ai.assistant"  AI 联想。发一次真实的联想请求（固定的样例拼音与上文），按能否解析出候选验收。
//       provider         "openai" | "claude"；其它值按 openai 处理
//       endpoint         用户填的接口地址，必填。可以只填到主机或 /v1，补全规则见
//                        ChatProtocol::NormalizeEndpoint
//       model            模型名，必填
//       token            可空。空串或占位符（<...>、FAKESECRET_...）不带鉴权头
//       proxy            可选，"none" | "global"，缺省 none：这次测试走哪种网络代理，和功能本身的
//                        每功能代理选择一致（none 直连、global 跟随「高级 → 网络代理」）。非法值按 none。
//       json_mode        可选，"auto" | "force" | "off"，缺省 auto
//       prompt           可选，system 提示词；缺省或空串用默认提示词
//       candidate_limit  可选，"1" 到 "10"
//
//   "ai.service"    语音润色与会议纪要总结共用的接口（[ai_service]）。发 system + user 两条消息，
//                   回复剥掉思考段后非空就算通过。
//       provider / endpoint / model / token / proxy   含义同上
//       prompt           可选，润色用的 system 提示词；缺省用一句通用的整理提示
//
// 「查询模型」两个 service 的行为相同，只读 provider / endpoint / token / proxy：对
// ChatProtocol::ModelsEndpoint 推出的地址（对话地址的末段换成 /models）发 GET，openai 带
// Authorization: Bearer，claude 带 x-api-key 与 anthropic-version。查不到时 ok=false，message 会提示
// 用户直接填写模型名。
namespace ApiCredentialTest
{
struct Request
{
    std::string service;
    std::unordered_map<std::string, std::string> config;
};

struct Result
{
    bool ok = false;
    std::string message;
};

struct ModelListResult
{
    bool ok = false;
    std::string message;
    std::vector<std::string> models;
};

Result Run(const Request &request);
ModelListResult FetchModels(const Request &request);
} // namespace ApiCredentialTest
