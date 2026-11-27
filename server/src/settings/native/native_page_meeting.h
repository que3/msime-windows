#pragma once

#include "settings/native/native_settings_pages.h"

#include <functional>

// 会议纪要设置页（SPEC3 §6.2，id `meeting-minutes`）。模型列表与目录行用共用控件 AsrModelList
// （native_asr_model_list.*），其余（录制内容、说话人模型、AI 总结、保存、跳转）在本页。随「页面是否
// 显示」变化的行为做成选项，测试据此把判断换掉、间隔调短。
namespace native_settings
{
struct MeetingPageOptions
{
    std::function<bool()> onScreen;
    unsigned statusPollMs = 2000;
    unsigned tipHoverDelayMs = 300;
};

VisualPtr BuildMeetingPage(PageContext &context, MeetingPageOptions options);
} // namespace native_settings
