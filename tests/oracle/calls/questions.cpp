#include "questions.h"
#include "../commands.h"
#include <algorithm>

const char *const QuestionBook::KINDS[3] = {"callers", "overrides", "uses"};
const char *const QuestionBook::THROUGH_BASE = "callers through a base class";

static double share(size_t part, size_t whole) {
    return whole ? 100.0 * (double)part / (double)whole : 0;
}

double Score::found_percent() const {
    return share(found, wanted);
}

double Score::right_percent() const {
    return share(right, given);
}

// ---- files

bool read_questions(const std::string &file, Strings &out) {
    out = read_lines(file);
    for (const std::string &q : out) {
        std::string kind = q.substr(0, q.find('\t'));
        if (kind == q || std::count(std::begin(QuestionBook::KINDS), std::end(QuestionBook::KINDS), kind) == 0) {
            fprintf(stderr, "%s: not a question: %s\n", file.c_str(), q.c_str());
            return false;
        }
    }
    if (out.empty()) {
        fprintf(stderr, "no questions in %s\n", file.c_str());
    }
    return !out.empty();
}

bool read_answers_text(const std::string &text, const std::string &name, const std::string &root, Answers &out) {
    static const std::set<std::string> states = {"ok", "incomplete", "unknown"},
                                       relations = {"exact", "virtual", "undecided"};
    Answer *current = nullptr;
    int number = 0;
    for (std::string &line : split(text, '\n')) {
        number++;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        Strings f = split(line, '\t');
        if (f[0] == "Q" && f.size() == 4 && states.count(f[3])) {
            auto [it, fresh] = out.try_emplace(f[1] + "\t" + f[2]);
            current = &it->second;
            current->state = f[3];
            if (!fresh) {
                fprintf(stderr, "%s:%d: answered twice: %s\n", name.c_str(), number, line.c_str());
                return false;
            }
        } else if (current && f[0] == "P" && f.size() == 4 && relations.count(f[1]) && atoi(f[3].c_str()) > 0) {
            current->places.push_back({f[1], relative_path(root, f[2]), atoi(f[3].c_str())});
        } else if (!line.empty()) {
            fprintf(stderr, "%s:%d: not an answer: %s\n", name.c_str(), number, line.c_str());
            return false;
        }
    }
    return true;
}

bool read_answers(const std::string &file, const std::string &root, Answers &out) {
    std::string text;
    if (!read_file(file, text)) {
        fprintf(stderr, "cannot read %s\n", file.c_str());
        return false;
    }
    return read_answers_text(text, file, root, out);
}

size_t different_answers(const Answers &a, const Answers &b) {
    auto sorted = [](const Answer &answer) {
        std::vector<Answer::Place> places = answer.places;
        std::sort(places.begin(), places.end());
        return places;
    };
    size_t out = 0, common = 0;
    for (const auto &[question, answer] : a) {
        auto other = b.find(question);
        common += other != b.end();
        out += other == b.end() || other->second.state != answer.state || !(sorted(other->second) == sorted(answer));
    }
    return out + b.size() - common;
}

// ---- what the reference knows

static bool is_word_at(const std::string &s, size_t i, const std::string &word) {
    auto letter = [&](size_t at) { return at < s.size() && (isalnum((unsigned char)s[at]) || s[at] == '_'); };
    return s.compare(i, word.size(), word) == 0 && !letter(i + word.size()) && (i == 0 || !letter(i - 1));
}

static uint64_t place_id(uint32_t file, int line) {
    return (uint64_t)file << 32 | (uint32_t)line;
}

static std::string place_key(const std::string &file, int line) {
    return lower(file) + ":" + std::to_string(line);
}

// "absl::Cord" for "absl::lts_2024::Cord".
static bool lacks_only_namespaces(const std::string &shorter, const std::string &longer) {
    Strings parts = split(shorter, ':'), all = split(longer, ':');
    size_t next = 0;
    for (const std::string &part : all) {
        next += next < parts.size() && parts[next] == part;
    }
    return shorter.empty() || next == parts.size();
}

