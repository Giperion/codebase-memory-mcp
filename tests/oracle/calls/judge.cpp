#include "judge.h"
#include <algorithm>

static const char *const VERDICT_NAMES[] = {"none", "wrong", "relative", "overload", "right"};
const char *const NAMED_CALLS = "NAMED CALLS", *const DECLARED_OBJECTS = "ctor T x(...)", *const OPERATORS = "operator",
                  *const MACROS = "macro", *const QUALIFIERS = "names before ::",
                  *const IN_ARGUMENTS = "  in macro arguments", *const FIELDS_READ = "field: read",
                  *const FIELDS_WRITTEN = "field: written", *const BY_POSITION = "field: by position";

double Counts::percent(int verdict) const {
    return judged ? 100.0 * (double)targets[verdict] / (double)judged : 0;
}

void ToolFile::add(Row row) {
    by_name[normal_name(row.name)].push_back(rows.size());
    rows.push_back(std::move(row));
}

// ---- names and targets

std::string normal_name(const std::string &name) {
    std::string out = last_name(name);
    if (out.rfind("operator", 0) != 0) {
        out = out.substr(0, out.find('<'));
    }
    out.erase(std::remove(out.begin(), out.end(), ' '), out.end());
    return out;
}

static bool is_function(const Symbol &s) {
    return s.kind == "function" || s.kind == "method" || s.kind == "constructor" || s.kind == "destructor" ||
           s.kind == "conversion";
}

static bool is_type(const Symbol &s) {
    return s.kind == "class" || s.kind == "struct" || s.kind == "union" || s.kind == "enum" || s.kind == "alias";
}

bool can_be_judged(const Symbol &s) {
    return is_indexed(s.decl.file) && !s.has('M');
}

bool same_file(const Place &a, const Place &b) {
    return a.file.size() == b.file.size() && starts_with_nocase(a.file, b.file);
}

static std::string key(const Place &p) {
    return lower(p.file) + ":" + std::to_string(p.line);
}

// "class UE_STRING_CLASS": the scanner knows the class by the macro only.
static bool is_macro_name(const std::string &name) {
    return name.size() > 2 && std::none_of(name.begin(), name.end(), [](unsigned char c) { return islower(c); });
}

bool References::load(const Options &options) {
    std::string folder = options.get("ref");
    Strings list = read_lines(options.get("list"));
    if (folder.empty() || list.empty() || !load_links(options.get("links"), links_)) {
        return false;
    }
    std::vector<CallFile> all(list.size());
    std::vector<char> found(list.size());
    parallel_for(list.size(), 16, [&](size_t i) { found[i] = load_calls(folder, list[i], all[i]); });
    listed = list.size();
    for (size_t i = 0; i < all.size(); i++) {
        if (!found[i]) {
            missing++;
        } else if (!all[i].usable()) {
            unusable++;
        } else {
            clean += all[i].errors == 0;
            without_namespaces += !all[i].has_namespaces;
            without_positions += !all[i].has_positions;
            files.push_back(std::move(all[i]));
        }
    }
    for (const CallFile &r : files) {
        for (const Symbol &s : r.symbols) {
            if (!is_function(s) && s.kind != "macro" && !s.def.file.empty() && !s.usr.empty()) {
                std::vector<Place> &known = definitions_[s.usr];
                if (std::find(known.begin(), known.end(), s.def) == known.end()) {
                    known.push_back(s.def);
                }
            }
        }
    }
    for (const CallFile &r : files) {
        learn(r);
    }
    return true;
}

void References::print_summary() const {
    printf("%zu files: %zu parsed by libclang without errors, %zu with a few, %zu left out, %zu without a reference\n",
           listed, clean, files.size() - clean, unusable, missing);
}

// Who overrides whom, from all reference files.
void References::learn(const CallFile &r) {
    for (const Symbol &s : r.symbols) {
        for (int o : s.overrides) {
            const Symbol &base = r.symbols[(size_t)o];
            parents_[key(s.decl)].insert(key(base.decl));
            children_[key(base.decl)].insert(key(s.decl));
        }
        if (!s.overrides.empty() || s.has('V')) {
            for (const Place &p : places(s)) {
                methods_[key(p)] = key(s.decl);
            }
        }
    }
}

