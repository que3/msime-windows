#pragma once

// 一场会议纪要的工作目录状态 state.json（SPEC3 §3.1 第 7 条）：开始时间、阶段、自动整理尝试次数、
// 参数快照。Server 退出时正在录制 / 整理的会话，下次启动发现 state.json 阶段不是 done 就自动整理；
// 同一会话自动整理尝试超过 2 次就不再重试（防止坏录音反复崩）。纯文件 I/O，可单测。

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace MeetingSession
{

inline constexpr char kStateFileName[] = "state.json";
// 自动整理最多尝试的次数（超过就不再自动重试）。
inline constexpr int kMaxAutoAttempts = 2;

enum class Phase
{
    Recording,  // 正在录制（进程可能被打断）
    Processing, // 正在整理
    Done,       // 整理完成（可清理工作目录）
    Failed,     // 整理失败
};

inline std::string PhaseToString(Phase phase)
{
    switch (phase)
    {
    case Phase::Recording:
        return "recording";
    case Phase::Processing:
        return "processing";
    case Phase::Done:
        return "done";
    case Phase::Failed:
        return "failed";
    }
    return "recording";
}

inline Phase PhaseFromString(std::string_view value)
{
    if (value == "processing")
        return Phase::Processing;
    if (value == "done")
        return Phase::Done;
    if (value == "failed")
        return Phase::Failed;
    return Phase::Recording;
}

struct State
{
    std::string start_time_iso; // 本地时间文本，给文件头与显示用
    long long start_unix = 0;   // 开始时刻 unix 秒
    Phase phase = Phase::Recording;
    int attempts = 0;      // 已经做过的自动整理尝试次数
    nlohmann::json params; // 管线参数快照（capture_sources、模型、目录、是否总结……）
};

inline std::filesystem::path StatePath(const std::filesystem::path &dir)
{
    return dir / kStateFileName;
}

inline bool Save(const std::filesystem::path &dir, const State &state)
{
    nlohmann::json j;
    j["start_time_iso"] = state.start_time_iso;
    j["start_unix"] = state.start_unix;
    j["phase"] = PhaseToString(state.phase);
    j["attempts"] = state.attempts;
    j["params"] = state.params;
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    // 先写临时文件再原子替换，中途被杀不会留半截 json。
    const std::filesystem::path tmp = dir / (std::string(kStateFileName) + ".tmp");
    {
        std::ofstream stream(tmp, std::ios::binary | std::ios::trunc);
        if (!stream)
            return false;
        const std::string text = j.dump(2);
        stream.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!stream)
            return false;
    }
    std::filesystem::rename(tmp, StatePath(dir), error);
    if (error)
    {
        // 某些文件系统上 rename 覆盖失败，退回 copy。
        std::error_code copy_error;
        std::filesystem::copy_file(tmp, StatePath(dir), std::filesystem::copy_options::overwrite_existing, copy_error);
        std::filesystem::remove(tmp, copy_error);
        return !copy_error;
    }
    return true;
}

inline std::optional<State> Load(const std::filesystem::path &dir)
{
    std::ifstream stream(StatePath(dir), std::ios::binary);
    if (!stream)
        return std::nullopt;
    try
    {
        nlohmann::json j = nlohmann::json::parse(stream, nullptr, false);
        if (j.is_discarded() || !j.is_object())
            return std::nullopt;
        State state;
        state.start_time_iso = j.value("start_time_iso", std::string());
        state.start_unix = j.value("start_unix", 0LL);
        state.phase = PhaseFromString(j.value("phase", std::string("recording")));
        state.attempts = j.value("attempts", 0);
        if (j.contains("params"))
            state.params = j["params"];
        return state;
    }
    catch (const std::exception &)
    {
        return std::nullopt;
    }
}

} // namespace MeetingSession