static bool can_be_asked(const std::string &name) {
    return std::all_of(name.begin(), name.end(),
                       [](unsigned char c) { return isalnum(c) || c == '_' || c == ':' || c >= 0x80; }) &&
           last_name(name).rfind("operator", 0) != 0;
}

static bool is_field_access(const Use &u) {
    return u.kind == "read" || u.kind == "write" || u.kind == "rw" || u.kind == "addr";
}

static bool is_named_call(const Use &u) {
    static const std::set<std::string> kinds = {"free", "static", "method", "virtual", "delegate", "dependent"};
    return kinds.count(u.kind) != 0;
}

static bool is_written(const Use &u) {
    return !u.has('i') && !u.has('m');
}

// The name as one can read it in the source: without unnamed namespaces and those that a macro opens.
const std::string &QuestionBook::asked_name(const Symbol &s) {
    auto [it, fresh] = names_.try_emplace(s.name + "\t" + place_key(s.decl.file, s.decl.line));
    if (fresh) {
        std::string last = last_name(s.name), scope = plain_scope(scope_of(s.name));
        const NamedSymbol *own = references_.index.locate(s.decl.file, s.decl.line, last);
        if (own && own->line == s.decl.line && lacks_only_namespaces(plain_scope(own->scope), scope) &&
            (s.kind == "function" || last_name(plain_scope(own->scope)) == last_name(scope))) {
            scope = plain_scope(own->scope);
        }
        it->second = scope.empty() ? last : scope + "::" + last;
    }
    return it->second;
}

QuestionBook::QuestionBook(References &references) : references_(references) {
    for (const char *kind : KINDS) {
        wanted_[kind];
    }
    for (uint32_t i = 0; i < references.files.size(); i++) {
        if (references.files[i].errors == 0) {
            files_[lower(references.files[i].path)] = i;
            collect_uses(i);
            collect_overrides(i);
        }
    }
    for (const auto &[name, places] : wanted_["overrides"]) {
        hidden_.erase(name);
    }
}

// "MACRO(FText, Text)" declares Text_Lambda and _Text, too: they belong to Text. Empty if it is no such name.
std::string QuestionBook::made_from(const Symbol &s) {
    const Strings &lines = references_.index.lines(s.decl.file);
    if (!s.has('M') || !is_indexed(s.decl.file) || s.decl.line < 1 || s.decl.line > (int)lines.size()) {
        return "";
    }
    const std::string &text = lines[(size_t)s.decl.line - 1];
    std::string name = last_name(s.name), best;
    for (size_t i = text.find('('), end = 0; i < text.size(); i = std::max(end, i + 1)) {
        for (end = i; end < text.size() && (isalnum((unsigned char)text[end]) || text[end] == '_'); end++) {}
        std::string word = text.substr(i, end - i);
        const NamedSymbol *there = word.size() > best.size() && word != name && name.find(word) != std::string::npos
                                       ? references_.index.locate(s.decl.file, s.decl.line, word)
                                       : nullptr;
        best = there && there->line == s.decl.line ? word : best;
    }
    std::string scope = plain_scope(scope_of(s.name));
    return best.empty() ? "" : scope.empty() ? best : scope + "::" + best;
}

void QuestionBook::collect_uses(uint32_t file) {
    const CallFile &r = references_.files[file];
    auto collect = [&](const std::vector<Use> &list, bool calls, Wanted &wanted) {
        for (const Use &u : list) {
            const Symbol *s = u.symbol < 0 ? nullptr : &r.symbols[(size_t)u.symbol];
            if (s && is_written(u) && can_be_judged(*s) &&
                (calls ? is_named_call(u) : is_field_access(u) && s->kind == "field")) {
                wanted[asked_name(*s)].insert(place_id(file, u.line));
            }
            std::string member = s && calls && is_written(u) && is_named_call(u) ? made_from(*s) : "";
            if (!member.empty()) {
                wanted[member].insert(place_id(file, u.line));
            }
        }
    };
    collect(r.calls, true, wanted_["callers"]);
    collect(r.uses, false, wanted_["uses"]);
}