std::vector<Place> References::places(const Symbol &s) const {
    std::vector<Place> out = {s.decl};
    if (!s.def.file.empty()) {
        out.push_back(s.def);
    }
    for (const Links *more : {&links_, &definitions_}) {
        auto it = more->find(s.usr);
        if (it != more->end()) {
            out.insert(out.end(), it->second.begin(), it->second.end());
        }
    }
    return out;
}

Verdict References::target_namespace(const Symbol &s, const Row &t) {
    const NamedSymbol *there = index.locate(t.callee_file, t.callee_line, last_name(s.name));
    Place given{t.callee_file, t.callee_line, 0};
    for (const Place &p : {s.decl, s.def}) {
        if (same_file(p, given) && p.line == given.line) {
            return RIGHT;
        }
    }
    if (!there) {
        return WRONG;
    }
    // One of the names may lack what a macro opens: "absl::lts_2024::strings".
    std::string found = plain_scope(there->scope.empty() ? there->name : there->scope + "::" + there->name);
    Strings some = split(found, ':'), all = split(plain_scope(s.name), ':');
    if (some.size() > all.size()) {
        std::swap(some, all);
    }
    size_t next = 0;
    for (const std::string &part : all) {
        next += next < some.size() && some[next] == part;
    }
    return next == some.size() ? RIGHT : WRONG;
}

Verdict References::target(const CallFile &r, const Symbol &s, const Row &t, bool any_overload) {
    if (t.callee_file.empty()) {
        return NONE;
    }
    if (s.kind == "namespace") {
        return target_namespace(s, t);
    }
    std::string name = normal_name(s.name), scope = plain_scope(scope_of(s.name));
    const NamedSymbol *there = index.locate(t.callee_file, t.callee_line, last_name(s.name));
    Place given{t.callee_file, t.callee_line, 0}, named{t.callee_file, there ? there->line : 0, 0};
    std::vector<Place> good = places(s);
    if (s.primary >= 0) {
        std::vector<Place> more = places(r.symbols[(size_t)s.primary]);
        good.insert(good.end(), more.begin(), more.end());
    }
    bool right_file = false, right_scope = false;
    for (const Place &p : good) {
        if (same_file(p, given)) {
            right_file = true;
            if (p.line == given.line || p.line == named.line) {
                return RIGHT;
            }
            // The scanner may know the class by a macro ("class UE_STRING_CLASS"), or not know a namespace made by one.
            const NamedSymbol *own = there ? index.locate(p.file, p.line, there->name) : nullptr;
            right_scope |= own && own->line == p.line && own->scope == there->scope;
        }
    }
    std::string its_scope = there ? plain_scope(there->scope) : "";
    bool fits = there && (right_scope || same_scope(its_scope, scope));
    if (fits && (right_file || !is_other_one(s, good, *there))) {
        if (!is_function(s)) {
            return there->flags & CBM_SYMF_FORWARD ? OVERLOAD : RIGHT;
        }
        if (any_overload || s.has('G')) {
            return RIGHT;
        }
        std::string mine = index.parameters(s.decl.file, s.decl.line, last_name(s.name));
        return index.parameters(there->file, there->line, there->name) == mine ? RIGHT : OVERLOAD;
    }
    if (there && is_type(s) && its_scope == plain_scope(s.name) && !is_other_class(s, good, *there)) {
        return OVERLOAD; // the constructor instead of the type
    }
    if (s.kind == "constructor") { // the class instead of the constructor
        const NamedSymbol *type = index.locate(t.callee_file, t.callee_line, name);
        if (type && same_scope(plain_scope(type->scope) + "::" + name, scope) && !is_other_class(s, good, *type)) {
            return s.has('G') || any_overload ? RIGHT : OVERLOAD;
        }
    }
    return is_related(s, given, named) ? RELATIVE : WRONG;
}

