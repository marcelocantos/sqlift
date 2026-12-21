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

// --- Defaults that are expressions -----------------------------------------

namespace {

// Rows of t as "a|b" lines, after migrating `from` (with `rows`) to `to`.
std::string migrated(const std::string& from, const std::string& rows, const std::string& to,
                     const std::string& select, json fill = nullptr,
                     unsigned int allow = SQLIFT_ALLOW_ALL) {
    TestDB db;
    db.exec(from.c_str());
    db.exec(rows.c_str());
    auto desired = json::parse(parse_schema(to.c_str()));
    if (!fill.is_null()) {
        for (auto& col : desired["tables"]["t"]["columns"]) {
            if (fill.contains(col["name"])) col["fill"] = fill[col["name"]];
        }
    }
    apply_plan(db.db, diff_schemas(extract_schema(db.db), desired.dump()), allow);
    // Migrated means migrated: the next diff finds nothing left to do.
    CHECK(json::parse(diff_schemas(extract_schema(db.db), parse_schema(to.c_str())))
              ["operations"].empty());
    return db.query_text(("SELECT group_concat(" + select + ", ';') FROM t").c_str());
}

}  // namespace

TEST_CASE("roundtrip: a column with any default can be added to a table that has rows") {
    const std::string from = "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT);";
    const std::string rows = "INSERT INTO t VALUES (1, 'a'), (2, 'b')";
    struct Case { const char* def; const char* value; bool rebuilt; };
    for (const Case& c : std::initializer_list<Case>{
             // Written as constants: SQLite adds the column in place.
             {"5", "5", false}, {"-5", "-5", false}, {"+5", "5", false}, {"- 1.5", "-1.5", false},
             {"'it''s'", "it's", false}, {"x'41'", "A", false}, {"TRUE", "1", false},
             {"word", "word", false}, {"\"two words\"", "two words", false}, {"(7)", "7", false},
             // Expressions: SQLite refuses to add them to a table with rows.
             {"('a' || 'b')", "ab", true}, {"(1 + 2)", "3", true}, {"(abs(-4))", "4", true},
             {"(CASE WHEN 1 THEN 'x' ELSE 'y' END)", "x", true},
             {"(length(lower('N') || char(65)))", "2", true}}) {
        CAPTURE(c.def);
        for (std::string added : {" DEFAULT ", " NOT NULL DEFAULT "}) {
            const std::string to = "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT, n" +
                                   added + c.def + ");";
            const auto plan = json::parse(diff_schemas(parse_schema(from.c_str()),
                                                       parse_schema(to.c_str())));
            REQUIRE(plan["operations"].size() == 1);
            CHECK(plan["operations"][0]["type"] == (c.rebuilt ? "RebuildTable" : "AddColumn"));
            CHECK(migrated(from, rows, to, "id || v || CAST(n AS TEXT)") ==
                  std::string("1a") + c.value + ";2b" + c.value);
        }
    }
}

