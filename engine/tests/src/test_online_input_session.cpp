#include "../../core/data_path.h"
#include "../../core/input_session.h"
#include "../../quanpin/quanpin_utils.h"
#include "test_directory_cleanup.h"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
class Database
{
  public:
    explicit Database(const std::filesystem::path &path)
    {
        if (sqlite3_open(metasequoia::path_to_utf8(path).c_str(), &database_) != SQLITE_OK)
        {
            throw std::runtime_error("Failed to create the online-candidate test dictionary.");
        }
    }

    ~Database()
    {
        sqlite3_close(database_);
    }

    void execute(const char *sql)
    {
        char *error = nullptr;
        if (sqlite3_exec(database_, sql, nullptr, nullptr, &error) != SQLITE_OK)
        {
            const std::string message = error == nullptr ? "SQLite operation failed." : error;
            sqlite3_free(error);
            throw std::runtime_error(message);
        }
    }

  private:
    sqlite3 *database_ = nullptr;
};

void require(bool condition, const char *message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

void set_data_directory(const std::filesystem::path &directory)
{
#ifdef _WIN32
    if (_wputenv_s(L"METASEQUOIA_IME_DATA_DIR", directory.c_str()) != 0)
#else
    if (setenv("METASEQUOIA_IME_DATA_DIR", metasequoia::path_to_utf8(directory).c_str(), 1) != 0)
#endif
    {
        throw std::runtime_error("Failed to set the online-candidate test data directory.");
    }
}

void type(metasequoia::InputSession &session, const std::string &text)
{
    for (const char character : text)
    {
        require(session.handle_character(character).handled, "An online-candidate test character was not handled.");
    }
}

bool has_word(const metasequoia::InputSession &session, const std::string &word)
{
    return std::any_of(session.candidates().begin(), session.candidates().end(),
                       [&](const WordItem &candidate) { return candidate.word == word; });
}

bool has_source(const metasequoia::InputSession &session, CandidateSource source)
{
    return std::any_of(session.candidates().begin(), session.candidates().end(),
                       [source](const WordItem &candidate) { return candidate.source == source; });
}

std::vector<std::string> words(const metasequoia::InputSession &session)
{
    std::vector<std::string> result;
    for (const auto &candidate : session.candidates())
    {
        result.push_back(candidate.word);
    }
    return result;
}
} // namespace

