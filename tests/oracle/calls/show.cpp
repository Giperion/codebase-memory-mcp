// Looking at the reference: "show" prints source lines with what was recorded there, "stats" counts.
#include "../commands.h"
#include "refs.h"
#include <algorithm>

int calls_show(const Options &options) {
    if (options.positional.empty()) {
        fprintf(stderr, "usage: oracle calls show --ref <folder> [--root <engine root>] [--from <line>] "
                        "[--to <line>] <file>\n");
        return 2;
    }
    CallFile r;
    std::string path = options.positional[0], text;
    if (!load_calls(options.get("ref"), path, r)) {
        fprintf(stderr, "no reference\n");
        return 3;
    }
    printf("%s: %s, %d errors %s\n", r.path.c_str(), r.variant.c_str(), r.errors, r.failure.c_str());
    for (auto &[line, message] : r.messages) {
        printf("  error at %d: %s\n", line, message.c_str());
    }
    read_file(options.get("root", "K:/UE6_Git") + "/" + path, text);
    Strings lines = split(text, '\n');
    int from = atoi(options.get("from", "1").c_str()), to = atoi(options.get("to", "1000000").c_str());
    for (int n = from; n <= std::min(to, (int)lines.size()); n++) {
        std::string &source = lines[(size_t)n - 1];
        printf("%5d%c %s\n", n, r.is_inactive(n) ? '-' : ' ', source.substr(0, source.find('\r')).c_str());
        for (const Function &f : r.functions) {
            if (f.line == n) {
                printf("        F %s [%d-%d] %s\n", r.symbols[(size_t)f.symbol].name.c_str(), f.first, f.last,
                       f.flags.c_str());
            }
        }
        for (auto [method, base] : r.hides) {
            if (r.symbols[(size_t)method].decl.line == n && r.symbols[(size_t)method].decl.file == r.path) {
                printf("        hides %s\n", r.symbols[(size_t)base].name.c_str());
            }
        }
        for (auto *list : {&r.calls, &r.uses}) {
            for (const Use &u : *list) {
                if (u.line == n) {
                    const Symbol *s = u.symbol < 0 ? nullptr : &r.symbols[(size_t)u.symbol];
                    printf("        %s %d %s [%s] %s -> %s %s %s:%d%s%s\n", list == &r.calls ? "CALL" : "use", u.column,
                           u.kind.c_str(), u.flags.c_str(), u.name.c_str(), s ? s->name.c_str() : "?",
                           s ? s->flags.c_str() : "", s ? s->decl.file.c_str() : "", s ? s->decl.line : 0,
                           u.via.empty() ? "" : " via ", u.via.c_str());
                }
            }
        }
    }
    return 0;
}

int calls_stats(const Options &options) {
    std::map<std::string, std::map<std::string, size_t>> counts;
    size_t files = 0, clean = 0, bad = 0, functions = 0, symbols = 0, overriding = 0;
    for (const std::string &path : read_lines(options.get("list"))) {
        CallFile r;
        files++;
        if (!load_calls(options.get("ref"), path, r) || !r.usable()) {
            bad++;
            printf("not usable: %s %d errors, %d fatal %s\n", path.c_str(), r.errors, r.fatal, r.failure.c_str());
            continue;
        }
        clean += r.errors == 0;
        functions += r.functions.size();
        symbols += r.symbols.size();
        for (const Symbol &s : r.symbols) {
            overriding += s.decl.file == r.path && !s.overrides.empty();
        }
        for (auto *list : {&r.calls, &r.uses}) {
            for (const Use &u : *list) {
                auto &row = counts[(list == &r.calls ? "call " : "use  ") + u.kind];
                row["all"]++;
                row["written"] += !u.has('i') && !u.has('m');
                row["implicit"] += u.has('i');
                row["macro body"] += u.has('m');
                row["macro argument"] += u.has('a');
                row["in lambda"] += u.has('l');
                row["in template"] += u.has('t');
                row["outside"] += u.function < 0;
                row["no symbol"] += u.symbol < 0;
            }
        }
    }
    printf("%zu files, %zu without errors, %zu not usable; %zu function bodies, %zu symbols, %zu "
           "overriding methods "
           "declared\n",
           files, clean, bad, functions, symbols, overriding);
    static const char *const columns[] = {"all",       "written",     "implicit", "macro body", "macro argument",
                                          "in lambda", "in template", "outside",  "no symbol"};
    printf("%-16s", "");
    for (const char *c : columns) {
        printf(" %14s", c);
    }
    for (auto &[kind, row] : counts) {
        printf("\n%-16s", kind.c_str());
        for (const char *c : columns) {
            printf(" %14zu", row[c]);
        }
    }
    printf("\n");
    return 0;
}