TEST_CASE("roundtrip: a default of the moment or of the database is no value for rows already there") {
    // Every way to say "now" and "any".
    const std::string from = "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT);";
    for (std::string def : {"CURRENT_TIMESTAMP", "current_date", "Current_Time", "(datetime('now'))",
                            "(length(CURRENT_TIMESTAMP))", "(unixepoch())", "(randomblob(16))",
                            "(random() % 7)"}) {
        for (bool last : {true, false}) {
            CAPTURE(def);
            CAPTURE(last);
            const std::string added = "n TEXT NOT NULL DEFAULT " + def;
            const std::string to = "CREATE TABLE t (id INTEGER PRIMARY KEY, " +
                                   (last ? "v TEXT, " + added : added + ", v TEXT") + ");";
            TestDB db;
            db.exec((from + "INSERT INTO t VALUES (1, 'a'), (2, 'b')").c_str());
            const auto before = extract_schema(db.db);
            const auto plan = diff_schemas(before, parse_schema(to.c_str()));
            CHECK_THROWS_WITH(apply_plan(db.db, plan, SQLIFT_ALLOW_ALL),
                              doctest::Contains("Table 't' has rows, and the DEFAULT of its new column 'n'"));
            CHECK(extract_schema(db.db) == before);
            // Said outright, it will do: evaluated for each row.
            auto desired = json::parse(parse_schema(to.c_str()));
            for (auto& col : desired["tables"]["t"]["columns"]) {
                if (col["name"] == "n") col["fill"] = def;
            }
            apply_plan(db.db, diff_schemas(before, desired.dump()), SQLIFT_ALLOW_ALL);
            CHECK(db.query_int64("SELECT count(n) FROM t") == 2);
            if (def == "(randomblob(16))") CHECK(db.query_int64("SELECT count(DISTINCT n) FROM t") == 2);
            // With no rows there is nothing to say.
            TestDB empty;
            empty.exec(from.c_str());
            CHECK_NOTHROW(apply_plan(empty.db, diff_schemas(extract_schema(empty.db), parse_schema(to.c_str()))));
        }
    }
}

TEST_CASE("diff: a default only the application's functions can work out is taken for one that differs") {
    // Where it has them it may well be the name of the device.
    const auto plan = json::parse(diff_schemas(parse_schema("CREATE TABLE t (id INTEGER PRIMARY KEY);"),
        parse_schema("CREATE TABLE t (id INTEGER PRIMARY KEY, site TEXT DEFAULT (here()), n INT DEFAULT (1 + 1));")));
    CHECK(plan["operations"][0]["unfilled"] == json::array({"site"}));
}

TEST_CASE("roundtrip: an expression default is added to every kind of table") {
    // Its indexes, triggers and the views over it come through the rebuild.
    TestDB db;
    db.exec("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT, g TEXT AS (v || '!') STORED) STRICT;"
            "CREATE INDEX t_v ON t (v); CREATE VIEW w AS SELECT v FROM t;"
            "CREATE TABLE seen (v TEXT);"
            "CREATE TRIGGER t_ai AFTER INSERT ON t BEGIN INSERT INTO seen VALUES (new.v); END;"
            "CREATE TABLE k (a TEXT PRIMARY KEY, b TEXT) WITHOUT ROWID;"
            "INSERT INTO t (id, v) VALUES (1, 'a'); INSERT INTO k VALUES ('x', 'y')");
    const char* to =
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT, g TEXT AS (v || '!') STORED,"
        " n TEXT NOT NULL DEFAULT (lower('N'))) STRICT;"
        "CREATE INDEX t_v ON t (v); CREATE VIEW w AS SELECT v FROM t;"
        "CREATE TABLE seen (v TEXT);"
        "CREATE TRIGGER t_ai AFTER INSERT ON t BEGIN INSERT INTO seen VALUES (new.v); END;"
        "CREATE TABLE k (a TEXT PRIMARY KEY, b TEXT, n TEXT DEFAULT (lower('N'))) WITHOUT ROWID;";
    apply_plan(db.db, diff_schemas(extract_schema(db.db), parse_schema(to)));
    CHECK(db.query_text("SELECT v || g || n FROM t") == "aa!n");
    CHECK(db.query_text("SELECT a || b || n FROM k") == "xyn");
    db.exec("INSERT INTO t (id, v) VALUES (2, 'b')");
    CHECK(db.query_text("SELECT group_concat(v) FROM seen") == "a,b");
    CHECK(db.query_text("SELECT group_concat(v) FROM w") == "a,b");
    CHECK(json::parse(diff_schemas(extract_schema(db.db), parse_schema(to)))["operations"].empty());
}

TEST_CASE("diff: a NOT NULL column whose default is NULL depends on the rows") {
    const auto plan = diff_schemas(parse_schema("CREATE TABLE t (id INTEGER PRIMARY KEY);"),
        parse_schema("CREATE TABLE t (id INTEGER PRIMARY KEY, n TEXT NOT NULL DEFAULT null);"));
    CHECK(plan_has_data_dependent(plan));
}

