// 会议纪要模型选择（meeting/meeting_model_selection）的纯逻辑测试：跟随 / 自定义目录与模型、不合格回退、
// 运行库 / VAD / 说话人模型的目录回退。
#include "meeting/meeting_model_selection.h"
#include "tests/includes/test_framework.h"

#include <set>
#include <string>

using namespace MeetingModel;

namespace
{
namespace fs = std::filesystem;

// 可配置的假磁盘：哪些 (root, model) 装了、哪些模型合格、哪些 root 有运行库 / VAD / 说话人模型。
struct FakeDisk
{
    std::set<std::string> installed; // "root|model"
    std::set<std::string> eligible;  // model ids
    std::set<std::string> vad_roots; // root strings
    std::set<std::string> runtime_roots;
    std::set<std::string> speaker_roots;

    static std::string Key(const fs::path &root, const std::string &model)
    {
        return root.u8string() + "|" + model;
    }

    DiskQuery Query() const
    {
        DiskQuery q;
        q.model_known = [](const fs::path &, const std::string &id) { return !id.empty(); };
        q.model_files_installed = [this](const fs::path &root, const std::string &id) {
            return installed.count(Key(root, id)) > 0;
        };
        q.meeting_eligible = [this](const std::string &id) { return eligible.count(id) > 0; };
        q.needs_vad = [](const std::string &) { return true; };
        q.runtime_installed = [this](const fs::path &root) { return runtime_roots.count(root.u8string()) > 0; };
        q.vad_installed = [this](const fs::path &root) { return vad_roots.count(root.u8string()) > 0; };
        q.speaker_installed = [this](const fs::path &root) { return speaker_roots.count(root.u8string()) > 0; };
        q.title_of = [](const std::string &id) { return id; };
        return q;
    }
};

Inputs BaseInputs()
{
    Inputs in;
    in.voice_root = fs::path("V:/voice");
    in.voice_model = "x-asr-zh-en-offline";
    in.fallback_candidates = {"x-asr-zh-en-offline", "sense-voice-small", "paraformer-zh-small"};
    return in;
}
} // namespace

TEST_CASE(meeting_model_follow_voice)
{
    FakeDisk disk;
    disk.installed.insert(FakeDisk::Key("V:/voice", "x-asr-zh-en-offline"));
    disk.eligible = {"x-asr-zh-en-offline"};
    disk.runtime_roots = {"V:/voice"};
    disk.vad_roots = {"V:/voice"};
    const Selection s = Resolve(BaseInputs(), disk.Query());
    REQUIRE(s.ok);
    REQUIRE(s.following_dir);
    REQUIRE(s.following_model);
    REQUIRE(!s.fell_back_model);
    REQUIRE_EQ(s.model_id, std::string("x-asr-zh-en-offline"));
    REQUIRE_EQ(s.root.u8string(), std::string("V:/voice"));
}

TEST_CASE(meeting_model_fallback_when_voice_ineligible)
{
    // 语音输入用的是不合格的 fun-asr-nano（没列进 eligible），纪要改用推荐度最高的已装合格模型。
    FakeDisk disk;
    disk.installed.insert(FakeDisk::Key("V:/voice", "fun-asr-nano"));
    disk.installed.insert(FakeDisk::Key("V:/voice", "sense-voice-small"));
    disk.eligible = {"x-asr-zh-en-offline", "sense-voice-small", "paraformer-zh-small"};
    disk.runtime_roots = {"V:/voice"};
    disk.vad_roots = {"V:/voice"};
    Inputs in = BaseInputs();
    in.voice_model = "fun-asr-nano";
    const Selection s = Resolve(in, disk.Query());
    REQUIRE(s.ok);
    REQUIRE(s.fell_back_model);
    // x-asr-zh-en-offline 没装，sense-voice-small 装了 → 选它。
    REQUIRE_EQ(s.model_id, std::string("sense-voice-small"));
    REQUIRE(s.note.find("不适合长会议") != std::string::npos);
}

