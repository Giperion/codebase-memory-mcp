#include "commands.h"
#include "sqlite3/sqlite3.h"

// The labels of the graph; what is not here (File, Module, Folder ...) is not a symbol.
static std::string kind_of(const std::string &label) {
    static const std::map<std::string, std::string> kinds = {{"Class", "class"},
                                                             {"Struct", "struct"},
                                                             {"Union", "union"},
                                                             {"Interface", "interface"},
                                                             {"Trait", "interface"},
                                                             {"Enum", "enum"},
                                                             {"EnumMember", "enum_member"},
                                                             {"Function", "function"},
                                                             {"Method", "method"},
                                                             {"Field", "field"},
                                                             {"Property", "property"},
                                                             {"Variable", "variable"},
                                                             {"Constant", "variable"},
                                                             {"Type", "alias"},
                                                             {"TypeAlias", "alias"},
                                                             {"Macro", "macro"},
                                                             {"Namespace", "namespace"}};
    auto it = kinds.find(label);
    return it == kinds.end() ? "" : it->second;
}

// The old graph keeps the scope in the name of a class that is defined outside of it, "A<B::C>::D".
static std::string last_part(const std::string &name) {
    int depth = 0;
    size_t cut = 0;
    for (size_t i = 0; i + 1 < name.size() && name.compare(i, 8, "operator") != 0; i++) {
        depth += (name[i] == '<') - (name[i] == '>');
        cut = depth == 0 && name[i] == ':' && name[i + 1] == ':' ? i + 2 : cut;
    }
    return name.substr(cut);
}

int graph_command(const Options &options) {
    std::string db_file = options.get("db"), list = options.get("list");
    sqlite3 *db = nullptr;
    sqlite3_stmt *query = nullptr;
    if (db_file.empty() || list.empty() ||
        sqlite3_open_v2(("file:" + db_file + "?immutable=1").c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI,
                        nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db,
                           "SELECT label, name, start_line FROM nodes WHERE project = (SELECT name FROM projects) AND "
                           "file_path = ?1 ORDER BY start_line",
                           -1, &query, nullptr) != SQLITE_OK) {
        fprintf(stderr, "usage: oracle graph --db <graph database> --list <files>\n%s\n", db ? sqlite3_errmsg(db) : "");
        return 2;
    }
    std::map<std::string, int> skipped;
    for (const std::string &path : read_lines(list)) {
        sqlite3_reset(query);
        sqlite3_bind_text(query, 1, path.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(query) == SQLITE_ROW) {
            std::string label = (const char *)sqlite3_column_text(query, 0);
            std::string kind = kind_of(label);
            if (kind.empty()) {
                skipped[label]++;
                continue;
            }
            printf("%s\t%d\t%s\t?\t%s\n", path.c_str(), sqlite3_column_int(query, 2), kind.c_str(),
                   last_part((const char *)sqlite3_column_text(query, 1)).c_str());
        }
    }
    for (const auto &[label, count] : skipped) {
        fprintf(stderr, "not a symbol: %d x %s\n", count, label.c_str());
    }
    sqlite3_finalize(query);
    sqlite3_close(db);
    return 0;
}