// The tree has copies of some classes: a symbol of the same name in another file is the wanted one only if nothing is
// known that speaks against it.
bool References::is_other_one(const Symbol &s, const std::vector<Place> &good, const NamedSymbol &there) {
    bool defined =
        std::any_of(good.begin(), good.end(), [&](const Place &p) { return !(p == s.decl); }) || s.def == s.decl;
    if (is_type(s)) {
        // A forward declaration is no other type, and if no file shows the definition, any may be the right one.
        return defined && !(there.flags & CBM_SYMF_FORWARD) &&
               !(there.flags & CBM_SYMF_VIA_MACRO && has_macro_name(good));
    }
    if (s.kind == "variable") { // "extern" may be repeated in several files
        return defined && there.flags & CBM_SYMF_DEFINITION;
    }
    if (!is_function(s)) {
        return true;
    }
    std::string type = last_name(scope_of(s.name));
    return s.kind != "function" && !type.empty() && index.defines_type(there.file, type);
}

// `there` is a class or its constructor, and so is `s`: both have the same name, but it may be a class of another
// program.
bool References::is_other_class(const Symbol &s, const std::vector<Place> &good, const NamedSymbol &there) {
    bool here = std::any_of(good.begin(), good.end(), [&](const Place &p) { return same_file(p, {there.file, 0, 0}); });
    bool defined = s.kind == "constructor" || s.def == s.decl ||
                   std::any_of(good.begin(), good.end(), [&](const Place &p) { return !(p == s.decl); });
    return !here && defined && !(there.flags & CBM_SYMF_FORWARD) &&
           !(there.flags & CBM_SYMF_VIA_MACRO && has_macro_name(good));
}

// "class UE_STRING_CLASS" in a shared file: the name FString stands in the header that includes it.
bool References::has_macro_name(const std::vector<Place> &type) {
    for (const Place &p : type) {
        for (const NamedSymbol &s : index.symbols(p.file)) {
            if (s.line == p.line && s.kind >= CBM_SYM_CLASS && s.kind <= CBM_SYM_INTERFACE && is_macro_name(s.name)) {
                return true;
            }
        }
    }
    return false;
}

bool References::reaches(const Relation &map, const std::string &from, const std::string &to, int depth) {
    enum { MAX_DEPTH = 40 };
    auto it = map.find(from);
    if (it == map.end() || depth > MAX_DEPTH) {
        return false;
    }
    return it->second.count(to) || std::any_of(it->second.begin(), it->second.end(), [&](const std::string &next) {
               return reaches(map, next, to, depth + 1);
           });
}

bool References::is_related(const Symbol &s, const Place &given, const Place &named) const {
    for (const Place &p : {given, named}) {
        auto it = methods_.find(key(p));
        if (it != methods_.end() &&
            (reaches(parents_, key(s.decl), it->second) || reaches(children_, key(s.decl), it->second))) {
            return true;
        }
    }
    return false;
}

// ---- one file

namespace {
using Rows = std::vector<const Row *>;

class FileJudge {
  public:
    FileJudge(References &judge, const CallFile &ref, ToolFile &tool, bool pairs, Report &report)
        : judge_(judge), ref_(ref), tool_(tool), pairs_(pairs), report_(report) {
        for (Row &row : tool_.rows) {
            row.function = pairs_ ? function_of(row) : -1;
        }
    }

    void run() {
        for (const Use &u : ref_.uses) {
            if (is_written(u) && !u.by_position()) {
                written_.insert({u.line, u.column});
            }
        }
        for (const Use &u : ref_.calls) {
            judge_use(u, true);
        }
        for (const Use &u : ref_.uses) {
            judge_use(u, false);
        }
        judge_overrides();
        if (ref_.errors == 0) {
            for (const Row &row : tool_.rows) {
                judge_row(row);
            }
        }
    }

  private:
    References &judge_;
    const CallFile &ref_;
    ToolFile &tool_;
    enum { MOST_POSITIONS = 500 }; // of one file: else a single table of numbers has more of them than all other files
    size_t positions_ = 0, tool_positions_ = 0;
    bool pairs_;
    Report &report_;
    std::set<std::pair<int, int>> written_; // the argument of a macro can be read and written at one place

    static bool is_written(const Use &u) {
        return u.kind == "write" || u.kind == "rw";
    }