TEST_CASE("roundtrip: a column's fill gives each existing row its own value") {
    const std::string from = "CREATE TABLE t (id INTEGER PRIMARY KEY, who TEXT);";
    const std::string rows = "INSERT INTO t VALUES (1, 'x'), (2, 'y')";
    const std::string def = "site TEXT NOT NULL DEFAULT ('here')";
    // Wherever the column goes, and whatever its default: a constant one
    // would otherwise be added in place, to every row alike.
    for (std::string to : {"CREATE TABLE t (id INTEGER PRIMARY KEY, who TEXT, " + def + ");",
                           "CREATE TABLE t (id INTEGER PRIMARY KEY, " + def + ", who TEXT);",
                           std::string("CREATE TABLE t (id INTEGER PRIMARY KEY, who TEXT, "
                                       "site TEXT NOT NULL DEFAULT 'here');"),
                           std::string("CREATE TABLE t (id INTEGER PRIMARY KEY, who TEXT, "
                                       "site TEXT NOT NULL);")}) {
        CAPTURE(to);
        CHECK(migrated(from, rows, to, "id || who || site", {{"site", "upper(t.who)"}}) ==
              "1xX;2yY");
    }
    // A row the expression has nothing for stops the migration, and changes
    // nothing.
    TestDB db;
    db.exec((from + rows).c_str());
    auto desired = json::parse(parse_schema(
        ("CREATE TABLE t (id INTEGER PRIMARY KEY, who TEXT, " + def + ");").c_str()));
    desired["tables"]["t"]["columns"][2]["fill"] = "CASE who WHEN 'x' THEN 'X' END";
    const auto before = extract_schema(db.db);
    const auto plan = diff_schemas(before, desired.dump());
    CHECK_THROWS_WITH(apply_plan(db.db, plan, SQLIFT_ALLOW_ALL), doctest::Contains("NOT NULL"));
    CHECK(extract_schema(db.db) == before);
    CHECK(db.query_int64("SELECT count(*) FROM t") == 2);
    // It is no part of the schema: the hash and the comparison leave it out,
    // and a column that is there already keeps its values.
    auto there = json::parse(before);
    there["tables"]["t"]["columns"][1]["fill"] = "'lost'";
    CHECK(schema_hash(there.dump()) == schema_hash(before));
    CHECK(json::parse(diff_schemas(before, there.dump()))["operations"].empty());
}

TEST_CASE("roundtrip: a rebuild in the caller's transaction never deletes the rows that refer to the table") {
    // Dropping the old table deletes its rows, and with foreign keys on that
    // reaches the rows that refer to them. The switch that prevents it does
    // nothing inside a transaction.
    const char* to = "CREATE TABLE t (id INTEGER PRIMARY KEY, n TEXT DEFAULT (lower('N')));"
                     "CREATE TABLE child (id INTEGER PRIMARY KEY, t INTEGER REFERENCES T(id) ON DELETE ";
    for (std::string action : {"CASCADE", "SET NULL", "NO ACTION"}) {
        for (bool inside : {true, false}) {
            CAPTURE(action);
            CAPTURE(inside);
            TestDB db;
            db.exec(("CREATE TABLE t (id INTEGER PRIMARY KEY);"
                     "CREATE TABLE child (id INTEGER PRIMARY KEY, t INTEGER REFERENCES T(id) ON DELETE " +
                     action + "); PRAGMA foreign_keys = ON;"
                     "INSERT INTO t VALUES (1); INSERT INTO child VALUES (10, 1)").c_str());
            const auto plan = diff_schemas(extract_schema(db.db), parse_schema((to + action + ");").c_str()));
            if (inside) db.exec("BEGIN");
            bool done = true;
            try { apply_plan(db.db, plan); } catch (const std::runtime_error&) { done = false; }
            CHECK(done == !inside);
            if (inside) db.exec("COMMIT");
            CHECK(db.query_int64("SELECT count(*) FROM child WHERE t = 1") == 1);
            CHECK(db.query_int64("PRAGMA foreign_keys") == 1);
        }
    }
}