// The names of all methods it overrides. `uncertain`: one of them is in a template, whose base may be anything.
void QuestionBook::ancestors(const CallFile &r, const Symbol &s, Strings &names, bool &uncertain) {
    uncertain |= s.has('T');
    for (int o : s.overrides) {
        const Symbol &base = r.symbols[(size_t)o];
        std::string name = asked_name(base);
        if (std::find(names.begin(), names.end(), name) == names.end()) {
            names.push_back(name);
            ancestors(r, base, names, uncertain);
        }
    }
}

void QuestionBook::collect_overrides(uint32_t file) {
    const CallFile &r = references_.files[file];
    for (auto [method, base] : r.hides) {
        const Symbol &s = r.symbols[(size_t)method], &hidden = r.symbols[(size_t)base];
        if (s.decl.file == r.path && !s.has('T') && can_be_judged(s) && can_be_judged(hidden)) {
            hidden_[asked_name(hidden)].insert(place_id(file, s.decl.line));
        }
    }
    Wanted &overrides = wanted_["overrides"];
    for (const Symbol &s : r.symbols) {
        if (s.kind != "method" || s.decl.file != r.path || !can_be_judged(s) || s.has('G')) {
            continue;
        }
        for (const Place &p : references_.places(s)) {
            methods_[place_key(p.file, p.line)].push_back({file, &s});
        }
        Strings names;
        bool uncertain = false;
        ancestors(r, s, names, uncertain);
        for (const std::string &name : names) {
            overrides[name].insert(place_id(file, s.decl.line));
        }
    }
}

// Calls of base methods of the asked ones that are dispatched at run time.
QuestionBook::Wanted QuestionBook::wanted_through_base(const Strings &questions) {
    static const std::string kind = "callers\t";
    std::set<std::string> asked;
    for (const std::string &q : questions) {
        if (q.rfind(kind, 0) == 0) {
            asked.insert(q.substr(kind.size()));
        }
    }
    std::unordered_map<std::string, std::set<std::string>> below; // base method -> asked ones that override it
    for (const CallFile &r : references_.files) {
        for (const Symbol &s : r.symbols) {
            if (!s.overrides.empty() && asked.count(asked_name(s))) {
                Strings names;
                bool uncertain = false;
                ancestors(r, s, names, uncertain);
                for (const std::string &name : names) {
                    below[name].insert(asked_name(s));
                }
            }
        }
    }
    Wanted out;
    for (const auto &[path, file] : files_) {
        const CallFile &r = references_.files[file];
        for (const Use &u : r.calls) {
            if (u.kind != "virtual" || u.symbol < 0 || !is_written(u)) {
                continue;
            }
            auto it = below.find(asked_name(r.symbols[(size_t)u.symbol]));
            if (it != below.end()) {
                for (const std::string &name : it->second) {
                    out[name].insert(place_id(file, u.line));
                }
            }
        }
    }
    return out;
}

void QuestionBook::choose_from(const Wanted &names, size_t count, size_t top, uint64_t seed,
                               std::set<std::string> &chosen) const {
    std::vector<std::pair<size_t, std::string>> by_size;
    Strings some;
    for (const auto &[name, places] : names) {
        if (can_be_asked(name)) {
            by_size.push_back({places.size(), name});
            some.push_back(name);
        }
    }
    printf("%zu", some.size());
    std::sort(by_size.rbegin(), by_size.rend());
    by_size.resize(std::min(by_size.size(), top));
    keep_random(some, count, seed);
    chosen.insert(some.begin(), some.end());
    for (auto &[size, name] : by_size) {
        chosen.insert(name);
    }
}

