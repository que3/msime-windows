#pragma once

// 会议纪要「用哪个识别模型、在哪个目录」的选择规则（SPEC3 §3.3），抽成纯函数以便单测：所有磁盘状态
// 由注入的 DiskQuery 回答，不直接碰文件系统，也不依赖 local_asr。产品里的实时查询在
// meeting_pipeline.cpp 里用 local_asr 的目录函数拼出来；测试里用假的闭包。
//
// 规则要点：
//   - meeting_minutes.model_dir 为空 = 跟随语音输入的模型目录；非空 = 纪要自己的目录。
//   - meeting_minutes.model 为空 = 跟随语音输入选的模型；非空 = 纪要自己选的模型。
//   - 只有扛得住长会议的模型可用于纪要（meeting_eligible）。跟随语音输入、而它选的模型不合格或没装时，
//     自动改用「已安装的合格模型里推荐度最高的那个」，并给出说明。
//   - 运行库 / VAD / 说话人模型在纪要目录里没有时，回退用语音输入目录里已装好的那份。

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace MeetingModel
{

// 所有「磁盘上有没有、是什么类型」的问题都走这里，便于单测注入。
struct DiskQuery
{
    // 这个模型 id 在 root 目录下是不是认得出来（内置总认得；自定义要能推断出类型）。
    std::function<bool(const std::filesystem::path &root, const std::string &model_id)> model_known;
    // 这个模型的识别文件在 root 下是否齐全（不含运行库 / VAD）。
    std::function<bool(const std::filesystem::path &root, const std::string &model_id)> model_files_installed;
    // 这个模型能否用于会议纪要（内置看 meeting_eligible，自定义按类型）。
    std::function<bool(const std::string &model_id)> meeting_eligible;
    // 这个模型需不需要 VAD（整句模型要，流式不要）。
    std::function<bool(const std::string &model_id)> needs_vad;
    std::function<bool(const std::filesystem::path &root)> runtime_installed;
    std::function<bool(const std::filesystem::path &root)> vad_installed;
    std::function<bool(const std::filesystem::path &root)> speaker_installed;
    // 模型 id → 给人看的标题（说明文案里用）。
    std::function<std::string(const std::string &model_id)> title_of;
};

struct Inputs
{
    std::filesystem::path voice_root;           // 语音输入的模型目录（local_asr::Root()）
    std::string voice_model;                    // 语音输入选的模型（voice_input.local_asr_model）
    std::filesystem::path meeting_dir_override; // meeting_minutes.model_dir；空 = 跟随语音输入目录
    bool has_dir_override = false;              // model_dir 非空
    std::string meeting_model;                  // meeting_minutes.model；空 = 跟随语音输入模型
    // 合格的内置模型 id，按推荐顺序（meeting_rank 小的在前）。跟随失效时从里面挑第一个已装的。
    std::vector<std::string> fallback_candidates;
};

struct Selection
{
    bool ok = false;
    std::filesystem::path root;        // 识别模型所在目录
    std::string model_id;              // 实际使用的识别模型
    std::filesystem::path runtime_dir; // 运行库目录（可能回退到 voice_root）
    std::filesystem::path vad_root; // VAD 所在根目录（可能回退到 voice_root）；不需要 VAD 时等于 root
    bool needs_vad = false;
    std::filesystem::path speaker_root; // 说话人模型所在根目录（可能回退到 voice_root）
    bool speaker_available = false;     // 说话人模型是否已装（纪要目录或语音输入目录任一）

    bool following_dir = true;      // 目录是否跟随语音输入
    bool following_model = true;    // 模型是否跟随语音输入
    bool fell_back_model = false;   // 因为语音输入的模型不合格 / 没装而改用了别的
    std::string chosen_voice_model; // 跟随时语音输入原本用的模型（用于说明）

    std::string note;  // 给设置页显示的说明
    std::string error; // 非空 = 没有可用的识别模型 / 运行库 / VAD，不能开始纪要
};

// root 下某模型是否「可用于纪要且文件齐」。
inline bool EligibleAndInstalled(const DiskQuery &q, const std::filesystem::path &root, const std::string &model_id)
{
    return !model_id.empty() && q.model_known(root, model_id) && q.meeting_eligible(model_id) &&
           q.model_files_installed(root, model_id);
}

inline Selection Resolve(const Inputs &in, const DiskQuery &q)
{
    Selection s;
    s.following_dir = !in.has_dir_override;
    s.root = in.has_dir_override ? in.meeting_dir_override : in.voice_root;
    s.following_model = in.meeting_model.empty();
    s.chosen_voice_model = in.voice_model;

    // 1) 选模型。
    if (!s.following_model)
    {
        // 纪要自己选了模型：合格且已装就用它；否则回退（理论上设置页只让选合格的，这里兜底）。
        if (EligibleAndInstalled(q, s.root, in.meeting_model))
        {
            s.model_id = in.meeting_model;
        }
    }
    else if (EligibleAndInstalled(q, s.root, in.voice_model))
    {
        s.model_id = in.voice_model;
    }

    if (s.model_id.empty())
    {
        // 回退到「已安装的合格模型里推荐度最高的那个」。
        for (const std::string &candidate : in.fallback_candidates)
        {
            if (EligibleAndInstalled(q, s.root, candidate))
            {
                s.model_id = candidate;
                s.fell_back_model = true;
                break;
            }
        }
    }

    if (s.model_id.empty())
    {
        s.error = "还没有可用于会议纪要的识别模型，请先下载一个适合长会议的识别模型";
        return s;
    }

    // 2) 运行库目录：纪要目录里有就用它，没有就回退语音输入目录。
    if (q.runtime_installed(s.root))
        s.runtime_dir = s.root;
    else if (q.runtime_installed(in.voice_root))
        s.runtime_dir = in.voice_root;
    else
    {
        s.error = "本地识别运行库还没有下载，请重新下载一个识别模型（会顺带装好运行库）";
        return s;
    }

    // 3) VAD：会议纪要所有模型都走 VAD 断句（流式模型也按句喂给在线流），所以永远需要 VAD。
    //    回退规则同运行库。
    s.needs_vad = true;
    if (q.vad_installed(s.root))
        s.vad_root = s.root;
    else if (q.vad_installed(in.voice_root))
        s.vad_root = in.voice_root;
    else
    {
        s.error = "断句模型（silero_vad）还没有下载，请重新下载一个识别模型（会顺带装好它）";
        return s;
    }

    // 4) 说话人模型：可选。纪要目录有就用它，没有回退语音输入目录；都没有就不区分（只分「我 / 对方」）。
    if (q.speaker_installed(s.root))
    {
        s.speaker_root = s.root;
        s.speaker_available = true;
    }
    else if (q.speaker_installed(in.voice_root))
    {
        s.speaker_root = in.voice_root;
        s.speaker_available = true;
    }
    else
    {
        s.speaker_root = s.root;
        s.speaker_available = false;
    }

    // 5) 说明文案。
    const auto title = [&](const std::string &id) { return q.title_of ? q.title_of(id) : id; };
    if (!s.following_model)
    {
        // 纪要自己选的模型被删掉了（或换了目录后那里没有）：如实说改用了谁。
        s.note = s.fell_back_model
                     ? "纪要选的 " + title(in.meeting_model) + " 在这个目录里还没有安装，改用 " + title(s.model_id)
                     : "纪要模型：" + title(s.model_id);
    }
    else if (s.fell_back_model)
    {
        // 语音输入选的模型不能用于纪要有两种原因，分开说：它不适合长会议，或者它在纪要的目录里没装。
        const bool voice_eligible =
            !in.voice_model.empty() && q.model_known(s.root, in.voice_model) && q.meeting_eligible(in.voice_model);
        const std::string reason = voice_eligible ? "在这个目录里还没有安装" : "不适合长会议";
        s.note = "跟随语音输入（语音输入用的是 " + title(in.voice_model) + "，" + reason + "，纪要改用 " +
                 title(s.model_id) + "）";
    }
    else
    {
        s.note = "跟随语音输入（当前：" + title(s.model_id) + "）";
    }

    s.ok = true;
    return s;
}

} // namespace MeetingModel
