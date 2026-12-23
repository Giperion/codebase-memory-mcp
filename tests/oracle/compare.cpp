// Compares a symbol list, "path<TAB>line<TAB>kind<TAB>scope<TAB>name", with the reference.
//
// Tolerated differences, and why:
//  1. function/method and field/variable are the same kind for a definition written with its scope, "int A::b = 1":
//     without the other files nobody can know whether A is a class or a namespace.
//     An interface may be called a struct: MIDL_INTERFACE("...") IFoo is one for the compiler.
//  2. Any kind is right for a name that a macro turned into a declaration: DECLARE_LOG_CATEGORY_EXTERN(LogX, ...) is
//     a variable for the compiler, and a tool may well call it something else.
//  3. Scopes: template arguments and unnamed parts do not count; parts made by a macro may be missing, be written as
//     the macro ("namespace OPENVDB_VERSION_NAME") or as the argument the name is made of (Session2 for
//     FDiagnosticsSession2Fields), and X may be missing in "typedef struct { ... } X"; a friend function defined
//     inside a class belongs to that class or to the namespace around it. A namespace whose name is a macro may be
//     there although the preprocessor switched it off.
//  4. Not judged at all, neither missing nor superfluous: code switched off by the preprocessor, forward declarations
//     of types, friend declarations, using-declarations, explicit instantiations, deduction guides, constructors
//     and namespaces declared by a macro (UE_NONCOPYABLE, UE_DECLARE_ERROR), names that are not spelled in the file,
//     macro arguments that are a part of such a name or of its scope (STAT_X in FStat_STAT_X), test cases, namespaces
//     named by a macro, the unnamed type of "typedef struct { ... } X" reported as X, "struct X" among the arguments
//     of a delegate macro, and what clang makes of a macro it does not know (error "a type specifier is required").
//  5. Superfluous symbols are counted only in files that clang parses without any error.
//  6. A name that stands at one place in the source is wanted once, however many instantiations clangd lists there.
#include "commands.h"
#include "reference.h"
#include <algorithm>
#include <cstdlib>
#include <map>
#include <tuple>
#include <unordered_map>

static const char *const USAGE =
    "usage: oracle compare --ref <folder> --list <files> --tsv <symbol list> [--root <engine root>]\n"
    "                      [--missing <file>] [--extra <file>] [--mismatch <file>]\n"
    "                      [--min-recall <percent>] [--min-precision <percent>] [--min-scope <percent>]\n"
    "                      [--coarse] [--line-slack <n>] [--any-line]\n"
    "  --coarse: for tools that do not tell struct from class, method from function or field from variable.\n"
    "  --line-slack, --any-line: for tools that report the first line of a declaration instead of the line of the "
    "name.\n"
    "  Exit code: 0 good, 1 below a minimum, 2 wrong use, 3 no reference for some of the files.\n";

namespace {
struct ToolSymbol {
    int line;
    std::string kind, scope, name; // name as given
    bool used = false;
};

struct ToolFile {
    std::vector<ToolSymbol> symbols;
    std::unordered_multimap<std::string, size_t> by_name;
};

struct Counts {
    int reference = 0, found = 0, wrong_kind = 0, wrong_scope = 0; // wrong_* are among the found ones
    int reported = 0, judged = 0, extra = 0;
};

struct Report {
    std::map<std::string, Counts> kinds;
    Counts by_macro; // the part of them that a macro invocation declares
    std::string missing, extra, mismatch;
    int files = 0, clean = 0, unreliable = 0, no_reference = 0, silent = 0;
};

struct Settings {
    bool coarse, any_line;
    int slack;
};
} // namespace

static bool word(char c) {
    return isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80;
}

static std::string without_template_arguments(const std::string &s) {
    std::string out;
    int depth = 0;
    for (char c : s) {
        depth += c == '<';
        if (depth == 0) {
            out += c;
        }
        depth -= c == '>' && depth > 0;
    }
    return out;
}

static std::string normal_name(const std::string &name) {
    std::string out;
    for (size_t i = 0; i < name.size(); i++) {
        bool needed = i > 0 && i + 1 < name.size() && word(name[i - 1]) && word(name[i + 1]);
        if (name[i] != ' ' || needed) {
            out += name[i];
        }
    }
    bool is_operator = out.rfind("operator", 0) == 0 && (out.size() == 8 || !word(out[8]));
    return is_operator ? out : without_template_arguments(out);
}

