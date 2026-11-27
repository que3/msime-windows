// 会议纪要配置（[meeting_minutes]）的读写。模型目录与模型默认跟随语音输入，解析规则不在这里，
// 由 meeting/meeting_model_selection.h 根据这里的 model_dir / model 空与非空决定。
#include "config/ime_config_internal.h"

#include <mutex>
#include <shared_mutex>
#include <string>

#include "voice-input/voice_hotkey_chord.h"

using namespace ime_config_detail;

MeetingMinutesConfig GetConfiguredMeetingMinutes()
{
    std::shared_lock<std::shared_mutex> lock(g_meeting_minutes_mutex);
    return g_meeting_minutes;
}

bool SetConfiguredMeetingMinutesString(const std::string &key, const std::string &value)
{
    if (key == "capture_sources" && value != "both" && value != "mic" && value != "system")
        return false;
    if (key == "file_format" && value != "txt" && value != "md")
        return false;
    // 快捷键：空串（清空 / 没设）允许；非空必须能解析成合法组合键（语法层面）。能否用作纪要快捷键
    // （有没有冲突）由设置页在录入时判断，这里只挡住写不回来的畸形串。
    if (key == "hotkey" && !value.empty() && !VoiceHotkeyChord::Parse(value).has_value())
        return false;

    // model_dir / output_dir：空 = 未填（跟随 / 默认）；非空必须是绝对路径。只换「去哪里找 / 存哪里」。
    if (key == "model_dir" || key == "output_dir")
    {
        const std::string directory = NormalizeVoiceModelDirectory(value);
        if (directory.empty() && value.find_first_not_of(" \t\r\n") != std::string::npos)
            return false;
        if (!WriteConfiguredValue("meeting_minutes", key, EscapeTomlBasicString(directory)))
            return false;
        std::unique_lock<std::shared_mutex> lock(g_meeting_minutes_mutex);
        (key == "model_dir" ? g_meeting_minutes.model_dir : g_meeting_minutes.output_dir) = directory;
        return true;
    }

    std::string MeetingMinutesConfig::*target = nullptr;
    if (key == "capture_sources")
        target = &MeetingMinutesConfig::capture_sources;
    else if (key == "model")
        target = &MeetingMinutesConfig::model;
    else if (key == "summary_model")
        target = &MeetingMinutesConfig::summary_model;
    else if (key == "summary_prompt")
        target = &MeetingMinutesConfig::summary_prompt;
    else if (key == "file_format")
        target = &MeetingMinutesConfig::file_format;
    else if (key == "hotkey")
        target = &MeetingMinutesConfig::hotkey;
    if (!target || !WriteConfiguredValue("meeting_minutes", key, EscapeTomlBasicString(value)))
        return false;
    std::unique_lock<std::shared_mutex> lock(g_meeting_minutes_mutex);
    g_meeting_minutes.*target = value;
    return true;
}

bool SetConfiguredMeetingMinutesBool(const std::string &key, bool value)
{
    bool MeetingMinutesConfig::*target = nullptr;
    if (key == "speaker_separation")
        target = &MeetingMinutesConfig::speaker_separation;
    else if (key == "transcribe_while_recording")
        target = &MeetingMinutesConfig::transcribe_while_recording;
    else if (key == "ai_summary")
        target = &MeetingMinutesConfig::ai_summary;
    else if (key == "keep_audio")
        target = &MeetingMinutesConfig::keep_audio;
    if (!target || !WriteConfiguredValue("meeting_minutes", key, value ? "true" : "false"))
        return false;
    std::unique_lock<std::shared_mutex> lock(g_meeting_minutes_mutex);
    g_meeting_minutes.*target = value;
    return true;
}