Strings QuestionBook::choose(const std::string &kind, size_t count, size_t top, uint64_t seed) const {
    const Wanted &wanted = wanted_.at(kind);
    std::set<std::string> chosen;
    printf("%s: ", kind.c_str());
    choose_from(wanted, count, top, seed, chosen);
    printf(" names in the list");
    if (kind == "overrides") {
        printf(", ");
        choose_from(hidden_, count, 0, seed, chosen);
        printf(" that nothing overrides");
    }
    Strings out;
    size_t places = 0;
    for (const std::string &name : chosen) {
        out.push_back(kind + "\t" + name);
        auto it = wanted.find(name);
        places += it == wanted.end() ? 0 : it->second.size();
    }
    printf("; %zu questions with %zu places\n", out.size(), places);
    return out;
}

std::string QuestionBook::place_text(uint64_t place) const {
    return references_.files[place >> 32].path + ":" + std::to_string((uint32_t)place);
}

std::string QuestionBook::answers(const Strings &questions) {
    std::string out;
    Wanted through_base = wanted_through_base(questions);
    for (const std::string &q : questions) {
        size_t tab = q.find('\t');
        std::string kind = q.substr(0, tab), name = q.substr(tab + 1);
        auto add = [&](const Wanted &wanted, const char *relation) {
            auto it = wanted.find(name);
            for (uint64_t place : it == wanted.end() ? Set() : it->second) {
                out += std::string("P\t") + relation + "\t" + references_.files[place >> 32].path + "\t" +
                       std::to_string((uint32_t)place) + "\n";
            }
        };
        out += "Q\t" + q + "\tok\n";
        add(wanted_.at(kind), "exact");
        if (kind == "callers") {
            add(through_base, "virtual");
        }
    }
    return out;
}

// ---- judging

const Strings &QuestionBook::code_lines(uint32_t file) {
    auto [it, fresh] = code_.try_emplace(file);
    if (fresh) {
        std::string text;
        read_file(references_.root + "/" + references_.files[file].path, text);
        it->second = split(code_only(std::move(text)), '\n');
    }
    return it->second;
}

bool QuestionBook::in_directive(uint32_t file, int line) {
    auto [it, fresh] = directives_.try_emplace(file);
    std::vector<bool> &out = it->second;
    if (fresh) {
        bool goes_on = false;
        for (const std::string &s : references_.index.lines(references_.files[file].path)) {
            size_t first = s.find_first_not_of(" \t"), last = s.find_last_not_of(" \t\r");
            goes_on = goes_on || (first != std::string::npos && s[first] == '#');
            out.push_back(goes_on);
            goes_on = goes_on && last != std::string::npos && s[last] == '\\';
        }
    }
    return line >= 1 && line <= (int)out.size() && out[(size_t)line - 1];
}

// The name stands in the arguments of a macro that starts at `use`. Not those of UPROPERTY(...) and its sisters: what
// they say is no code.
static bool in_arguments(const Strings &code, const Use &use, int line, const std::string &name) {
    static const std::set<std::string> annotations = {"UPROPERTY", "UFUNCTION", "UCLASS",    "USTRUCT",   "UENUM",
                                                      "UMETA",     "UPARAM",    "UDELEGATE", "UINTERFACE"};
    enum { MAX_LINES = 60 };
    if (use.kind != "macro" || use.line > line || use.line + MAX_LINES < line || annotations.count(use.name)) {
        return false;
    }
    int depth = 0;
    for (int n = use.line; n <= line && n <= (int)code.size(); n++) {
        const std::string &s = code[(size_t)n - 1];
        for (size_t i = n == use.line ? (size_t)use.column - 1 + use.name.size() : 0; i < s.size(); i++) {
            if (depth == 0 && s[i] != '(' && !isspace((unsigned char)s[i])) {
                return false;
            }
            if (depth > 0 && n == line && is_word_at(s, i, name)) {
                return true;
            }
            depth += (s[i] == '(') - (s[i] == ')');
            if (depth == 0 && s[i] == ')') {
                return false;
            }
        }
    }
    return false;
}