TEST_CASE("diff: a table made from JSON without its SQL keeps the brackets of an expression default") {
    auto desired = json::parse(parse_schema(
        "CREATE TABLE t (id INTEGER PRIMARY KEY, n TEXT DEFAULT (lower('N')), k INT DEFAULT -5);"));
    desired["tables"]["t"]["raw_sql"] = "";
    TestDB db;
    apply_plan(db.db, diff_schemas(extract_schema(db.db), desired.dump()));
    db.exec("INSERT INTO t (id) VALUES (1)");
    CHECK(db.query_text("SELECT n || k FROM t") == "n-5");
}

TEST_CASE("roundtrip: a rebuild never lets an AUTOINCREMENT table give an id out twice") {
    // SQLite keeps the highest id a table ever gave out in sqlite_sequence,
    // and DROP TABLE forgets it.
    struct { const char* what; const char* before; int64_t next; } cases[] = {
        {"the last rows deleted",
         "INSERT INTO t (v) VALUES ('1'),('2'),('3'),('4'),('5'); DELETE FROM t WHERE id > 2;", 6},
        {"all rows deleted",
         "INSERT INTO t (v) VALUES ('1'),('2'),('3'); DELETE FROM t;", 4},
        {"never used", "", 1},
        {"a sequence raised by hand",
         "INSERT INTO t (v) VALUES ('1'); UPDATE sqlite_sequence SET seq = 41 WHERE name = 't';", 42},
        {"a sequence lowered by hand",
         "INSERT INTO t (id, v) VALUES (9, '9'); UPDATE sqlite_sequence SET seq = 3 WHERE name = 't';", 10},
        {"its row deleted by hand",
         "INSERT INTO t (id, v) VALUES (9, '9'); DELETE FROM sqlite_sequence WHERE name = 't';", 10},
    };
    for (const auto& c : cases) {
        CAPTURE(c.what);
        TestDB db;
        db.exec("CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT, v TEXT);"
                "CREATE TABLE other (id INTEGER PRIMARY KEY AUTOINCREMENT);"
                "INSERT INTO other VALUES (100)");
        db.exec(c.before);
        // Twice: what the first rebuild leaves, the second must find.
        for (const char* type : {"INTEGER", "BLOB"}) {
            const auto desired = parse_schema((std::string(
                "CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT, v ") + type + ");"
                "CREATE TABLE other (id INTEGER PRIMARY KEY AUTOINCREMENT);").c_str());
            apply_plan(db.db, diff_schemas(extract_schema(db.db), desired), SQLIFT_ALLOW_ALL);
        }
        CHECK(db.query_int64("SELECT count(*) FROM sqlite_sequence WHERE name = 't'") <= 1);
        CHECK(db.query_int64("SELECT count(*) FROM sqlite_sequence WHERE name NOT IN ('t', 'other')") == 0);
        CHECK(db.query_int64("SELECT seq FROM sqlite_sequence WHERE name = 'other'") == 100);
        db.exec("INSERT INTO t (v) VALUES (x'00')");
        CHECK(db.query_int64("SELECT max(id) FROM t") == c.next);
    }
    // A table that becomes AUTOINCREMENT, or stops being so, in a rebuild.
    for (bool to : {true, false}) {
        CAPTURE(to);
        const std::string with = "INTEGER PRIMARY KEY AUTOINCREMENT, v ", without = "INTEGER PRIMARY KEY, v ";
        TestDB db;
        db.exec(("CREATE TABLE t (id " + (to ? without : with) + "TEXT);"
                 "INSERT INTO t VALUES (7, 'x')").c_str());
        apply_plan(db.db, diff_schemas(extract_schema(db.db), parse_schema(
            ("CREATE TABLE t (id " + (to ? with : without) + "BLOB);").c_str())), SQLIFT_ALLOW_ALL);
        db.exec("INSERT INTO t (v) VALUES ('y')");
        CHECK(db.query_int64("SELECT max(id) FROM t") == 8);
    }
}