int main()
{
    try
    {
        const auto suffix = std::to_string(std::chrono::high_resolution_clock::now().time_since_epoch().count());
        const std::filesystem::path root =
            std::filesystem::temp_directory_path() / ("metasequoia-online-candidate-" + suffix);
        metasequoia::test::ScopedDataDirectoryCleanup cleanup(root);
        std::filesystem::create_directories(root);
        {
            Database database(root / "msime.db");
            database.execute("BEGIN;"
                             "CREATE TABLE tbl_1_a(key TEXT,jp TEXT,value TEXT,weight INTEGER);"
                             "INSERT INTO tbl_1_a VALUES('ang','a','昂',200);"
                             "CREATE TABLE tbl_1_n(key TEXT,jp TEXT,value TEXT,weight INTEGER);"
                             "INSERT INTO tbl_1_n VALUES('ni','n','你',200);"
                             "INSERT INTO tbl_1_n VALUES('ni','n','倪',100);"
                             "CREATE TABLE tbl_2_n(key TEXT,jp TEXT,value TEXT,weight INTEGER);"
                             "INSERT INTO tbl_2_n VALUES('ni''hao','nh','你好',200);"
                             "COMMIT;");
        }
        {
            Database database(root / "english.db");
            database.execute("CREATE TABLE english_words(word TEXT COLLATE BINARY NOT NULL,display TEXT NOT NULL,"
                             "weight INTEGER NOT NULL DEFAULT 0,PRIMARY KEY(word,display)) WITHOUT ROWID;"
                             "INSERT INTO english_words VALUES('ninja','Ninja',100);");
        }
        set_data_directory(root);

        metasequoia::InputSession quanpin(SchemeType::Quanpin);
        type(quanpin, "ni");
        const auto query = quanpin.online_query();
        require(query.has_value(), "Quanpin did not expose an online query.");
        require(query->scheme == SchemeType::Quanpin && query->query_text == "ni" && query->cache_key == "ni" &&
                    query->pinyin_segments == std::vector<std::string>{"ni"} && query->ai_eligible &&
                    !query->identity.empty(),
                "Quanpin exposed the wrong online query state.");

        // 判定只读：问「这条结果还算不算数」不改候选。候选列表里也不出现 AI 来源的项，AI 结果由前端另存。
        const auto words_before = words(quanpin);
        require(quanpin.online_query_is_current(*query), "The query of the live composition was reported stale.");
        require(words(quanpin) == words_before && !has_source(quanpin, CandidateSource::AiSuggestion),
                "Checking an online query changed the candidate list.");

        // 神经整句重排落地时宿主会 reset_cache + recompute 重查一次。重查不能推进请求 generation：
        // 还在路上的请求回来时仍然算数，重查后再取的 query 也和它是同一条。
        quanpin.reset_cache();
        quanpin.recompute_candidates();
        require(quanpin.online_query_is_current(*query),
                "Recomputing candidates invalidated an in-flight online query.");
        const auto recomputed_query = quanpin.online_query();
        require(recomputed_query && recomputed_query->generation == query->generation &&
                    recomputed_query->identity == query->identity && quanpin.online_query_is_current(*recomputed_query),
                "A cache reset and recompute changed the online query of an unchanged composition.");

        auto wrong_query = *query;
        wrong_query.identity += "-stale";
        require(!quanpin.online_query_is_current(wrong_query), "A mismatched query identity was accepted.");
        type(quanpin, "h");
        require(!quanpin.online_query_is_current(*query), "A stale query was accepted after composition changed.");
        // ni'h：末段不是完整音节，这样的输入不给 AI 联想用，带着它回来的结果也不收。
        const auto incomplete_query = quanpin.online_query();
        require(!incomplete_query.has_value() ||
                    (!incomplete_query->ai_eligible && !quanpin.online_query_is_current(*incomplete_query)),
                "An incomplete spelling accepted an AI suggestion.");
        // 退格回到 ni：字面与发请求时相同，却已经是另一代组合，旧结果仍然过期。
        require(quanpin.handle_command(metasequoia::Command::Backspace).handled,
                "Backspace was not handled inside the composition.");
        const auto retyped_query = quanpin.online_query();
        require(retyped_query && retyped_query->identity == query->identity && retyped_query->ai_eligible &&
                    quanpin.online_query_is_current(*retyped_query),
                "Editing back to complete pinyin did not expose a current online query.");
        require(!quanpin.online_query_is_current(*query),
                "Editing back to the same text revived a stale online query.");

        metasequoia::InputSession repeated(SchemeType::Quanpin);
        type(repeated, "ni");
        const auto first_lifetime = repeated.online_query();
        require(first_lifetime.has_value(), "The first repeated composition did not expose an online query.");
        require(repeated.handle_command(metasequoia::Command::Cancel).handled,
                "The first repeated composition was not cancelled.");
        // 组合取消后没有当前输入，还在路上的结果无处可落。
        require(!repeated.online_query().has_value() && !repeated.online_query_is_current(*first_lifetime),
                "A result that arrived after the composition was cancelled was accepted.");
        type(repeated, "ni");
        const auto second_lifetime = repeated.online_query();
        require(second_lifetime.has_value() && repeated.online_query_is_current(*second_lifetime),
                "The current result for a repeated composition was rejected.");
        require(!repeated.online_query_is_current(*first_lifetime),
                "A stale result from an earlier identical composition was accepted.");
        // 两个会话此刻都停在 ni 上：别的会话发出的请求，输入一模一样也不算数。
        require(!quanpin.online_query_is_current(*second_lifetime) && !repeated.online_query_is_current(*retyped_query),
                "Another session's online query was accepted for identical input.");

        metasequoia::InputSession autocorrected(SchemeType::Quanpin);
        autocorrected.set_quanpin_autocorrect_types(quanpin::kAutocorrectNeighbor);
        type(autocorrected, "abg");
        // abg 靠邻键纠错才读成 ang，本身不是完整拼音：这样的输入不给 AI 联想用，带着它回来的结果也不收。
        const auto autocorrected_query = autocorrected.online_query();
        require(autocorrected_query.has_value() && !autocorrected_query->ai_eligible,
                "Autocorrected Quanpin was offered to the AI provider.");
        require(has_word(autocorrected, "昂") && !autocorrected.online_query_is_current(*autocorrected_query),
                "An autocorrected spelling accepted an AI suggestion.");
        require(autocorrected.handle_command(metasequoia::Command::Cancel).handled,
                "Autocorrected Quanpin composition was not cancelled.");
        // 老老实实敲 ang 才适合 AI 联想；纠错那次的请求不会借着同一个读音复活。
        type(autocorrected, "ang");
        const auto plain_query = autocorrected.online_query();
        require(plain_query && plain_query->ai_eligible && autocorrected.online_query_is_current(*plain_query),
                "Plain Quanpin typed after an autocorrected composition was not eligible on its own.");
        require(!autocorrected.online_query_is_current(*autocorrected_query),
                "An autocorrected query was accepted for the plain spelling of the same reading.");

        metasequoia::InputSession mixed(SchemeType::Quanpin);
        metasequoia::EnglishInputOptions english_options;
        english_options.mixed_candidates = true;
        require(mixed.set_english_input_options(english_options), "Mixed English options were rejected.");
        type(mixed, "ni");
        const auto mixed_query = mixed.online_query();
        require(mixed_query.has_value() && mixed.online_query_is_current(*mixed_query),
                "Mixed English input did not expose a current online query.");
        // 混输英文紧跟首个中文候选，列表里只有本地来源；在线结果回来与否都不挪动它们。
        require(mixed.candidates().size() >= 3 && mixed.candidates()[0].word == "你" &&
                    mixed.candidates()[1].source == CandidateSource::EnglishDictionary &&
                    mixed.candidates()[2].word == "倪" && !has_source(mixed, CandidateSource::AiSuggestion),
                "Mixed English candidates were not in their local order.");

        metasequoia::InputSession shuangpin(SchemeType::Shuangpin);
        type(shuangpin, "ni");
        const auto shuangpin_query = shuangpin.online_query();
        require(shuangpin_query.has_value() && shuangpin_query->scheme == SchemeType::Shuangpin &&
                    !shuangpin_query->query_text.empty() && shuangpin_query->ai_eligible,
                "Complete Shuangpin did not expose an online query.");
        require(shuangpin.online_query_is_current(*shuangpin_query), "Shuangpin rejected its own current query.");
        require(shuangpin.handle_character('A').handled && !shuangpin.online_query().has_value(),
                "Active Shuangpin helpcode input was exposed to online providers.");
        require(!shuangpin.online_query_is_current(*shuangpin_query),
                "A query sent before a Shuangpin helpcode was accepted while the helpcode was active.");

        // 切方案会丢弃当前组合：切走、切回再敲出同样的字面，切换之前发出的请求都不再算数。
        metasequoia::InputSession switched(SchemeType::Quanpin);
        type(switched, "ni");
        const auto before_switch = switched.online_query();
        require(before_switch.has_value(), "Quanpin did not expose an online query before a scheme switch.");
        switched.switch_scheme(SchemeType::Shuangpin);
        require(!switched.online_query().has_value() && !switched.online_query_is_current(*before_switch),
                "An online query survived a scheme switch.");
        type(switched, "ni");
        const auto after_switch = switched.online_query();
        require(after_switch && after_switch->scheme == SchemeType::Shuangpin &&
                    switched.online_query_is_current(*after_switch) &&
                    !switched.online_query_is_current(*before_switch),
                "The other scheme accepted a query sent before the switch.");
        switched.switch_scheme(SchemeType::Quanpin);
        type(switched, "ni");
        const auto switched_back = switched.online_query();
        require(switched_back && switched_back->identity == before_switch->identity &&
                    switched.online_query_is_current(*switched_back),
                "Switching back did not expose a current online query.");
        require(!switched.online_query_is_current(*before_switch) && !switched.online_query_is_current(*after_switch),
                "Switching back to the original scheme revived a stale online query.");

        metasequoia::InputSession wubi(SchemeType::Wubi);
        type(wubi, "aaaa");
        require(!wubi.online_query().has_value(), "Wubi unexpectedly exposed an online query.");

        metasequoia::InputSession local_mode(SchemeType::Quanpin);
        require(local_mode.handle_character('U', true).handled && !local_mode.online_query().has_value(),
                "A local input mode unexpectedly exposed an online query.");

        metasequoia::InputSession dedicated(SchemeType::Quanpin);
        type(dedicated, "ni");
        const auto before_dedicated = dedicated.online_query();
        require(before_dedicated.has_value(), "Quanpin did not expose an online query before dedicated English.");
        dedicated.set_dedicated_english_mode(true);
        type(dedicated, "word");
        require(!dedicated.online_query().has_value(), "Dedicated English unexpectedly exposed an online query.");
        require(!dedicated.online_query_is_current(*before_dedicated),
                "A query sent before dedicated English was accepted inside it.");
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "Test failure: %s\n", error.what());
        return 1;
    }
    catch (...)
    {
        std::fprintf(stderr, "An exception escaped the test body.\n");
        return 1;
    }
    return 0;
}
