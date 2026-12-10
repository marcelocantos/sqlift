#include <doctest/doctest.h>
#include "test_helpers.h"
#include <algorithm>
#include <random>
#include <vector>

#include <nlohmann/json.hpp>

using json = nlohmann::json;

TEST_CASE("roundtrip: empty to schema") {
    auto sql =
        "CREATE TABLE users ("
        "  id INTEGER PRIMARY KEY,"
        "  name TEXT NOT NULL,"
        "  email TEXT"
        ");"
        "CREATE INDEX idx_email ON users(email);";

    auto desired_str = parse_schema(sql);
    auto desired = json::parse(desired_str);

    TestDB db;
    auto current = extract_schema(db.db);
    auto plan_str = diff_schemas(current, desired_str);
    apply_plan(db.db, plan_str);

    auto after = json::parse(extract_schema(db.db));
    CHECK(after["tables"].size() == desired["tables"].size());
    CHECK(after["indexes"].size() == desired["indexes"].size());

    // Verify column structure matches
    const auto& dt = desired["tables"]["users"]["columns"];
    const auto& at = after["tables"]["users"]["columns"];
    REQUIRE(dt.size() == at.size());
    for (size_t i = 0; i < dt.size(); ++i) {
        CHECK(dt[i]["name"] == at[i]["name"]);
        CHECK(dt[i]["type"] == at[i]["type"]);
        CHECK(dt[i]["notnull"] == at[i]["notnull"]);
        CHECK(dt[i]["pk"] == at[i]["pk"]);
    }
}

TEST_CASE("roundtrip: idempotent apply") {
    auto sql = "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT);";
    auto desired = parse_schema(sql);

    TestDB db;
    apply_plan(db.db, diff_schemas(extract_schema(db.db), desired));

    // Second diff should be empty
    auto plan_str = diff_schemas(extract_schema(db.db), desired);
    CHECK(json::parse(plan_str)["operations"].empty());
}

TEST_CASE("roundtrip: v1 to v2 migration") {
    auto v1_sql = "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT);";
    auto v2_sql =
        "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT, email TEXT);"
        "CREATE TABLE posts ("
        "  id INTEGER PRIMARY KEY,"
        "  user_id INTEGER REFERENCES users(id),"
        "  title TEXT NOT NULL"
        ");";

    TestDB db;

    // Apply v1
    auto v1 = parse_schema(v1_sql);
    apply_plan(db.db, diff_schemas(extract_schema(db.db), v1));

    // Insert data
    db.exec("INSERT INTO users VALUES (1, 'Alice');");

    // Apply v2
    auto v2 = parse_schema(v2_sql);
    auto plan_str = diff_schemas(extract_schema(db.db), v2);
    apply_plan(db.db, plan_str);

    // Verify data preserved
    CHECK(db.query_text("SELECT name FROM users WHERE id = 1") == "Alice");

    // Verify new table exists
    auto after = json::parse(extract_schema(db.db));
    CHECK(after["tables"].contains("posts"));
    CHECK(after["tables"]["users"]["columns"].size() == 3);

    // Idempotent check
    auto plan2_str = diff_schemas(extract_schema(db.db), v2);
    CHECK(json::parse(plan2_str)["operations"].empty());
}

TEST_CASE("cross-language hash: known DDL produces expected SHA-256") {
    // This DDL and expected hash are shared with the Go test suite
    // (go/sqlift/schema_test.go TestCrossLanguageHash). If either the C++
    // or Go hash implementation diverges, one test will fail.
    auto ddl =
        "CREATE TABLE users ("
        "    id INTEGER PRIMARY KEY,"
        "    name TEXT NOT NULL,"
        "    email TEXT COLLATE NOCASE,"
        "    age INTEGER CHECK(age > 0),"
        "    FOREIGN KEY (id) REFERENCES users(id) ON DELETE CASCADE ON UPDATE NO ACTION"
        ");"
        "CREATE TABLE posts ("
        "    id INTEGER PRIMARY KEY,"
        "    user_id INTEGER NOT NULL REFERENCES users(id),"
        "    title TEXT NOT NULL DEFAULT '',"
        "    body TEXT"
        ");"
        "CREATE INDEX idx_posts_user ON posts(user_id);"
        "CREATE UNIQUE INDEX idx_users_email ON users(email);"
        "CREATE VIEW active_users AS SELECT id, name FROM users WHERE age > 18;"
        "CREATE TRIGGER trg_posts_delete AFTER DELETE ON posts BEGIN SELECT 1; END;";

    auto schema_str = parse_schema(ddl);
    CHECK(schema_hash(schema_str) == "v2:fb1221cc9500b63a08264d3dfae36308f355bd23a91b81d7fed3d195d4be4992");
}

TEST_CASE("roundtrip: v1 to v2 to v3 breaking change rejected") {
    auto v1 = "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT);";
    auto v2 = "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT, email TEXT);";
    auto v3 = "CREATE TABLE users (id INTEGER PRIMARY KEY, email TEXT NOT NULL);";

    TestDB db;

    // v1
    apply_plan(db.db, diff_schemas(extract_schema(db.db), parse_schema(v1)));
    db.exec("INSERT INTO users VALUES (1, 'Alice');");

    // v2
    apply_plan(db.db, diff_schemas(extract_schema(db.db), parse_schema(v2)));

    // v3 makes email NOT NULL -- a data-dependent change. The diff
    // produces a plan, but apply rejects it without ALLOW_DATA_DEPENDENT.
    auto plan_str = diff_schemas(extract_schema(db.db), parse_schema(v3));
    CHECK(plan_has_data_dependent(plan_str));
    CHECK(apply_err(db.db, plan_str, SQLIFT_ALLOW_REBUILD)
          == SQLIFT_BREAKING_CHANGE_ERROR);
}