TEST_CASE("roundtrip: a rebuild keeps the rowids of a table that does not name them") {
    struct { const char* from; const char* to; const char* rowid; } cases[] = {
        {"(k TEXT PRIMARY KEY, v TEXT)", "(k TEXT PRIMARY KEY, v BLOB)", "rowid"},
        {"(k TEXT, v TEXT)", "(k TEXT, v BLOB)", "rowid"},
        // A column may take the name, and another is left for the rowid.
        {"(k TEXT, v TEXT, RowId TEXT)", "(k TEXT, v BLOB, RowId TEXT)", "_rowid_"},
        {"(k TEXT, v TEXT)", "(k TEXT, v BLOB, rowid TEXT)", "_rowid_"},
        // A key that was the rowid stays it.
        {"(k INTEGER PRIMARY KEY, v TEXT)", "(k INTEGER PRIMARY KEY, v BLOB)", "rowid"},
        {"(k INTEGER PRIMARY KEY, v TEXT)", "(k INT, v TEXT)", "rowid"},
        // And one that the table gains is it.
        {"(k TEXT, v TEXT)", "(id INTEGER PRIMARY KEY, k TEXT, v TEXT)", "id"},
    };
    for (const auto& c : cases) {
        CAPTURE(c.from);
        CAPTURE(c.to);
        TestDB db;
        db.exec((std::string("CREATE TABLE t ") + c.from + ";"
                 "INSERT INTO t (k, v) VALUES (1, 'a'), (2, 'b'), (3, 'c');"
                 "DELETE FROM t WHERE k = 2").c_str());
        apply_plan(db.db, diff_schemas(extract_schema(db.db), parse_schema(
            (std::string("CREATE TABLE t ") + c.to + ";").c_str())), SQLIFT_ALLOW_ALL);
        CHECK(db.query_text((std::string("SELECT group_concat(") + c.rowid +
                             " || k, ';') FROM (SELECT " + c.rowid + ", k FROM t ORDER BY k)").c_str()) ==
              "11;33");
    }
    // Where there is none, or it cannot be named, the rows are what counts.
    for (auto [from, to] : {
            std::pair{"(k TEXT PRIMARY KEY, v TEXT) WITHOUT ROWID", "(k TEXT PRIMARY KEY, v BLOB)"},
            std::pair{"(k TEXT PRIMARY KEY, v TEXT)", "(k TEXT PRIMARY KEY, v BLOB) WITHOUT ROWID"},
            std::pair{"(k TEXT, v TEXT, rowid, oid, _rowid_)", "(k TEXT, v BLOB, rowid, oid, _rowid_)"},
            // The rowid of a row whose key changes with its type is the new key.
            std::pair{"(k TEXT PRIMARY KEY, v TEXT)", "(k INTEGER PRIMARY KEY, v TEXT)"}}) {
        CAPTURE(from);
        CAPTURE(to);
        TestDB db;
        db.exec((std::string("CREATE TABLE t ") + from +
                 "; INSERT INTO t (k, v) VALUES (5, 'a'), (3, 'c')").c_str());
        apply_plan(db.db, diff_schemas(extract_schema(db.db), parse_schema(
            (std::string("CREATE TABLE t ") + to + ";").c_str())), SQLIFT_ALLOW_ALL);
        CHECK(db.query_text("SELECT group_concat(k || v, ';') FROM (SELECT k, v FROM t ORDER BY k)") == "3c;5a");
    }
}

