#pragma once

#include "../core/word_item.h"
#include <cstddef>
#include <sqlite3.h>
#include <string>
#include <vector>

class EnglishDictionary
{
  public:
    static constexpr size_t kMixedCandidateLimit = 32;

    explicit EnglishDictionary(std::string db_path, bool initialize_schema = true);
    ~EnglishDictionary();

    EnglishDictionary(const EnglishDictionary &) = delete;
    EnglishDictionary &operator=(const EnglishDictionary &) = delete;

    std::vector<WordItem> query_prefix(const std::string &prefix, size_t limit = 5);
    // The mixed budget counts distinct words. Also retain the first five legacy
    // display rows so existing casing choices and their fixed positions survive.
    // At most kMixedCandidateLimit + 5 real dictionary rows are returned.
    std::vector<WordItem> query_mixed_prefix(const std::string &prefix, size_t limit = kMixedCandidateLimit);
    bool ready();
    static bool ensure_schema(const std::string &db_path);

  private:
    bool ensure_query_statement();
    bool ensure_mixed_query_statement();
    void close_database();

  private:
    std::string db_path_;
    sqlite3 *db_ = nullptr;
    sqlite3_stmt *query_statement_ = nullptr;
    sqlite3_stmt *mixed_query_statement_ = nullptr;
};