// Property: for a generated schema, applying it to an empty database and
// extracting gives a schema that diffs empty against the parse of the DDL,
// and changing any one generated table is seen by diff.
TEST_CASE("property: generated schemas round-trip through apply and extract") {
    std::mt19937 rng(20261210);
    auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
    const char* types[] = {"INTEGER", "TEXT", "REAL", "BLOB", ""};
    // Names that look like keywords the text reader cares about.
    const char* names[] = {"checked", "constraint_id", "uniq", "\"check\"",
                           "\"a,b\"", "whereabouts", "generated_at", "n"};

    auto gen_table = [&](int t) {
        std::string name = "t" + std::to_string(t);
        std::string sql = "CREATE TABLE " + name + " (\n  id INTEGER PRIMARY KEY";
        int ncols = 1 + pick(5);
        std::vector<std::string> cols;
        bool untyped = false;
        for (int c = 0; c < ncols; ++c) {
            std::string col = std::string(names[pick(8)]);
            if (std::find(cols.begin(), cols.end(), col) != cols.end()) continue;
            cols.push_back(col);
            const char* type = types[pick(5)];
            if (!*type) untyped = true;
            sql += ",\n  " + col + " " + type;
            if (pick(4) == 0) sql += " NOT NULL DEFAULT 0";
            if (pick(4) == 0) sql += " UNIQUE";
            if (pick(4) == 0) sql += " CHECK (" + col + " <> 'x, CHECK (y)')";
            if (pick(5) == 0) sql += " /* UNIQUE CHECK (1), comment */";
        }
        if (cols.size() >= 2 && pick(3) == 0)
            sql += ",\n  UNIQUE (" + cols[0] + ", " + cols[1] + ")";
        if (pick(3) == 0) sql += ",\n  CONSTRAINT positive CHECK (id > 0)";
        if (t > 0 && pick(3) == 0)
            sql += ",\n  FOREIGN KEY (id) REFERENCES t" + std::to_string(pick(t)) + "(id)";
        sql += " -- ) UNIQUE, CHECK (1)\n)";
        if (!untyped && pick(4) == 0) sql += " STRICT";
        sql += ";\n";
        if (!cols.empty() && pick(2) == 0) {
            const char* forms[] = {"(%s)", "(%s DESC)", "(lower(%s))", "(%s) WHERE id > 1"};
            std::string form = forms[pick(4)];
            form.replace(form.find("%s"), 2, cols[0]);
            sql += "CREATE INDEX ix_" + name + " ON " + name + form + ";\n";
        }
        if (pick(3) == 0)
            sql += "CREATE VIEW v_" + name + " AS SELECT id FROM " + name + ";\n";
        return sql;
    };

    for (int round = 0; round < 200; ++round) {
        int ntables = 1 + pick(4);
        std::vector<std::string> tables;
        std::string ddl;
        for (int t = 0; t < ntables; ++t) {
            tables.push_back(gen_table(t));
            ddl += tables.back();
        }
        CAPTURE(ddl);
        auto desired = parse_schema(ddl.c_str());

        TestDB db;
        apply_plan(db.db, diff_schemas(extract_schema(db.db), desired));
        auto leftover = json::parse(diff_schemas(extract_schema(db.db), desired));
        CHECK(leftover["operations"].empty());

        // Regenerate one table; if its text differs, diff must see a change
        // and applying it must converge.
        int victim = pick(ntables);
        std::string changed_table = gen_table(victim);
        if (changed_table == tables[victim]) continue;
        std::string changed;
        for (int t = 0; t < ntables; ++t)
            changed += t == victim ? changed_table : tables[t];
        CAPTURE(changed);
        auto desired2 = parse_schema(changed.c_str());
        auto plan2 = diff_schemas(extract_schema(db.db), desired2);
        CHECK_FALSE(json::parse(plan2)["operations"].empty());
        apply_plan(db.db, plan2, SQLIFT_ALLOW_ALL);
        auto leftover2 = json::parse(diff_schemas(extract_schema(db.db), desired2));
        CHECK(leftover2["operations"].empty());
    }
}

TEST_CASE("sqlift_schema_hash_v1 keeps the pre-v2 digest") {
    // Same DDL as the cross-language snapshot above; this is the digest that
    // snapshot carried before the hash was versioned.
    auto ddl =
        "CREATE TABLE users ("
        "    id INTEGER PRIMARY KEY,"
        "    name TEXT NOT NULL,"
        "    email TEXT COLLATE NOCASE,"
        "    age INTEGER CHECK(age > 0),"
        "    FOREIGN KEY (id) REFERENCES users(id) ON DELETE CASCADE ON UPDATE NO ACTION"
        ");"
        "CREATE TABLE posts ("
        "    id INTEGER PRIMARY KEY,"
        "    user_id INTEGER NOT NULL REFERENCES users(id),"
        "    title TEXT NOT NULL DEFAULT '',"
        "    body TEXT"
        ");"
        "CREATE INDEX idx_posts_user ON posts(user_id);"
        "CREATE UNIQUE INDEX idx_users_email ON users(email);"
        "CREATE VIEW active_users AS SELECT id, name FROM users WHERE age > 18;"
        "CREATE TRIGGER trg_posts_delete AFTER DELETE ON posts BEGIN SELECT 1; END;";
    auto schema_str = parse_schema(ddl);
    int et = 0;
    char* em = nullptr;
    CStr hash(sqlift_schema_hash_v1(schema_str.c_str(), &et, &em));
    CHECK(hash.str() == "e712ade60030bfb83109e2bc49ba2d6d3025ade275dffde2a33ea5279dc99c13");
}