TEST_CASE("roundtrip: a rebuild leaves every view and trigger as it was") {
    // Whatever way they name the table, wherever they are, and whether or not
    // they were in order before: none of it is the migration's business.
    const char* cases[] = {
        "CREATE VIEW v AS SELECT id FROM t",
        "CREATE VIEW v AS SELECT id FROM T",
        "CREATE VIEW v AS SELECT id FROM t; CREATE VIEW w AS SELECT id FROM V",
        "CREATE VIEW v AS SELECT id FROM nowhere",
        "CREATE VIEW v AS SELECT gone FROM t",
        "CREATE TEMP VIEW v AS SELECT id FROM t",
        "CREATE VIEW v AS SELECT id FROM t; CREATE TRIGGER g INSTEAD OF INSERT ON V BEGIN SELECT 1; END",
        "CREATE TRIGGER g AFTER INSERT ON o BEGIN INSERT INTO T (id) VALUES (new.id); END",
        "CREATE TEMP TRIGGER g AFTER INSERT ON o BEGIN INSERT INTO t (id) VALUES (new.id); END",
        "CREATE TRIGGER g AFTER INSERT ON o BEGIN INSERT INTO nowhere VALUES (1); END",
        "CREATE TRIGGER g AFTER INSERT ON t BEGIN INSERT INTO o VALUES (new.id); END",
        "CREATE TRIGGER g AFTER INSERT ON T BEGIN INSERT INTO o VALUES (new.id); END",
        "CREATE TEMP TRIGGER g AFTER INSERT ON t BEGIN INSERT INTO o VALUES (new.id); END",
        "CREATE TRIGGER temp.\"g h\" AFTER INSERT ON main.T BEGIN INSERT INTO o VALUES (new.id); END",
        "CREATE TEMP TRIGGER \"g h\" AFTER INSERT ON main.T BEGIN INSERT INTO o VALUES (new.id); END",
    };
    const char* objects =
        "SELECT ifnull(group_concat(x, char(10)), '') FROM (SELECT type || name || sql AS x FROM "
        "(SELECT * FROM sqlite_master UNION ALL SELECT * FROM sqlite_temp_master) "
        "WHERE type IN ('view', 'trigger') ORDER BY 1)";
    for (const char* sql : cases) {
        for (int legacy : {0, 1}) {
            CAPTURE(sql);
            CAPTURE(legacy);
            TestDB db;
            db.exec("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); CREATE TABLE o (id INTEGER PRIMARY KEY)");
            db.exec(sql);
            db.exec(("PRAGMA legacy_alter_table = " + std::to_string(legacy)).c_str());
            const auto before = db.query_text(objects);
            CHECK(before != "");
            const auto was = extract_schema(db.db);
            auto desired = json::parse(was);
            desired["tables"]["t"] = json::parse(parse_schema(
                "CREATE TABLE t (id INTEGER PRIMARY KEY, v BLOB);"))["tables"]["t"];
            apply_plan(db.db, diff_schemas(was, desired.dump()), SQLIFT_ALLOW_REBUILD);
            CHECK(db.query_text("SELECT type FROM pragma_table_info('t') WHERE name = 'v'") == "BLOB");
            CHECK(db.query_text(objects) == before);
            CHECK(db.query_int64("PRAGMA legacy_alter_table") == legacy);
        }
    }
}

TEST_CASE("roundtrip: a view made again keeps its triggers") {
    for (const char* on : {"v", "V"}) {
        CAPTURE(on);
        TestDB db;
        db.exec("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); CREATE VIEW v AS SELECT id FROM t");
        db.exec((std::string("CREATE TRIGGER g INSTEAD OF INSERT ON ") + on + " BEGIN SELECT 1; END").c_str());
        auto desired = json::parse(extract_schema(db.db));
        desired["views"]["v"]["sql"] = "CREATE VIEW v AS SELECT id, v FROM t";
        apply_plan(db.db, diff_schemas(extract_schema(db.db), desired.dump()), SQLIFT_ALLOW_ALL);
        CHECK(db.query_text("SELECT sql FROM sqlite_master WHERE name = 'v'") == "CREATE VIEW v AS SELECT id, v FROM t");
        CHECK(db.query_int64("SELECT count(*) FROM sqlite_master WHERE name = 'g'") == 1);
    }
}