    int function_of(const Row &row) const {
        int best = -1, named = -1;
        for (size_t i = 0; row.caller_line > 1 && i < ref_.functions.size(); i++) { // the innermost one comes last
            const Function &f = ref_.functions[i];
            if (f.flags.find('M') == std::string::npos && row.caller_line >= f.first && row.caller_line <= f.last) {
                best = (int)i;
                if (row.caller_line <= f.line && normal_name(symbol(f.symbol)->name) == normal_name(row.caller)) {
                    named = (int)i;
                }
            }
        }
        return named >= 0 ? named : best;
    }

    const Symbol *symbol(int id) const {
        return id < 0 ? nullptr : &ref_.symbols[(size_t)id];
    }

    static bool is_call(const Row &row) {
        return row.kind == "call";
    }

    static bool fits(const std::string &tool_kind, const std::string &ref_kind) {
        if (ref_kind == "position" || tool_kind == "position") {
            return tool_kind == ref_kind;
        }
        if (tool_kind == "usage" || tool_kind == ref_kind || (ref_kind == "namespace" && tool_kind == "type")) {
            return true; // "namespace A = B;" is an alias like others
        }
        bool access = ref_kind == "read" || ref_kind == "write" || ref_kind == "rw" || ref_kind == "addr";
        return access && (tool_kind == "read" || tool_kind == "write");
    }

    static std::string kind_of(const Use &u) {
        return u.by_position() ? "position" : u.kind;
    }

    // Constructors may be called by the alias that is written there, and the place of "FFoo Name(1)" may be the type.
    static Strings names_of(const Use &u) {
        Strings out = {normal_name(u.name)};
        if (u.kind == "ctor" && !u.via.empty() && normal_name(u.via) != out[0]) {
            out.push_back(normal_name(u.via));
        }
        return out;
    }

    const std::string &line_of(const Use &u) {
        const Strings &lines = judge_.index.lines(ref_.path);
        return u.line <= (int)lines.size() ? lines[(size_t)u.line - 1] : u.name;
    }

    bool is_qualifier(const Use &u) {
        const std::string &text = line_of(u);
        size_t at = (size_t)u.column - 1 + u.name.size();
        for (int depth = 0; at < text.size() && (depth || text[at] == '<' || text[at] == ' '); at++) {
            depth += (text[at] == '<') - (text[at] == '>');
        }
        return text.compare(std::min(at, text.size()), 2, "::") == 0;
    }

    // Of a field: does the tool call a read a read?
    bool is_right_kind(const Use &u, const Row &row) {
        bool write = row.kind == "write";
        if (row.kind == u.kind || write == is_written(u)) {
            return true;
        }
        const std::string &text = line_of(u);
        size_t next = text.find_first_not_of(" \t", std::min((size_t)u.column - 1 + u.name.size(), text.size()));
        return write && (written_.count({u.line, u.column}) || (next != std::string::npos && text[next] == '['));
    }

    static bool any_column(const Use &u) {
        return u.kind == "ctor" && u.has('v');
    }

    // The answers for one call or use. `elsewhere`: the tool has it, but for another caller.
    Rows answers(const Use &u, bool call, bool &elsewhere) const {
        Rows out;
        elsewhere = false;
        bool exact_column = false;
        for (const std::string &name : names_of(u)) {
            auto it = tool_.by_name.find(name);
            for (size_t i = 0; it != tool_.by_name.end() && i < it->second.size(); i++) {
                const Row &row = tool_.rows[it->second[i]];
                if (is_call(row) != call || row.kind == "override" || (!call && !fits(row.kind, kind_of(u)))) {
                    continue;
                }
                bool here = pairs_ ? row.function == u.function : row.line == u.line;
                if (!here) {
                    elsewhere |= pairs_ && row.line == u.line;
                    continue;
                }
                bool column = !pairs_ && row.column == u.column;
                if (column && !exact_column) {
                    out.clear();
                    exact_column = true;
                }
                if (column || !exact_column) {
                    out.push_back(&row);
                }
            }
        }
        if (!exact_column && !pairs_ && !any_column(u)) { // a tool that gives columns has to give the right one
            out.erase(std::remove_if(out.begin(), out.end(), [](const Row *row) { return row->column > 0; }),
                      out.end());
        }
        return out;
    }