static Strings scope_parts(const std::string &scope) {
    Strings out;
    for (std::string part : split(without_template_arguments(scope), ':')) {
        while (!part.empty() && part[0] == ' ') {
            part.erase(0, 1);
        }
        if (!part.empty() && part[0] != '(' && part[0] != '<' && !contains_nocase(part, "anonymous")) {
            out.push_back(part);
        }
    }
    return out;
}

static bool is_macro_name(const std::string &name) {
    return name.size() > 2 && std::none_of(name.begin(), name.end(), [](unsigned char c) { return islower(c); });
}

// "?X|Y" in the reference: may be missing, may be called X or Y, or by a macro or a macro argument that makes X.
static bool names_optional_part(const Strings &names, const std::string &part) {
    enum { SHORTEST = 3 };
    return std::count(names.begin(), names.end(), part) || is_macro_name(part) ||
           (part.size() >= SHORTEST && names[0].find(part) != std::string::npos);
}

static bool scopes_match(const Strings &ref, size_t r, const Strings &tool, size_t t) {
    if (r == ref.size()) {
        return t == tool.size();
    }
    bool optional = ref[r][0] == '?';
    if (optional && scopes_match(ref, r + 1, tool, t)) {
        return true;
    }
    Strings names = split(ref[r].substr(optional), '|');
    return t < tool.size() && (optional ? names_optional_part(names, tool[t]) : names[0] == tool[t]) &&
           scopes_match(ref, r + 1, tool, t + 1);
}

static bool same_scope(const RefSymbol &ref, const std::string &tool) {
    if (tool == "?") { // the tool does not tell
        return true;
    }
    Strings have = scope_parts(tool), want = scope_parts(ref.scope);
    if (scopes_match(want, 0, have, 0)) {
        return true;
    }
    while ((ref.flags & SYM_IN_CLASS_FRIEND) && !want.empty()) { // the classes may be nested
        want.pop_back();
        if (scopes_match(want, 0, have, 0)) {
            return true;
        }
    }
    return false;
}

static std::string coarse_kind(const std::string &kind) {
    static const std::map<std::string, std::string> groups = {
        {"struct", "class"},   {"union", "class"},          {"interface", "class"},   {"method", "function"},
        {"field", "variable"}, {"enum_member", "variable"}, {"property", "variable"}, {"delegate", "alias"}};
    auto it = groups.find(kind);
    return it == groups.end() ? kind : it->second;
}

static bool same_kind(const RefSymbol &ref, const std::string &tool, bool coarse) {
    if (ref.kind == tool || !ref.macro.empty() || (ref.kind == "struct" && tool == "interface")) {
        return true;
    }
    if (coarse || (ref.flags & (SYM_QUALIFIED | SYM_IN_CLASS_FRIEND))) {
        std::string a = coarse_kind(ref.kind), b = coarse_kind(tool);
        return a == b && (coarse || a == "function" || a == "variable");
    }
    return false;
}

static bool required(const RefSymbol &s) {
    return (s.flags & SYM_SPELLED) && !(s.flags & (SYM_FORWARD | SYM_OPTIONAL));
}

// DECLARE_DELEGATE_OneParam(FOnX, struct FY&): clang declares FY here, but it is not the delegate.
static bool is_mentioned_type(const RefSymbol &s, const Strings &source) {
    if (s.kind != "delegate" || s.line < 1 || (size_t)s.line > source.size() || s.column < 1) {
        return false;
    }
    std::string before = source[(size_t)s.line - 1].substr(0, (size_t)s.column - 1);
    while (!before.empty() && isspace((unsigned char)before.back())) {
        before.pop_back();
    }
    for (std::string key : {"struct", "class", "enum"}) {
        size_t at = before.size() - key.size();
        if (before.size() > key.size() && before.compare(at, key.size(), key) == 0 && !word(before[at - 1])) {
            return true;
        }
    }
    return false;
}

