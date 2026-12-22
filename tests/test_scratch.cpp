// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

// SQL from someone else runs in a scratch database that can reach nothing
// outside itself (sqlift_open_scratch): sqlift_parse runs it there.

#include <doctest/doctest.h>
#include "test_helpers.h"

#include <filesystem>
#include <sqlite3.h>
#include <string>

namespace {

namespace fs = std::filesystem;

// A path in the temporary directory that does not exist yet.
fs::path fresh_path(const char* stem) {
    auto p = fs::temp_directory_path() /
             (std::string("sqlift-scratch-") + stem + "-" +
              std::to_string(reinterpret_cast<std::uintptr_t>(&stem)) + ".db");
    fs::remove(p);
    return p;
}

// Whether sqlift_parse refuses the DDL, and the error it gives.
std::string parse_error(const std::string& ddl) {
    int et = 0;
    char* em = nullptr;
    char* out = sqlift_parse(ddl.c_str(), &et, &em);
    std::string why = em ? em : "";
    sqlift_free(out);
    sqlift_free(em);
    return out ? std::string() : why.empty() ? "(no message)" : why;
}

}  // namespace

TEST_CASE("scratch: a parse cannot attach a file, so cannot create one") {
    const auto path = fresh_path("attach");
    const auto why = parse_error("ATTACH DATABASE '" + path.string() +
                                 "' AS side; CREATE TABLE side.pwned (x)");
    CHECK_FALSE(why.empty());
    CHECK_FALSE(fs::exists(path));
}

TEST_CASE("scratch: a parse cannot VACUUM INTO a file") {
    const auto path = fresh_path("vacuum");
    CHECK_FALSE(parse_error("CREATE TABLE t (id INTEGER PRIMARY KEY); VACUUM INTO '" +
                            path.string() + "'").empty());
    CHECK_FALSE(fs::exists(path));
}

TEST_CASE("scratch: pragmas beyond the short list are refused") {
    CHECK_FALSE(parse_error("PRAGMA temp_store_directory = '/tmp'").empty());
    CHECK_FALSE(parse_error("PRAGMA journal_mode = OFF").empty());
    CHECK_FALSE(parse_error("PRAGMA writable_schema = ON").empty());
    CHECK_FALSE(parse_error("PRAGMA temp.foreign_keys = ON").empty());
    CHECK(parse_error("PRAGMA foreign_keys = ON; CREATE TABLE t (id INTEGER PRIMARY KEY)").empty());
}

TEST_CASE("scratch: nothing is made or written outside main") {
    CHECK_FALSE(parse_error("CREATE TEMP TABLE t (x)").empty());
    CHECK_FALSE(parse_error("CREATE TABLE t (id INTEGER PRIMARY KEY); "
                            "CREATE TEMP TRIGGER g AFTER INSERT ON t BEGIN SELECT 1; END").empty());
    CHECK_FALSE(parse_error("CREATE TEMP VIEW v AS SELECT 1").empty());
}

TEST_CASE("scratch: no extension is loaded") {
    CHECK_FALSE(parse_error("SELECT load_extension('nothing')").empty());
}

TEST_CASE("scratch: a query that would never finish ends") {
    CHECK_FALSE(parse_error("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c) "
                            "SELECT count(*) FROM c").empty());
}

TEST_CASE("scratch: an ordinary schema script still parses, ALTER included") {
    CHECK(parse_error("CREATE TABLE t (id INTEGER PRIMARY KEY, a TEXT);"
                      "ALTER TABLE t ADD COLUMN b INTEGER DEFAULT (abs(-2));"
                      "CREATE INDEX t_a ON t (a);"
                      "CREATE VIEW v AS SELECT lower(a) FROM t;"
                      "CREATE TRIGGER g AFTER INSERT ON t BEGIN UPDATE t SET b = 1 WHERE id = new.id; END;"
                      "INSERT INTO t (a) VALUES ('x'); DELETE FROM t;").empty());
}

TEST_CASE("scratch: sqlift_open_scratch hands back such a database") {
    char* em = nullptr;
    sqlite3* db = sqlift_open_scratch(&em);
    REQUIRE(db);
    CHECK(em == nullptr);
    const auto path = fresh_path("open");
    const std::string attach = "ATTACH '" + path.string() + "' AS side";
    CHECK(sqlite3_exec(db, attach.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK);
    CHECK(sqlite3_exec(db, "CREATE TABLE t (id INTEGER PRIMARY KEY)", nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);
    CHECK_FALSE(fs::exists(path));
}