// The reference cannot say that this place is wrong.
bool QuestionBook::is_excused(uint32_t file, int line, const std::string &name) {
    const CallFile &r = references_.files[file];
    if (r.is_inactive(line) || in_directive(file, line)) {
        return true;
    }
    std::string last = last_name(name);
    bool known = false;
    for (auto *list : {&r.calls, &r.uses}) {
        for (const Use &u : *list) {
            if (u.line == line && normal_name(u.name) == last) {
                known = true;
                if (u.symbol < 0 || asked_name(r.symbols[(size_t)u.symbol]) == name) {
                    return true; // unresolved, or no call: "&A::f", or made by a macro
                }
            }
        }
    }
    // Two things libclang says nothing about: members of a base class that depends on a template parameter, and the
    // arguments of a macro that this build throws away.
    const Strings &code = code_lines(file);
    if (known || line < 1 || line > (int)code.size()) {
        return false;
    }
    const std::string &text = code[(size_t)line - 1];
    bool written = false;
    for (size_t i = 0; i < text.size() && !written; i++) {
        written = is_word_at(text, i, last);
    }
    return written &&
           (std::any_of(r.functions.begin(), r.functions.end(),
                        [&](const Function &f) {
                            return f.flags.find('T') != std::string::npos && line >= f.first && line <= f.last;
                        }) ||
            std::any_of(r.uses.begin(), r.uses.end(), [&](const Use &u) { return in_arguments(code, u, line, last); }));
}

void QuestionBook::add_overrides(const Answer::Place &place, const std::string &name, const Set &wanted, Set &out) {
    auto method = methods_.find(place_key(place.file, place.line));
    if (method == methods_.end()) {
        const NamedSymbol *there = references_.index.locate(place.file, place.line, last_name(name));
        method = there ? methods_.find(place_key(place.file, there->line)) : method;
    }
    if (method == methods_.end()) {
        auto file = files_.find(lower(place.file));
        if (file != files_.end() && !is_excused(file->second, place.line, name)) {
            out.insert(place_id(file->second, place.line)); // no method is declared there
        }
        return;
    }
    for (const auto &[file, symbol] : method->second) {
        uint64_t id = place_id(file, symbol->decl.line);
        Strings names;
        bool uncertain = false;
        ancestors(references_.files[file], *symbol, names, uncertain);
        if (wanted.count(id) || !uncertain) {
            out.insert(id);
        }
    }
}

// The places of an answer that can be judged.
QuestionBook::Set QuestionBook::given_places(const std::string &kind, const std::string &name, const Answer &answer,
                                             const char *relation, const Set &wanted) {
    Set out;
    for (const Answer::Place &p : answer.places) {
        if (p.relation != relation) {
            continue;
        }
        if (kind == "overrides") {
            add_overrides(p, name, wanted, out);
            continue;
        }
        auto file = files_.find(lower(p.file));
        if (file != files_.end()) {
            uint64_t id = place_id(file->second, p.line);
            if (wanted.count(id) || !is_excused(file->second, p.line, name)) {
                out.insert(id);
            }
        }
    }
    return out;
}

void QuestionBook::judge_one(const std::string &kind, const std::string &name, const Answer &answer, const Set &wanted,
                             bool through_base, Score &score, std::string &details) {
    Set given = given_places(kind, name, answer, through_base ? "virtual" : "exact", wanted);
    Set undecided = given_places(kind, name, answer, "undecided", wanted);
    std::string label = "\t" + (through_base ? THROUGH_BASE : kind) + "\t" + name + "\t";
    size_t found = 0, right = 0;
    for (uint64_t p : wanted) {
        found += given.count(p);
        if (!given.count(p)) {
            score.undecided += undecided.count(p);
            details += (undecided.count(p) ? "undecided" : "missing") + label + place_text(p) + "\n";
        }
    }
    for (uint64_t p : given) {
        right += wanted.count(p);
        if (!wanted.count(p)) {
            details += "wrong" + label + place_text(p) + "\n";
        }
    }
    score.wanted += wanted.size();
    score.found += found;
    score.given += given.size();
    score.right += right;
    score.complete += found == wanted.size();
    score.spotless += right == given.size();
}

