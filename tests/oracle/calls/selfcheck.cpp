// Looks for "name(" in the text, without knowing what it is.
// "selfcheck": is the reference complete? Every "name(" in an active line of a function body has to be explained by a
// call or a use at the same place. What is left over is listed; it was read by eye to find what the walk through the
// tree forgets.
// "lines": does a tool say something about every "name(" and "name<...>("? Who asks for the callers of a function and
// then searches for its name must not find a line that no part of the answer mentions. This also sees what the other
// checks cannot: calls that libclang did not resolve either, and files with errors.
#include "../commands.h"
#include "judge.h"
#include <cstring>
#include <functional>

static bool word(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

static const std::set<std::string> keywords = {"if",
                                               "for",
                                               "while",
                                               "switch",
                                               "return",
                                               "sizeof",
                                               "alignof",
                                               "decltype",
                                               "catch",
                                               "new",
                                               "delete",
                                               "operator",
                                               "static_assert",
                                               "noexcept",
                                               "constexpr",
                                               "alignas",
                                               "typeid",
                                               "throw",
                                               "and",
                                               "or",
                                               "not",
                                               "co_await",
                                               "co_return",
                                               "requires",
                                               "__declspec",
                                               "explicit",
                                               "asm",
                                               "defined",
                                               "__pragma",
                                               "_Pragma",
                                               "auto",
                                               "else",
                                               "case",
                                               "do",
                                               "co_yield",
                                               "using",
                                               "bool",
                                               "int",
                                               "float",
                                               "double",
                                               "char",
                                               "unsigned",
                                               "long",
                                               "short",
                                               "void",
                                               "const",
                                               "__attribute__",
                                               "char16_t",
                                               "__alignof",
                                               "wchar_t",
                                               "signed",
                                               "this",
                                               "char32_t",
                                               "char8_t",
                                               "consteval",
                                               "nullptr",
                                               "static_cast",
                                               "const_cast",
                                               "reinterpret_cast",
                                               "dynamic_cast"};

// Behind "<...>" at i, or i if it is no list of types and numbers.
static size_t behind_arguments(const std::string &s, size_t i) {
    size_t k = i;
    int depth = 0;
    for (; k < s.size() && (word(s[k]) || strchr("<>:,*& ", s[k])); k++) {
        depth += (s[k] == '<') - (s[k] == '>');
        if (!depth) {
            return k + 1;
        }
    }
    return i;
}

struct TextPlace {
    int line, column;
    std::string name;
};

// Calls `take` for every "name(" in the active lines of function bodies.
static void find_in_text(const CallFile &r, const Strings &lines, bool with_arguments,
                         const std::function<void(const TextPlace &)> &take) {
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
            std::string name = s.substr(i, end - i);
            size_t next = s.find_first_not_of(' ', with_arguments ? behind_arguments(s, end) : end);
            if (next != std::string::npos && s[next] == '(' && !keywords.count(name)) {
                take({n, (int)i + 1, name});
            }
        }
    }
}

int calls_selfcheck(const Options &options) {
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
        find_in_text(r, lines, false, [&](const TextPlace &p) {
            total++;
            if (places.count({p.line, p.column}) || places.count({p.line, p.column - 1})) { // ~Name
                explained++;
            } else {
                left[p.name]++;
                list += path + ":" + std::to_string(p.line) + ":" + std::to_string(p.column) + "\t" + p.name + "\t" +
                        lines[(size_t)p.line - 1] + "\n";
            }
        });
    }
    printf("%zu places \"name(\" in function bodies, %zu explained, %zu not (%.3f %%)\n", total, explained,
           total - explained, 100.0 * (double)(total - explained) / (double)std::max<size_t>(total, 1));
    write_file(options.get("out", "selfcheck.txt"), list);
    return 0;
}

int calls_lines(const Options &options) {
    std::string root = options.get("root", "K:/UE6_Git"), list;
    ToolFiles tool;
    bool ok = options.has("ref") && options.has("list") && options.has("tsv");
    for (const std::string &file : options.all("tsv")) {
        ok = ok && read_tool(file, root, tool);
    }
    if (!ok) {
        fprintf(stderr, "usage: oracle calls lines --ref <folder> --list <files> --tsv <places>... [--out <file>]\n"
                        "         [--root <engine root>]\n"
                        "  Exit code: 0 PASS, 1 FAIL, 2 wrong use.\n");
        return 2;
    }
    enum { ANSWERED, NO_FUNCTION, SILENT, DOUBTFUL, STATES };
    static const char *const words[STATES] = {
        "the tool says something", "an object of the function is called, as the reference says",
        "nothing, though the reference has a call", "nothing, and the reference neither: often a local variable"};
    size_t counts[STATES] = {}, total = 0;
    for (const std::string &path : read_lines(options.get("list"))) {
        CallFile r;
        std::string text;
        auto answers = tool.find(lower(path));
        if (!load_calls(options.get("ref"), path, r) || !r.failure.empty() || answers == tool.end() ||
            !read_file(root + "/" + path, text)) {
            continue;
        }
        std::set<std::pair<int, std::string>> said;
        for (const Row &row : answers->second.rows) {
            said.insert({row.line, normal_name(row.name)});
        }
        std::map<std::pair<int, int>, const Use *> known;
        for (auto *uses : {&r.uses, &r.calls}) {
            for (const Use &u : *uses) {
                known[{u.line, u.column}] = &u;
            }
        }
        std::set<std::pair<int, int>> own;
        for (const Function &f : r.functions) {
            own.insert({f.line, f.column});
        }
        Strings lines = split(code_only(text), '\n');
        find_in_text(r, lines, true, [&](const TextPlace &p) {
            if (own.count({p.line, p.column}) || own.count({p.line, p.column - 1})) {
                return; // here the function itself is defined
            }
            auto use = known.find({p.line, p.column});
            bool object = use != known.end() && (use->second->kind == "lambda" || use->second->kind == "functor" ||
                                                 use->second->kind == "pointer" || use->second->kind == "ctor" ||
                                                 use->second->kind == "builtin");
            int state = said.count({p.line, p.name}) ? ANSWERED
                        : object                     ? NO_FUNCTION
                        : use != known.end()         ? SILENT
                                                     : DOUBTFUL;
            total++;
            counts[state]++;
            if (state >= SILENT) {
                list += (state == SILENT ? "silent\t" : "doubtful\t") + path + ":" + std::to_string(p.line) + ":" +
                        std::to_string(p.column) + "\t" + p.name + "\t" + lines[(size_t)p.line - 1] + "\n";
            }
        });
    }
    printf("%zu places \"name(\" or \"name<...>(\" in function bodies\n", total);
    for (int i = 0; i < STATES; i++) {
        printf("%-60s %9zu  %6.3f %%\n", words[i], counts[i],
               100.0 * (double)counts[i] / (double)std::max<size_t>(total, 1));
    }
    if (options.has("out")) {
        write_file(options.get("out"), list);
    }
    bool pass = total && counts[SILENT] * 500 <= total && counts[DOUBTFUL] * 100 <= total; // 0.2 %, 1 %
    puts(pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