// A type and its constructor at one place: BEGIN_GLOBAL_SHADER_PARAMETER_STRUCT(FX, ) declares both. FX is what counts.
static void prefer_types_to_constructors(Reference &ref) {
    std::map<std::tuple<int, int, std::string>, RefSymbol *> types;
    for (RefSymbol &s : ref.symbols) {
        auto place = std::make_tuple(s.line, s.column, s.name);
        if (s.kind == "class" || s.kind == "struct") {
            types[place] = &s; // the last one is the definition
        } else if (s.kind == "method" && types.count(place)) {
            s.flags |= SYM_OPTIONAL;
            types[place]->flags &= ~(unsigned)SYM_FORWARD;
            types[place]->macro = "?";
        }
    }
}

// "UNKNOWN_MACRO Type f();" is an error, and clang goes on with a variable called Type.
static bool is_misread(const RefSymbol &s, const Reference &ref) {
    return (s.kind == "variable" || s.kind == "field") &&
           std::any_of(ref.messages.begin(), ref.messages.end(), [&](const auto &m) {
               return m.first == s.line && (contains_nocase(m.second, "a type specifier is required") ||
                                            contains_nocase(m.second, "expected ';' after top level declarator") ||
                                            contains_nocase(m.second, "variable has incomplete type") ||
                                            contains_nocase(m.second, "expected ';' at end of declaration list"));
           });
}

// Corrects what clangd lists but nobody has written there.
static void clean_up(Reference &ref, const std::string &root) {
    prefer_types_to_constructors(ref);
    std::map<std::tuple<int, int, std::string>, RefSymbol *> places;
    Strings source;
    for (RefSymbol &s : ref.symbols) {
        if (!required(s)) {
            continue;
        }
        if (s.kind == "delegate" && source.empty()) {
            std::string text;
            read_file(root + "/" + ref.path, text);
            source = split(text, '\n');
        }
        auto [first, is_new] = places.insert({{s.line, s.column, normal_name(s.name)}, &s});
        bool again = s.column > 0 && !is_new;
        Strings scope = scope_parts(s.scope);
        bool made_constructor = !s.macro.empty() && s.kind == "method" && (scope.empty() || scope.back() == s.name);
        if (again && scope_parts(s.scope).size() > scope_parts(first->second->scope).size()) {
            first->second->scope = s.scope; // instantiations are listed without their namespace
        }
        if (again || made_constructor || is_misread(s, ref) || is_mentioned_type(s, source)) {
            s.flags |= SYM_OPTIONAL;
        }
    }
}

// Best unused symbol of the same name: right kind and scope first, then the nearest line.
static ToolSymbol *match(ToolFile &tool, const RefSymbol &ref, const Settings &settings) {
    ToolSymbol *best = nullptr;
    int best_cost = 1 << 30;
    for (auto [it, end] = tool.by_name.equal_range(normal_name(ref.name)); it != end; ++it) {
        ToolSymbol &s = tool.symbols[it->second];
        int distance = abs(s.line - ref.line);
        if (s.used || (distance > settings.slack && !settings.any_line)) {
            continue;
        }
        int cost = std::min(distance, 100000) * 8 + !same_kind(ref, s.kind, settings.coarse) * 4 +
                   !same_scope(ref, s.scope) * 2 + (s.kind != ref.kind);
        if (cost < best_cost) {
            best_cost = cost;
            best = &s;
        }
    }
    return best;
}

static std::string describe(const std::string &path, const RefSymbol &s) {
    return path + ":" + std::to_string(s.line) + "\t" + s.kind + "\t" + s.scope + "\t" + s.name +
           (s.macro.empty() ? "" : "\tvia " + s.macro);
}

static void add(Counts &sum, const Counts &c) {
    sum.reference += c.reference;
    sum.found += c.found;
    sum.wrong_kind += c.wrong_kind;
    sum.wrong_scope += c.wrong_scope;
    sum.reported += c.reported;
    sum.judged += c.judged;
    sum.extra += c.extra;
}

static void count(Report &report, const RefSymbol &s, const Counts &c) {
    add(report.kinds[s.kind], c);
    if (!s.macro.empty()) {
        add(report.by_macro, c);
    }
}