    Strings groups(const Use &u, bool call) {
        const Symbol *s = symbol(u.symbol);
        if (u.by_position()) {
            return {positions_++ < MOST_POSITIONS ? BY_POSITION : "~ field: by position, further down in a table"};
        }
        if (u.has('m')) {
            return {"~ inside a macro"};
        }
        if (u.kind == "ctor") {
            return {u.has('n')   ? "ctor T(...), new T"
                    : u.has('z') ? "~ ctor implicit"
                    : u.has('p') ? DECLARED_OBJECTS
                    : u.has('v') ? "~ ctor T x = ..."
                    : u.has('b') ? "~ ctor in initializer list"
                                 : "~ ctor implicit"};
        }
        if (u.has('i')) {
            return {"~ not written"};
        }
        if (!call) {
            bool variable = u.kind == "read" || u.kind == "write" || u.kind == "rw" || u.kind == "addr";
            Strings out = {!variable ? u.kind : s && s->kind == "field" ? "field" : "variable"};
            if (u.kind == "write" || u.kind == "rw") {
                out.push_back(out[0] + " written");
            }
            const NamedSymbol *own = u.has('a') ? judge_.index.locate(ref_.path, u.line, u.name) : nullptr;
            if (u.has('a') && u.kind != MACROS && !(own && own->line == u.line)) { // or the macro declares it
                out.push_back(IN_ARGUMENTS);
            }
            if ((u.kind == "type" || u.kind == "namespace") && is_qualifier(u)) {
                out.push_back(QUALIFIERS);
            }
            return out;
        }
        if (u.kind == "operator" && s && s->has('G')) {
            return {"~ operator made by the compiler"};
        }
        if (u.kind == "operator" || u.kind == "functor" || u.kind == "lambda" || u.kind == "pointer" ||
            u.kind == "conversion" || u.kind == "builtin") {
            return {u.kind};
        }
        Strings out = {u.kind, NAMED_CALLS};
        if (u.function < 0) {
            out.push_back("  outside of functions");
        }
        for (auto [flag, name] : {std::pair{'a', IN_ARGUMENTS}, {'l', "  in lambdas"}, {'t', "  in templates"}}) {
            if (u.has(flag)) {
                out.push_back(name);
            }
        }
        return out;
    }

    void judge_use(const Use &u, bool call) {
        if (u.name.empty()) {
            return;
        }
        bool elsewhere;
        Rows rows = answers(u, call, elsewhere);
        const Symbol *s = symbol(u.symbol);
        bool judged = s && can_be_judged(*s);
        Verdict best = NONE, as_field = NONE;
        const Row *chosen = rows.empty() ? nullptr : rows[0];
        for (const Row *row : rows) {
            Verdict v = judged ? judge_.target(ref_, *s, *row, u.kind == "dependent") : NONE;
            if (v > best) {
                best = v;
                chosen = row;
            }
            if (!call && v > WRONG) {
                as_field = std::max(as_field, is_right_kind(u, *row) ? v : WRONG);
            }
        }
        Strings names = groups(u, call);
        const char *shown = VERDICT_NAMES[best];
        if (names[0] == "field") {
            Counts &c = report_.uses[is_written(u) ? FIELDS_WRITTEN : FIELDS_READ];
            c.wanted++;
            c.found += !rows.empty();
            c.judged += judged;
            if (judged && !rows.empty()) {
                c.targets[best > WRONG ? as_field : best]++;
            }
            shown = best > WRONG && as_field == WRONG ? "wrong kind" : shown;
        }
        for (const std::string &name : names) {
            Counts &c = (call ? report_.calls : report_.uses)[name];
            c.wanted++;
            c.found += !rows.empty();
            c.several += rows.size() > 1;
            c.elsewhere += rows.empty() && elsewhere;
            c.judged += judged;
            if (judged && !rows.empty()) {
                c.targets[best]++;
            }
        }
        if (names[0][0] != '~') {
            describe(u, call, s, chosen,
                     rows.empty() ? (elsewhere ? "other caller" : "missing")
                     : judged     ? shown
                                  : "found");
        }
    }

