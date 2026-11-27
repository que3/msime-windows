// 会话状态 state.json（meeting/meeting_session_state）：写读往返、阶段字符串、尝试次数。
#include "meeting/meeting_session_state.h"
#include "tests/includes/test_framework.h"

#include <filesystem>
#include <random>

using namespace MeetingSession;
namespace fs = std::filesystem;

namespace
{
fs::path TempDir()
{
    static std::mt19937_64 rng{std::random_device{}()};
    const fs::path dir = fs::temp_directory_path() / ("mm_state_" + std::to_string(rng()));
    fs::create_directories(dir);
    return dir;
}
} // namespace

TEST_CASE(session_phase_strings)
{
    REQUIRE_EQ(PhaseToString(Phase::Recording), std::string("recording"));
    REQUIRE_EQ(PhaseToString(Phase::Processing), std::string("processing"));
    REQUIRE_EQ(PhaseToString(Phase::Done), std::string("done"));
    REQUIRE_EQ(PhaseToString(Phase::Failed), std::string("failed"));
    REQUIRE(PhaseFromString("processing") == Phase::Processing);
    REQUIRE(PhaseFromString("done") == Phase::Done);
    REQUIRE(PhaseFromString("garbage") == Phase::Recording); // 非法回落
}

TEST_CASE(session_roundtrip)
{
    const fs::path dir = TempDir();
    State state;
    state.start_time_iso = "2026-01-02 09:05";
    state.start_unix = 1767340000;
    state.phase = Phase::Processing;
    state.attempts = 1;
    state.params["capture_sources"] = "both";
    state.params["model"] = "sense-voice-small";
    REQUIRE(Save(dir, state));

    const std::optional<State> loaded = Load(dir);
    REQUIRE(loaded.has_value());
    REQUIRE_EQ(loaded->start_time_iso, state.start_time_iso);
    REQUIRE_EQ(loaded->start_unix, state.start_unix);
    REQUIRE(loaded->phase == Phase::Processing);
    REQUIRE_EQ(loaded->attempts, 1);
    REQUIRE_EQ(loaded->params.value("capture_sources", std::string()), std::string("both"));
    fs::remove_all(dir);
}

TEST_CASE(session_load_missing)
{
    const fs::path dir = TempDir();
    REQUIRE(!Load(dir).has_value()); // 没有 state.json
    fs::remove_all(dir);
}

TEST_CASE(session_max_auto_attempts)
{
    REQUIRE_EQ(kMaxAutoAttempts, 2);
}