// #ifdef PARENT <line end> namespace PARENT { <line end> #endif: the compiler did not open it, a tool may think so.
static void drop_inactive_namespaces(const Reference &ref, ToolFile &tool) {
    Strings names;
    for (const ToolSymbol &t : tool.symbols) {
        if (t.kind == "namespace" && ref.is_inactive(t.line) && is_macro_name(t.name)) {
            names.push_back(t.name);
        }
    }
    for (ToolSymbol &t : tool.symbols) {
        for (const std::string &name : names) {
            if (t.scope.rfind(name, 0) == 0 && (t.scope.size() == name.size() || t.scope[name.size()] == ':')) {
                t.scope.erase(0, std::min(t.scope.size(), name.size() + 2));
            }
        }
    }
}

static void judge_reference(const Reference &ref, ToolFile &tool, const Settings &settings, Report &report) {
    for (const RefSymbol &s : ref.symbols) {
        if (!required(s)) {
            continue;
        }
        Counts c;
        c.reference = 1;
        ToolSymbol *t = match(tool, s, settings);
        if (!t) {
            count(report, s, c);
            report.missing += describe(ref.path, s) + "\n";
            continue;
        }
        t->used = true;
        bool kind = same_kind(s, t->kind, settings.coarse), scope = same_scope(s, t->scope);
        c.found = 1;
        c.wrong_kind = !kind;
        c.wrong_scope = !scope;
        count(report, s, c);
        if (!kind || !scope) {
            report.mismatch += describe(ref.path, s) + "\ttool: " + t->kind + " " + t->scope + "\n";
        }
    }
}

// Inside of a class in the body of a function: clangd does not list those.
static bool is_in_function(const Reference &ref, const ToolSymbol &t) {
    std::string scope = "::" + normal_name(t.scope) + "::";
    return std::any_of(ref.symbols.begin(), ref.symbols.end(), [&](const RefSymbol &s) {
        return (s.kind == "function" || s.kind == "method") && s.line <= t.line && t.line <= s.end_line &&
               scope.find("::" + normal_name(s.name) + "::") != std::string::npos;
    });
}

static bool tolerated(const Reference &ref, const ToolSymbol &t, const Settings &settings) {
    auto is_friend = [&](int line) { return std::count(ref.friends.begin(), ref.friends.end(), line) > 0; };
    if (ref.is_inactive(t.line) || is_in_function(ref, t) || t.kind == "test" || is_friend(t.line) ||
        is_friend(t.line - 1)) {
        return true; // the name of a friend may stand on the line after the keyword
    }
    std::string name = normal_name(t.name);
    bool type = t.kind == "struct" || t.kind == "union" || t.kind == "enum" || t.kind == "class";
    for (const RefSymbol &s : ref.symbols) {
        if (type && s.scope == "?" + name && s.line >= t.line && s.kind != "alias") {
            return true; // a member of "typedef struct { ... } X"
        }
        if (t.kind == "namespace" && s.kind == "namespace" && !(s.flags & SYM_SPELLED) && is_macro_name(name)) {
            return true;
        }
        if (s.line == t.line && !s.macro.empty() && !(s.flags & SYM_SPELLED) &&
            (s.name.find(name) != std::string::npos || s.scope.find(name) != std::string::npos)) {
            return true;
        }
        if (abs(s.line - t.line) <= settings.slack + (s.end_line - s.line) * !s.pasted_from.empty() &&
            ((!required(s) && normal_name(s.name) == name) || (!s.pasted_from.empty() && s.pasted_from == t.name))) {
            return true;
        }
    }
    return false;
}

static void judge_tool(const Reference &ref, const ToolFile &tool, const Settings &settings, Report &report) {
    for (const ToolSymbol &t : tool.symbols) {
        Counts &c = report.kinds[t.kind];
        c.reported++;
        if (ref.trust() != Trust::CLEAN || (!t.used && tolerated(ref, t, settings))) {
            continue;
        }
        c.judged++;
        if (!t.used) {
            c.extra++;
            report.extra +=
                ref.path + ":" + std::to_string(t.line) + "\t" + t.kind + "\t" + t.scope + "\t" + t.name + "\n";
        }
    }
}