    void describe(const Use &u, bool call, const Symbol *s, const Row *row, const char *verdict) {
        const Symbol *caller = u.function < 0 ? nullptr : symbol(ref_.functions[(size_t)u.function].symbol);
        report_.details += std::string(verdict) + "\t" + (call ? "call" : "use") + "\t" + u.kind + "\t" + u.flags +
                           "\t" + ref_.path + ":" + std::to_string(u.line) + ":" + std::to_string(u.column) + "\t" +
                           (caller ? caller->name : "-") + "\t" + (s ? s->name : u.name) + "\t" +
                           (s ? s->decl.file + ":" + std::to_string(s->decl.line) : "-") + "\t" +
                           (row ? row->callee_file + ":" + std::to_string(row->callee_line) : "-") + "\t" +
                           (row ? row->note : "") + "\n";
    }

    // ---- overrides

    bool is_ancestor(const Symbol &s, const Row &row, int depth = 0) {
        enum { MAX_DEPTH = 40 };
        for (int o : s.overrides) {
            const Symbol &base = ref_.symbols[(size_t)o];
            if (judge_.target(ref_, base, row, false) >= OVERLOAD ||
                (depth < MAX_DEPTH && is_ancestor(base, row, depth + 1))) {
                return true;
            }
        }
        return false;
    }

    void judge_overrides() {
        std::set<std::string> done;
        for (const Symbol &s : ref_.symbols) {
            if (s.decl.file != ref_.path || s.overrides.empty() || !can_be_judged(s) || s.has('G')) {
                continue;
            }
            if (!done.insert(s.usr).second) {
                continue;
            }
            Rows rows = override_rows(s);
            bool outside = !can_be_judged(ref_.symbols[(size_t)s.overrides[0]]);
            Verdict best = NONE;
            const Row *chosen = nullptr;
            for (const Row *row : rows) {
                Verdict v = WRONG;
                for (int o : s.overrides) {
                    v = std::max(v, judge_.target(ref_, ref_.symbols[(size_t)o], *row, false));
                }
                v = v == WRONG && is_ancestor(s, *row) ? RELATIVE : v;
                if (v > best) {
                    best = v;
                    chosen = row;
                }
            }
            std::string group = s.kind == "destructor" ? "destructor" : outside ? "base not in the sources" : "method";
            Counts &c = report_.overrides[group];
            c.wanted++;
            c.found += !rows.empty();
            c.judged += !outside;
            if (!outside && !rows.empty()) {
                c.targets[best]++;
            }
            const Symbol &base = ref_.symbols[(size_t)s.overrides[0]];
            report_.details +=
                std::string(rows.empty() ? "missing"
                            : outside    ? "found"
                                         : VERDICT_NAMES[best]) +
                "\toverride\t" + group + "\t" + s.flags + "\t" + s.decl.file + ":" + std::to_string(s.decl.line) +
                "\t" + s.name + "\t" + base.name + "\t" + base.decl.file + ":" + std::to_string(base.decl.line) + "\t" +
                (chosen ? chosen->callee_file + ":" + std::to_string(chosen->callee_line) : "-") + "\t\n";
        }
    }

  public:
    std::unordered_map<std::string, Rows> *all_overrides = nullptr; // by name

  private:
    Rows override_rows(const Symbol &s) {
        Rows out;
        auto it = all_overrides->find(normal_name(s.name));
        for (size_t i = 0; it != all_overrides->end() && i < it->second.size(); i++) {
            if (is_same_method(s, *it->second[i])) {
                out.push_back(it->second[i]);
            }
        }
        return out;
    }

    bool is_same_method(const Symbol &s, const Row &row) {
        for (const Place &p : judge_.places(s)) {
            if (same_file(p, {row.file, 0, 0})) {
                const NamedSymbol *there = judge_.index.locate(row.file, row.line, last_name(s.name));
                if (p.line == row.line || (there && p.line == there->line)) {
                    return true;
                }
            }
        }
        return false;
    }

    // ---- superfluous answers