TEST_CASE(meeting_model_fallback_note_tells_not_installed_from_ineligible)
{
    // 语音输入用的是合格的 sense-voice-small，只是这个目录里没装它：改用已装的合格模型，
    // 说明里写「还没有安装」，不能说成「不适合长会议」。
    FakeDisk disk;
    disk.installed.insert(FakeDisk::Key("V:/voice", "paraformer-zh-small"));
    disk.eligible = {"x-asr-zh-en-offline", "sense-voice-small", "paraformer-zh-small"};
    disk.runtime_roots = {"V:/voice"};
    disk.vad_roots = {"V:/voice"};
    Inputs in = BaseInputs();
    in.voice_model = "sense-voice-small";
    const Selection s = Resolve(in, disk.Query());
    REQUIRE(s.ok);
    REQUIRE(s.fell_back_model);
    REQUIRE_EQ(s.model_id, std::string("paraformer-zh-small"));
    REQUIRE(s.note.find("还没有安装") != std::string::npos);
    REQUIRE(s.note.find("不适合长会议") == std::string::npos);

    // 纪要自己选的模型被删掉了：同样如实说改用了谁。
    in.meeting_model = "x-asr-zh-en-offline";
    const Selection own = Resolve(in, disk.Query());
    REQUIRE(own.ok);
    REQUIRE(own.fell_back_model);
    REQUIRE_EQ(own.model_id, std::string("paraformer-zh-small"));
    REQUIRE(own.note.find("还没有安装") != std::string::npos);
}

TEST_CASE(meeting_model_own_dir_and_model)
{
    FakeDisk disk;
    disk.installed.insert(FakeDisk::Key("M:/meeting", "paraformer-zh-small"));
    disk.eligible = {"paraformer-zh-small"};
    disk.runtime_roots = {"M:/meeting"};
    disk.vad_roots = {"M:/meeting"};
    Inputs in = BaseInputs();
    in.has_dir_override = true;
    in.meeting_dir_override = fs::path("M:/meeting");
    in.meeting_model = "paraformer-zh-small";
    const Selection s = Resolve(in, disk.Query());
    REQUIRE(s.ok);
    REQUIRE(!s.following_dir);
    REQUIRE(!s.following_model);
    REQUIRE_EQ(s.root.u8string(), std::string("M:/meeting"));
    REQUIRE_EQ(s.model_id, std::string("paraformer-zh-small"));
}

TEST_CASE(meeting_model_runtime_vad_fallback_to_voice)
{
    // 纪要自己的目录有模型，但运行库 / VAD / 说话人模型只在语音输入目录里 → 回退用语音输入目录的。
    FakeDisk disk;
    disk.installed.insert(FakeDisk::Key("M:/meeting", "sense-voice-small"));
    disk.eligible = {"sense-voice-small"};
    disk.runtime_roots = {"V:/voice"};
    disk.vad_roots = {"V:/voice"};
    disk.speaker_roots = {"V:/voice"};
    Inputs in = BaseInputs();
    in.has_dir_override = true;
    in.meeting_dir_override = fs::path("M:/meeting");
    in.meeting_model = "sense-voice-small";
    const Selection s = Resolve(in, disk.Query());
    REQUIRE(s.ok);
    REQUIRE_EQ(s.runtime_dir.u8string(), std::string("V:/voice"));
    REQUIRE_EQ(s.vad_root.u8string(), std::string("V:/voice"));
    REQUIRE(s.speaker_available);
    REQUIRE_EQ(s.speaker_root.u8string(), std::string("V:/voice"));
}

TEST_CASE(meeting_model_no_usable_model)
{
    FakeDisk disk; // 什么都没装
    disk.eligible = {"x-asr-zh-en-offline"};
    const Selection s = Resolve(BaseInputs(), disk.Query());
    REQUIRE(!s.ok);
    REQUIRE(!s.error.empty());
}

TEST_CASE(meeting_model_runtime_missing_everywhere)
{
    FakeDisk disk;
    disk.installed.insert(FakeDisk::Key("V:/voice", "x-asr-zh-en-offline"));
    disk.eligible = {"x-asr-zh-en-offline"};
    // 有模型但两处都没运行库。
    const Selection s = Resolve(BaseInputs(), disk.Query());
    REQUIRE(!s.ok);
    REQUIRE(s.error.find("运行库") != std::string::npos);
}