static std::unordered_map<std::string, ToolFile> read_tool(const std::string &file, const std::string &root, bool &ok) {
    std::unordered_map<std::string, ToolFile> out;
    std::string text, prefix = lower(join_path("", root)) + "/";
    ok = read_file(file, text);
    for (const std::string &line : split(text, '\n')) {
        Strings f = split(line, '\t');
        if (f.size() < 5) {
            continue;
        }
        while (!f[4].empty() && f[4].back() == '\r') {
            f[4].pop_back();
        }
        std::string path = lower(join_path("", f[0]));
        ToolFile &t = out[path.rfind(prefix, 0) == 0 ? path.substr(prefix.size()) : path];
        t.by_name.emplace(normal_name(f[4]), t.symbols.size());
        t.symbols.push_back({atoi(f[1].c_str()), f[2], f[3], f[4]});
    }
    return out;
}

static double percent(int part, int whole) {
    return whole ? 100.0 * part / whole : 100.0;
}

static void print_row(const char *name, const Counts &c) {
    printf("%-12s %8d %8d %7.2f%% %7.2f%% %7.2f%% |%8d %8d %7d %7.2f%%\n", name, c.reference, c.found,
           percent(c.found - c.wrong_kind, c.reference), percent(c.found, c.reference),
           percent(c.found - c.wrong_scope, c.found), c.reported, c.judged, c.extra,
           percent(c.judged - c.extra, c.judged));
}

static Counts print_report(const Report &report) {
    printf("%d files: %d parsed by clang without errors, %d with some, %d unreliable and left out, %d without a "
           "reference; the tool is silent on %d\n\n",
           report.files, report.clean, report.files - report.clean - report.unreliable - report.no_reference,
           report.unreliable, report.no_reference, report.silent);
    printf("%-12s %8s %8s %8s %8s %8s |%8s %8s %7s %8s\n", "kind", "wanted", "found", "recall", "any kind", "scope ok",
           "reported", "judged", "extra", "precision");
    Counts total;
    for (const auto &[kind, c] : report.kinds) {
        print_row(kind.c_str(), c);
        add(total, c);
    }
    print_row("all", total);
    const Counts &m = report.by_macro;
    printf("%-12s %8d %8d %7.2f%%\n", "via macro", m.reference, m.found, percent(m.found - m.wrong_kind, m.reference));
    return total;
}

static bool below(const Options &options, const char *name, double value) {
    bool fails = options.has(name) && value < atof(options.get(name).c_str());
    if (fails) {
        printf("FAILED: %s %s, got %.3f\n", name, options.get(name).c_str(), value);
    }
    return fails;
}

int compare_command(const Options &options) {
    std::string folder = options.get("ref");
    bool ok = false;
    auto tool = read_tool(options.get("tsv"), options.get("root", "K:/UE6_Git"), ok);
    if (folder.empty() || !options.has("list") || !ok) {
        fputs(USAGE, stderr);
        return 2;
    }
    Settings settings{options.has("coarse"), options.has("any-line"), atoi(options.get("line-slack", "0").c_str())};
    Report report;
    for (const std::string &path : read_lines(options.get("list"))) {
        Reference ref;
        report.files++;
        if (!load_reference(folder, path, ref)) {
            report.no_reference++;
            continue;
        }
        if (ref.trust() == Trust::UNRELIABLE) {
            report.unreliable++;
            continue;
        }
        clean_up(ref, options.get("root", "K:/UE6_Git"));
        report.clean += ref.trust() == Trust::CLEAN;
        ToolFile &t = tool[lower(path)];
        report.silent += t.symbols.empty();
        drop_inactive_namespaces(ref, t);
        judge_reference(ref, t, settings, report);
        judge_tool(ref, t, settings, report);
    }
    Counts total = print_report(report);
    for (auto [name, text] :
         {std::pair{"missing", &report.missing}, {"extra", &report.extra}, {"mismatch", &report.mismatch}}) {
        if (options.has(name)) {
            write_file(options.get(name), *text);
        }
    }
    bool fails = below(options, "min-recall", percent(total.found - total.wrong_kind, total.reference));
    fails |= below(options, "min-precision", percent(total.judged - total.extra, total.judged));
    fails |= below(options, "min-scope", percent(total.found - total.wrong_scope, total.found));
    return fails ? 1 : report.no_reference ? 3 : 0;
}