    bool matches(const Row &row, const std::vector<Use> &list, const char *only_kind, bool any_function,
                 Verdict *target, bool *judged) const {
        bool found = false;
        std::string name = normal_name(row.name);
        for (const Use &u : list) {
            bool here = pairs_ && !any_function ? u.function == row.function : u.line == row.line;
            bool other_column = !pairs_ && row.column > 0 && row.column != u.column && !any_column(u);
            if (!here || other_column || (only_kind && u.kind != only_kind) ||
                u.by_position() != (row.kind == "position")) {
                continue;
            }
            Strings names = names_of(u);
            if (std::find(names.begin(), names.end(), name) == names.end()) {
                continue;
            }
            found = true;
            const Symbol *s = symbol(u.symbol);
            if (target && s && can_be_judged(*s)) {
                *judged = true;
                *target = std::max(*target, judge_.target(ref_, *s, row, u.kind == "dependent"));
            }
        }
        return found;
    }

    // The overriding method has to stand at its declaration in this file.
    void judge_override_row(const Row &row, Extra &e) {
        const NamedSymbol *there = judge_.index.locate(row.file, row.line, last_name(row.name));
        const Symbol *method = nullptr;
        for (const Symbol &s : ref_.symbols) {
            bool here = s.decl.file == ref_.path && (s.decl.line == row.line || (there && s.decl.line == there->line));
            if (here && s.kind == "method" && normal_name(s.name) == normal_name(row.name) &&
                (!method || !s.overrides.empty())) {
                method = &s;
            }
        }
        if (method && method->overrides.empty() && method->has('T')) {
            return; // the base class may depend on a template parameter
        }
        e.judged++;
        bool overrides = method && !method->overrides.empty();
        (overrides ? e.in_place : e.nothing)++;
        if (overrides) {
            e.judged_targets++;
            e.targets[row.callee_file.empty() ? NONE : is_ancestor(*method, row) ? RIGHT : WRONG]++;
        } else {
            report_.details += "tool: overrides nothing\toverride\t\t\t" + row.file + ":" + std::to_string(row.line) +
                               "\t" + row.caller + "\t" + row.name + "\t\t" + row.callee_file + ":" +
                               std::to_string(row.callee_line) + "\t" + row.note + "\n";
        }
    }

    // libclang would have it: not in templates, and "a != b" that becomes "!(a == b)" is a thing it does not show.
    bool is_known_operator(const Row &row) const {
        std::string name = normal_name(row.name);
        return name.rfind(OPERATORS, 0) == 0 && name != "operator!=" && !is_in_template(row);
    }

    bool is_in_define(int line) {
        const Strings &lines = judge_.index.lines(ref_.path);
        auto goes_on = [&](int n) {
            size_t last =
                n < 1 || n > (int)lines.size() ? std::string::npos : lines[(size_t)n - 1].find_last_not_of(" \t\r");
            return last != std::string::npos && lines[(size_t)n - 1][last] == '\\';
        };
        while (goes_on(line - 1)) {
            line--;
        }
        size_t first = line > (int)lines.size() ? std::string::npos : lines[(size_t)line - 1].find_first_not_of(" \t");
        return first != std::string::npos && lines[(size_t)line - 1][first] == '#';
    }

    bool is_in_template(const Row &row) const {
        return std::any_of(ref_.functions.begin(), ref_.functions.end(), [&](const Function &f) {
            return f.flags.find('T') != std::string::npos && row.line >= f.first && row.line <= f.last;
        });
    }

    void judge_row(const Row &row) {
        Extra &e = report_.extra[row.kind];
        e.rows++;
        if (ref_.is_inactive(row.line) || (pairs_ && row.function < 0 && row.line <= 1)) {
            return;
        }
        if (row.kind == "override") {
            judge_override_row(row, e);
            return;
        }
        if (row.kind == "position" && (is_in_template(row) || is_in_define(row.line) || !ref_.has_positions ||
                                       tool_positions_++ >= MOST_POSITIONS)) {
            return;
        }
        e.judged++;
        bool call = is_call(row), judged = false;
        Extra *operators = call && is_known_operator(row) ? &report_.extra[OPERATORS] : nullptr;
        if (operators) {
            operators->rows++;
            operators->judged++;
        }
        Verdict best = NONE;
        const std::vector<Use> &own = call ? ref_.calls : ref_.uses, &other = call ? ref_.uses : ref_.calls;
        const char *result;
        if (matches(row, own, nullptr, false, &best, &judged)) {
            bool macro = !call && matches(row, own, "macro", false, nullptr, nullptr);
            (macro ? e.macro : e.in_place)++;
            result = judged ? VERDICT_NAMES[best] : "unjudged";
            e.judged_targets += judged;
            e.targets[best] += judged;
        } else if (call && matches(row, ref_.uses, "macro", false, nullptr, nullptr)) {
            e.macro++;
            result = "macro";
        } else if (matches(row, other, nullptr, false, nullptr, nullptr)) {
            e.other_use++;
            result = "other use";
        } else if (pairs_ && matches(row, own, nullptr, true, nullptr, nullptr)) {
            e.other_caller++;
            result = "other caller";
        } else {
            e.nothing++;
            if (operators) {
                operators->nothing++;
            }
            result = "nothing there";
        }
        report_.details += "tool: " + std::string(result) + "\t" + row.kind + "\t\t\t" + row.file + ":" +
                           std::to_string(row.line) + "\t" + row.caller + "\t" + row.name + "\t\t" + row.callee_file +
                           ":" + std::to_string(row.callee_line) + "\t" + row.note + "\n";
    }
};
} // namespace

