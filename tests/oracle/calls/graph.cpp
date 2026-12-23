// Prints the edges of a graph database of the old kind in the format of "oracle calls compare --pairs".
#include "../commands.h"
#include "sqlite3/sqlite3.h"
#include "yyjson/yyjson.h"
#include <algorithm>

static std::string text_of(sqlite3_stmt *q, int column) {
    const char *text = (const char *)sqlite3_column_text(q, column);
    return text ? text : "";
}

static void print_edge(sqlite3_stmt *q, const char *kind) {
    std::string properties = text_of(q, 6);
    yyjson_doc *doc = yyjson_read(properties.data(), properties.size(), 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    const char *callee = yyjson_get_str(yyjson_obj_get(root, "callee"));
    const char *strategy = yyjson_get_str(yyjson_obj_get(root, "strategy"));
    int first_line = yyjson_get_int(yyjson_obj_get(root, "line")), caller_line = sqlite3_column_int(q, 2);
    std::string note = callee ? callee : "";
    note.resize(std::min(note.size(), note.find_first_of("\r\n\t"))); // may be a whole chain of calls
    bool is_override = std::string(kind) == "override";
    printf("%s\t%d\t0\t%s\t%s\t%d\t%s\t%s\t%d\t%s %.2f %s\n", text_of(q, 0).c_str(),
           is_override ? caller_line : first_line, text_of(q, 3).c_str(), text_of(q, 4).c_str(),
           sqlite3_column_int(q, 5), kind, text_of(q, 1).c_str(), caller_line, strategy ? strategy : "-",
           yyjson_get_num(yyjson_obj_get(root, "confidence")), note.c_str());
    yyjson_doc_free(doc);
}

int calls_graph(const Options &options) {
    static const std::map<std::string, const char *> kinds = {
        {"CALLS", "call"}, {"USAGE", "usage"}, {"WRITES", "write"}, {"CALL_REFERENCE", "usage"}};
    std::string db_file = options.get("db"), list = options.get("list");
    sqlite3 *db = nullptr;
    sqlite3_stmt *edges = nullptr, *overrides = nullptr;
    const char *columns = "SELECT a.file_path, a.name, a.start_line, b.name, b.file_path, b.start_line, "
                          "e.properties, e.type "
                          "FROM edges e JOIN nodes a ON a.id = e.source_id JOIN nodes b ON b.id = e.target_id ";
    std::string by_file = "SELECT a.file_path, a.name, a.start_line, b.name, b.file_path, "
                          "b.start_line, e.properties, e.type "
                          "FROM nodes a CROSS JOIN edges e ON e.source_id = a.id CROSS JOIN nodes "
                          "b ON b.id = e.target_id "
                          "WHERE a.project = (SELECT name FROM projects) AND a.file_path = ?1";
    std::string by_type =
        std::string(columns) + "WHERE e.project = (SELECT name FROM projects) AND e.type = 'OVERRIDE'";
    if (db_file.empty() || list.empty() ||
        sqlite3_open_v2(("file:" + db_file + "?immutable=1").c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI,
                        nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db, by_file.c_str(), -1, &edges, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db, by_type.c_str(), -1, &overrides, nullptr) != SQLITE_OK) {
        fprintf(stderr, "usage: oracle calls graph --db <graph database> --list <files>\n%s\n",
                db ? sqlite3_errmsg(db) : "");
        return 2;
    }
    for (const std::string &path : read_lines(list)) {
        sqlite3_reset(edges);
        sqlite3_bind_text(edges, 1, path.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(edges) == SQLITE_ROW) {
            auto kind = kinds.find(text_of(edges, 7));
            if (kind != kinds.end()) {
                print_edge(edges, kind->second);
            }
        }
    }
    while (sqlite3_step(overrides) == SQLITE_ROW) { // all of them: a method may be recorded at its definition
        print_edge(overrides, "override");
    }
    sqlite3_finalize(edges);
    sqlite3_finalize(overrides);
    sqlite3_close(db);
    return 0;
}
