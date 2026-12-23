// Is the reference complete? Every "name(" in an active line of a function body has to be explained by a call or
// a use at the same place. What is left over is listed; it was read by eye to find what the walk through the tree
// forgets.
#include "../commands.h"
#include "refs.h"
#include <set>

static bool word(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

int calls_selfcheck(const Options &options) {
    static const std::set<std::string> keywords = {
        "if",         "for",      "while",    "switch",   "return",        "sizeof",   "alignof",       "decltype",
        "catch",      "new",      "delete",   "operator", "static_assert", "noexcept", "constexpr",     "alignas",
        "typeid",     "throw",    "and",      "or",       "not",           "co_await", "co_return",     "requires",
        "__declspec", "explicit", "asm",      "defined",  "__pragma",      "_Pragma",  "auto",          "else",
        "case",       "do",       "co_yield", "using",    "bool",          "int",      "float",         "double",
        "char",       "unsigned", "long",     "short",    "void",          "const",    "__attribute__", "alignof",
        "__alignof",  "wchar_t",  "signed"};
    std::map<std::string, size_t> left;
    std::string list;
    size_t total = 0, explained = 0;
    for (const std::string &path : read_lines(options.get("list"))) {
        CallFile r;
        std::string text;
        if (!load_calls(options.get("ref"), path, r) || r.errors || !r.failure.empty() ||
            !read_file(options.get("root", "K:/UE6_Git") + "/" + path, text)) {
            continue;
        }
        std::set<std::pair<int, int>> places;
        for (auto *uses : {&r.calls, &r.uses}) {
            for (const Use &u : *uses) {
                places.insert({u.line, u.column});
            }
        }
        for (const Function &f : r.functions) {
            places.insert({f.line, f.column});
        }
        Strings lines = split(code_only(text), '\n');
        std::set<int> body;
        for (const Function &f : r.functions) {
            for (int n = f.first; f.flags.find('M') == std::string::npos && n <= f.last; n++) {
                body.insert(n);
            }
        }
        for (int n : body) {
            if (r.is_inactive(n) || n > (int)lines.size()) {
                continue;
            }
            const std::string &s = lines[(size_t)n - 1];
            for (size_t i = 0; i < s.size(); i++) {
                if (!word(s[i]) || (i > 0 && word(s[i - 1])) || isdigit((unsigned char)s[i])) {
                    continue;
                }
                size_t end = i;
                while (end < s.size() && word(s[end])) {
                    end++;
                }
                size_t next = s.find_first_not_of(' ', end);
                std::string name = s.substr(i, end - i);
                if (next == std::string::npos || s[next] != '(' || keywords.count(name)) {
                    continue;
                }
                total++;
                if (places.count({n, (int)i + 1}) || (i > 0 && places.count({n, (int)i}))) { // ~Name
                    explained++;
                } else {
                    left[name]++;
                    list +=
                        path + ":" + std::to_string(n) + ":" + std::to_string(i + 1) + "\t" + name + "\t" + s + "\n";
                }
            }
        }
    }
    printf("%zu places \"name(\" in function bodies, %zu explained, %zu not (%.3f %%)\n", total, explained,
           total - explained, 100.0 * (double)(total - explained) / (double)std::max<size_t>(total, 1));
    write_file(options.get("out", "selfcheck.txt"), list);
    return 0;
}