std::map<std::string, Score> QuestionBook::judge(const Strings &questions, const Answers &answers,
                                                 std::string &details) {
    static const Answer nothing;
    std::map<std::string, Score> out;
    Wanted through_base = wanted_through_base(questions);
    for (const std::string &q : questions) {
        size_t tab = q.find('\t');
        std::string kind = q.substr(0, tab), name = q.substr(tab + 1);
        auto given = answers.find(q);
        const Answer &answer = given == answers.end() ? nothing : given->second;
        Score &score = out[kind];
        score.questions++;
        score.unanswered += given == answers.end();
        score.unknown += answer.state == "unknown";
        score.incomplete += answer.state == "incomplete";
        if (answer.state != "ok") {
            details += (answer.state.empty() ? "unanswered" : answer.state) + "\t" + q + "\n";
        }
        const Wanted &wanted = wanted_.at(kind);
        auto it = wanted.find(name);
        judge_one(kind, name, answer, it == wanted.end() ? Set() : it->second, false, score, details);
        if (kind == "callers") {
            Score &base = out[THROUGH_BASE];
            base.questions++;
            judge_one(kind, name, answer, through_base[name], true, base, details);
        }
    }
    return out;
}

// ---- commands

int calls_questions(const Options &options) {
    References references(options.get("root", "K:/UE6_Git"));
    std::string out_file = options.get("out");
    if (out_file.empty() || !references.load(options)) {
        fprintf(stderr, "usage: oracle calls questions --ref <folder> --list <files> --links <file> --out <file>\n"
                        "         [--pick <random names of each kind, 1500>] [--top <the most used ones, 100>]\n"
                        "         [--seed <n>] [--order <n>] [--root <engine root>]\n"
                        "  Another --order gives the same questions in another order: the answers must not change.\n");
        return 2;
    }
    references.print_summary();
    QuestionBook book(references);
    uint64_t seed = fnv1a(options.get("seed", "1"));
    size_t count = strtoull(options.get("pick", "1500").c_str(), nullptr, 10),
           top = strtoull(options.get("top", "100").c_str(), nullptr, 10);
    Strings all;
    for (const char *kind : QuestionBook::KINDS) {
        Strings some = book.choose(kind, count, top, seed);
        all.insert(all.end(), some.begin(), some.end());
    }
    keep_random(all, all.size(), fnv1a(options.get("order", "1"), seed));
    std::string text;
    for (const std::string &q : all) {
        text += q + "\n";
    }
    return write_file(out_file, text) ? 0 : 1;
}

int calls_answers(const Options &options) {
    References references(options.get("root", "K:/UE6_Git"));
    Strings questions;
    bool ok = (options.has("tsv") || options.has("answers")) && options.has("answers") == options.has("questions") &&
              references.load(options) &&
              (!options.has("questions") || read_questions(options.get("questions"), questions));
    if (!ok) {
        fprintf(stderr, "usage: oracle calls answers --ref <folder> --list <files> --links <file>\n"
                        "         [--tsv <file to write>] [--questions <file> --answers <file to write>]\n");
        return 2;
    }
    if (options.has("tsv")) {
        std::string text;
        for (const CallFile &r : references.files) {
            text += answers_of(r);
        }
        ok = write_file(options.get("tsv"), text);
    }
    if (options.has("answers")) {
        ok = write_file(options.get("answers"), QuestionBook(references).answers(questions)) && ok;
    }
    return ok ? 0 : 1;
}