// ---- input and output

std::string relative_path(const std::string &root, const std::string &path) {
    std::string prefix = lower(join_path("", root)) + "/", out = path == "-" ? "" : join_path("", path);
    return lower(out).rfind(prefix, 0) == 0 ? out.substr(prefix.size()) : out;
}

void read_tool_text(const std::string &text, const std::string &root, ToolFiles &out) {
    for (std::string &line : split(text, '\n')) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        Strings f = split(line, '\t');
        if (f.size() < 7) {
            continue;
        }
        f.resize(10);
        Row row{relative_path(root, f[0]),
                atoi(f[1].c_str()),
                atoi(f[2].c_str()),
                f[3],
                relative_path(root, f[4]),
                atoi(f[5].c_str()),
                f[6],
                f[7],
                atoi(f[8].c_str()),
                f[9]};
        out[lower(row.file)].add(std::move(row));
    }
}

bool read_tool(const std::string &file, const std::string &root, ToolFiles &out) {
    std::string text;
    if (!read_file(file, text)) {
        fprintf(stderr, "cannot read %s\n", file.c_str());
        return false;
    }
    read_tool_text(text, root, out);
    return true;
}

Report judge_places(References &references, ToolFiles &tool, bool pairs) {
    Report report;
    std::unordered_map<std::string, Rows> overrides;
    for (auto &[path, file] : tool) {
        for (const Row &row : file.rows) {
            if (row.kind == "override") {
                overrides[normal_name(row.name)].push_back(&row);
            }
        }
    }
    static ToolFile nothing;
    for (const CallFile &r : references.files) {
        auto it = tool.find(lower(r.path));
        ToolFile &t = it == tool.end() ? nothing : it->second;
        report.silent += t.rows.empty();
        FileJudge one(references, r, t, pairs, report);
        one.all_overrides = &overrides;
        one.run();
    }
    return report;
}

std::string answers_of(const CallFile &r) {
    std::string out;
    auto print = [&](int line, int column, const std::string &name, const Symbol *target, const std::string &kind,
                     const std::string &note) {
        const Place *p = !target ? nullptr : target->def.file.empty() ? &target->decl : &target->def;
        out += r.path + "\t" + std::to_string(line) + "\t" + std::to_string(column) + "\t" + name + "\t" +
               (p ? p->file : "") + "\t" + std::to_string(p ? p->line : 0) + "\t" + kind + "\t\t\t" + note + "\n";
    };
    for (auto *list : {&r.calls, &r.uses}) {
        for (const Use &u : *list) {
            print(u.line, u.column, u.name, u.symbol < 0 ? nullptr : &r.symbols[(size_t)u.symbol],
                  list == &r.calls        ? "call"
                  : u.kind == "dependent" ? "usage"
                  : u.by_position()       ? "position"
                                          : u.kind,
                  u.kind + " " + u.flags);
        }
    }
    for (const Symbol &s : r.symbols) {
        for (size_t i = 0; s.decl.file == r.path && i < s.overrides.size(); i++) {
            print(s.decl.line, s.decl.column, last_name(s.name), &r.symbols[(size_t)s.overrides[i]], "override",
                  s.kind);
        }
    }
    return out;
}
