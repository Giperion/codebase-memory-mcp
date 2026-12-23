// One word about a tool, PASS or FAIL: its list of places and its answers to whole questions against fixed limits.
#include "../commands.h"
#include "questions.h"
#include <algorithm>
#include <functional>

namespace {
struct Check {
    const char *name;
    bool at_least; // otherwise: at most
    double limit, value;
    size_t cases;         // 0: not measured, which is a failure
    bool skipped = false; // the reference is too old for it
    bool ok() const {
        return skipped || (cases > 0 && (at_least ? value >= limit : value <= limit));
    }
};
using Checks = std::vector<Check>;
using Scores = std::map<std::string, Score>;

// The order of the checks below.
enum {
    OVERLOADS,
    FUNCTIONS,
    WRONG_TARGETS,
    CALLERS,
    CALLERS_RIGHT,
    OVERRIDES,
    SUPERFLUOUS,
    MACRO_PLACES,
    OBJECTS,
    WRITTEN_OPERATORS,
    QUALIFYING_NAMES,
    ARGUMENTS,
    EXTRA_OPERATORS,
    READS,
    WRITES,
    POSITIONS,
    EXTRA_POSITIONS
};

struct Tool { // everything it said
    ToolFiles places;
    Answers answers;
};
} // namespace

template <typename Value> static Value row_of(const std::map<std::string, Value> &rows, const char *name) {
    auto it = rows.find(name);
    return it == rows.end() ? Value() : it->second;
}

static double percent(size_t part, size_t whole) {
    return whole ? 100.0 * (double)part / (double)whole : 0;
}

static Checks check(const Report &report, const Scores &scores, const References &references) {
    bool has_namespaces = !references.without_namespaces, has_positions = !references.without_positions;
    Counts named = row_of(report.calls, NAMED_CALLS), declared = row_of(report.calls, DECLARED_OBJECTS),
           operators = row_of(report.calls, OPERATORS), macros = row_of(report.uses, MACROS),
           qualifiers = row_of(report.uses, QUALIFIERS), arguments = row_of(report.uses, IN_ARGUMENTS),
           called = row_of(report.calls, IN_ARGUMENTS), reads = row_of(report.uses, FIELDS_READ),
           writes = row_of(report.uses, FIELDS_WRITTEN), positions = row_of(report.uses, BY_POSITION);
    Extra written = row_of(report.extra, OPERATORS), filled = row_of(report.extra, "position");
    Score callers = row_of(scores, "callers"), overrides = row_of(scores, "overrides");
    double any_overload = named.percent(RIGHT) + named.percent(OVERLOAD),
           wrong = named.percent(WRONG) + named.percent(RELATIVE);
    arguments.judged += called.judged;
    for (int verdict : {RIGHT, OVERLOAD}) {
        arguments.targets[verdict] += called.targets[verdict];
    }
    return {
        {"named calls: right function and overload", true, 93, named.percent(RIGHT), named.judged},
        {"named calls: right function, any overload", true, 98, any_overload, named.judged},
        {"named calls: wrong target", false, 0.7, wrong, named.judged},
        {"who calls X: places found", true, 98, callers.found_percent(), callers.wanted},
        {"who calls X: answers right", true, 98, callers.right_percent(), callers.given},
        {"who overrides X: overrides found", true, 95, overrides.found_percent(), overrides.wanted},
        {"who overrides X: superfluous", false, 2, 100 - overrides.right_percent(), overrides.given},
        {"macros: right definition", true, 95, macros.percent(RIGHT), macros.judged},
        {"constructors: FFoo Name(...)", true, 90, declared.percent(RIGHT), declared.judged},
        {"written operators", true, 90, operators.percent(RIGHT), operators.judged},
        {"names before \"::\": right", true, 98.5, qualifiers.percent(RIGHT) + qualifiers.percent(OVERLOAD),
         qualifiers.judged, !has_namespaces},
        {"names in macro arguments: right", true, 97, arguments.percent(RIGHT) + arguments.percent(OVERLOAD),
         arguments.judged},
        {"operators where there is none", false, 0.5, percent(written.nothing, written.judged), written.judged},
        {"fields read: right", true, 97, reads.percent(RIGHT), reads.judged},
        {"fields written: right", true, 97, writes.percent(RIGHT), writes.judged},
        {"fields filled by position: right", true, 90, positions.percent(RIGHT), positions.judged, !has_positions},
        {"fields filled by position: none there", false, 2, percent(filled.nothing, filled.judged), filled.judged,
         !has_positions},
    };
}

static void print_checks(const Checks &checks) {
    printf("\n%-44s %9s %11s %9s\n", "", "value", "limit", "cases");
    for (const Check &c : checks) {
        printf("%-44s %8.2f%% %3s %6.2f%% %9zu  %s\n", c.name, c.value, c.at_least ? ">=" : "<=", c.limit, c.cases,
               c.skipped ? "not checked"
               : c.ok()  ? "ok"
               : c.cases ? "FAILED"
                         : "FAILED, nothing to judge");
    }
}

static void print_scores(const Scores &scores) {
    printf("\n%-29s %6s %7s %8s %9s | %8s %8s %10s | %8s %8s | %8s %8s\n", "questions", "asked", "silent", "unknown",
           "limit hit", "places", "found", "undecided", "answers", "right", "complete", "no error");
    for (const auto &[kind, s] : scores) {
        printf("%-29s %6zu %7zu %8zu %9zu | %8zu %7.2f%% %9.2f%% | %8zu %7.2f%% | %7.2f%% %7.2f%%\n", kind.c_str(),
               s.questions, s.unanswered, s.unknown, s.incomplete, s.wanted, s.found_percent(),
               percent(s.undecided, s.wanted), s.given, s.right_percent(), percent(s.complete, s.questions),
               percent(s.spotless, s.questions));
    }
}

int calls_verdict(const Options &options) {
    References references(options.get("root", "K:/UE6_Git"));
    Tool tool;
    Strings questions;
    std::vector<Answers> again;
    bool ok = options.has("tsv") && options.has("questions") && options.has("answers") && references.load(options) &&
              read_questions(options.get("questions"), questions);
    for (const std::string &file : options.all("tsv")) {
        ok = ok && read_tool(file, references.root, tool.places);
    }
    for (const std::string &file : options.all("answers")) {
        ok = ok && read_answers(file, references.root, again.emplace_back());
    }
    if (!ok) {
        fprintf(stderr, "usage: oracle calls verdict --ref <folder> --list <files> --links <file> --tsv <places>...\n"
                        "         --questions <file> --answers <file> [--answers <the same, asked in another order>]\n"
                        "         [--details <file>] [--root <engine root>]\n"
                        "  Prints totals only; names and places go to the file of --details.\n"
                        "  Exit code: 0 PASS, 1 FAIL, 2 wrong use.\n");
        return 2;
    }
    references.print_summary();
    Report report = judge_places(references, tool.places, false);
    Scores scores = QuestionBook(references).judge(questions, again[0], report.details);
    Checks checks = check(report, scores, references);
    print_scores(scores);
    print_checks(checks);
    bool pass = std::all_of(checks.begin(), checks.end(), [](const Check &c) { return c.ok(); });
    Counts named = row_of(report.calls, NAMED_CALLS);
    printf("\nthe list is silent on %zu files; more than one candidate for %.2f%% of the named calls\n", report.silent,
           named.wanted ? 100.0 * (double)named.several / (double)named.wanted : 0);
    if (references.without_namespaces) {
        printf("not checked: names before \"::\", the reference of %zu files has an old format (collect it again)\n",
               references.without_namespaces);
    }
    if (references.without_positions) {
        printf("not checked: fields filled by position, the reference of %zu files has an old format\n",
               references.without_positions);
    }
    if (again.size() < 2) {
        printf("not checked: do the answers depend on the order of the questions? (give --answers twice)\n");
    }
    for (size_t i = 1; i < again.size(); i++) {
        size_t different = different_answers(again[0], again[i]);
        printf("answers that change when asked in another order: %zu%s\n", different, different ? "  FAILED" : "");
        pass &= different == 0;
    }
    if (references.missing) {
        printf("%zu files have no reference  FAILED\n", references.missing);
        pass = false;
    }
    if (options.has("details") && !write_file(options.get("details"), report.details)) {
        fprintf(stderr, "cannot write %s\n", options.get("details").c_str());
    }
    puts(pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

// ---- self test

static bool every(size_t n, const std::string &what) { // the same ones each time
    uint64_t hash = fnv1a(what);                       // its low bits alone hardly change along the columns of a table
    return (hash ^ hash >> 32) % n == 0;
}

static std::string text_of(const Row &row) {
    return row.file + ":" + std::to_string(row.line) + ":" + std::to_string(row.column) + row.name;
}

// Notes are those of answers_of().
static bool is_noted(const Row &row, const char *kind) {
    return row.kind == "call" && row.note.rfind(kind, 0) == 0;
}

static bool is_named_call(const Row &row) {
    return is_noted(row, "free ") || is_noted(row, "static ") || is_noted(row, "method ") ||
           is_noted(row, "virtual ") || is_noted(row, "delegate ");
}

// `change` may alter an answer, or drop it by returning false.
static void change_places(Tool &tool, const std::function<bool(Row &)> &change) {
    ToolFiles out;
    for (const auto &[path, file] : tool.places) {
        for (Row row : file.rows) {
            if (change(row)) {
                out[path].add(std::move(row));
            }
        }
    }
    tool.places = std::move(out);
}

static void to_other_overload(SymbolIndex &index, Row &row) {
    const NamedSymbol *own = index.locate(row.callee_file, row.callee_line, row.name);
    if (!own) {
        return;
    }
    std::string parameters = index.parameters(own->file, own->line, own->name);
    for (const NamedSymbol &s : index.symbols(row.callee_file)) {
        if (s.name == own->name && s.scope == own->scope && index.parameters(s.file, s.line, s.name) != parameters) {
            row.callee_line = s.line;
            return;
        }
    }
}

static std::vector<std::pair<std::string, Answer *>> answers_about(Tool &tool, const std::string &kind) {
    std::vector<std::pair<std::string, Answer *>> out;
    for (auto &[question, answer] : tool.answers) {
        if (question.rfind(kind + "\t", 0) == 0) {
            out.push_back({question, &answer});
        }
    }
    return out;
}

static void drop_answers(Tool &tool, const char *kind, size_t n) {
    for (auto &[question, answer] : answers_about(tool, kind)) {
        std::vector<Answer::Place> kept;
        for (const Answer::Place &p : answer->places) {
            if (!every(n, question + p.file + std::to_string(p.line))) {
                kept.push_back(p);
            }
        }
        answer->places = std::move(kept);
    }
}

// For every n-th place one more, which belongs to the answer to another question.
static void mix_answers(Tool &tool, const char *kind, size_t n) {
    auto all = answers_about(tool, kind);
    std::vector<std::pair<Answer *, Answer::Place>> extra;
    size_t count = 0;
    for (size_t i = 0; i < all.size(); i++) {
        for (size_t k = 0; k < all[i].second->places.size(); k++) {
            const Answer &other = *all[(i + 1 + count % 17) % all.size()].second;
            if (++count % n == 0 && !other.places.empty()) {
                extra.push_back({all[i].second, other.places[count % other.places.size()]});
                extra.back().second.relation = "exact";
            }
        }
    }
    for (auto &[answer, place] : extra) {
        answer->places.push_back(place);
    }
}

// Behind every n-th call an operator that is not there.
static void invent_operators(Tool &tool, size_t n) {
    for (auto &[path, file] : tool.places) {
        for (size_t i = 0, count = file.rows.size(); i < count; i++) {
            if (is_named_call(file.rows[i]) && every(n, text_of(file.rows[i]))) {
                Row row = file.rows[i];
                row.column += (int)row.name.size();
                row.name = "operator()";
                file.add(std::move(row));
            }
        }
    }
}

static void forget_most_called(Tool &tool) {
    Answer *most = nullptr;
    for (auto &[question, answer] : answers_about(tool, "callers")) {
        most = !most || answer->places.size() > most->places.size() ? answer : most;
    }
    if (most) {
        most->places.clear();
    }
}

int calls_selftest(const Options &options) {
    References references(options.get("root", "K:/UE6_Git"));
    if (!references.load(options)) {
        fprintf(stderr,
                "usage: oracle calls selftest --ref <folder> --list <files> --links <file> [--details <file>]\n"
                "  Takes the reference for the answers of a tool, as it is and with damage of several kinds.\n");
        return 2;
    }
    references.print_summary();
    QuestionBook book(references);
    Strings questions;
    for (const char *kind : QuestionBook::KINDS) {
        Strings some = book.choose(kind, 1500, 100, fnv1a("1"));
        questions.insert(questions.end(), some.begin(), some.end());
    }
    Tool perfect;
    for (const CallFile &r : references.files) {
        read_tool_text(answers_of(r), references.root, perfect.places);
    }
    if (!read_answers_text(book.answers(questions), "the reference", references.root, perfect.answers)) {
        return 1;
    }
    Row last;
    const struct {
        const char *name;
        int expected; // the check that has to fail; -1: none
        std::function<void(Tool &)> apply;
    } damages[] = {
        {"nothing", -1, [](Tool &) {}},
        {"every 40th call is missing", FUNCTIONS,
         [](Tool &t) { change_places(t, [](Row &r) { return !(is_named_call(r) && every(40, text_of(r))); }); }},
        {"half of the calls go to another overload, if there is one", OVERLOADS,
         [&](Tool &t) {
             change_places(t, [&](Row &r) {
                 if (is_named_call(r) && every(2, text_of(r))) {
                     to_other_overload(references.index, r);
                 }
                 return true;
             });
         }},
        {"every 80th call goes to the function called before", WRONG_TARGETS,
         [&](Tool &t) {
             change_places(t, [&](Row &r) {
                 if (is_named_call(r)) {
                     Row own = r;
                     if (every(80, text_of(r)) && last.name != r.name) {
                         r.callee_file = last.callee_file;
                         r.callee_line = last.callee_line;
                     }
                     last = own;
                 }
                 return true;
             });
         }},
        {"every 15th macro leads to the first line of its file", MACRO_PLACES,
         [](Tool &t) {
             change_places(t, [](Row &r) {
                 if (r.kind == "macro" && every(15, text_of(r))) {
                     r.callee_file = r.file;
                     r.callee_line = 1;
                 }
                 return true;
             });
         }},
        {"every 8th FFoo Name(...) is missing", OBJECTS,
         [](Tool &t) { change_places(t, [](Row &r) { return !(is_noted(r, "ctor vp") && every(8, text_of(r))); }); }},
        {"every 8th operator is missing", WRITTEN_OPERATORS,
         [](Tool &t) { change_places(t, [](Row &r) { return !(is_noted(r, "operator") && every(8, text_of(r))); }); }},
        {"every 8th type or namespace is called a variable", QUALIFYING_NAMES,
         [](Tool &t) {
             change_places(t, [](Row &r) {
                 bool changes = (r.kind == "type" || r.kind == "namespace") && every(8, text_of(r));
                 r.kind = changes ? "read" : r.kind;
                 return true;
             });
         }},
        {"every 8th name in a macro argument leads to line 1", ARGUMENTS,
         [](Tool &t) {
             change_places(t, [](Row &r) {
                 std::string flags = r.note.substr(std::min(r.note.find(' ') + 1, r.note.size()));
                 if (flags.find('a') != std::string::npos && r.kind != "macro" && every(8, text_of(r))) {
                     r.callee_line = 1;
                 }
                 return true;
             });
         }},
        {"behind every 40th call an operator that is not there", EXTRA_OPERATORS,
         [](Tool &t) { invent_operators(t, 40); }},
        {"every 25th read of a field is missing", READS,
         [](Tool &t) {
             change_places(t,
                           [](Row &r) { return !((r.kind == "read" || r.kind == "addr") && every(25, text_of(r))); });
         }},
        {"every 25th write is called a read", WRITES,
         [](Tool &t) {
             change_places(t, [](Row &r) {
                 bool changes = (r.kind == "write" || r.kind == "rw") && every(25, text_of(r));
                 r.kind = changes ? "read" : r.kind;
                 return true;
             });
         }},
        {"every 5th value by position goes a line too far", POSITIONS,
         [](Tool &t) {
             change_places(t, [](Row &r) {
                 if (r.kind == "position" && every(5, text_of(r))) {
                     r.callee_line++; // not line 1: in a short file the next field with the name would do
                 }
                 return true;
             });
         }},
        {"every 25th value by position is somewhere else", EXTRA_POSITIONS,
         [](Tool &t) {
             change_places(t, [](Row &r) {
                 r.column += r.kind == "position" && every(25, text_of(r));
                 return true;
             });
         }},
        {"no callers for the function with the most", CALLERS, forget_most_called},
        {"for every 30th caller one of another function", CALLERS_RIGHT,
         [](Tool &t) { mix_answers(t, "callers", 30); }},
        {"every 15th override is missing", OVERRIDES, [](Tool &t) { drop_answers(t, "overrides", 15); }},
        {"for every 30th override one of another method", SUPERFLUOUS,
         [](Tool &t) { mix_answers(t, "overrides", 30); }},
    };
    bool good = true;
    for (const auto &damage : damages) {
        Tool tool = perfect;
        damage.apply(tool);
        Report report = judge_places(references, tool.places, false);
        Scores scores = book.judge(questions, tool.answers, report.details);
        Checks checks = check(report, scores, references);
        std::string failed;
        for (const Check &c : checks) {
            char value[32];
            snprintf(value, sizeof value, " %.2f%%", c.value);
            failed += c.ok() ? "" : (failed.empty() ? "" : "; ") + std::string(c.name) + value;
        }
        const Check *wanted = damage.expected < 0 ? nullptr : &checks[(size_t)damage.expected];
        bool as_expected = wanted ? wanted->skipped || !wanted->ok() : failed.empty();
        if (damage.expected < 0) {
            print_scores(scores);
            print_checks(checks);
            printf("\n%-58s %-8s %s\n", "damage", "", "the verdict");
            for (const Check &c : checks) {
                as_expected &= c.value == (c.at_least ? 100 : 0);
            }
            if (options.has("details")) {
                write_file(options.get("details"), report.details);
            }
        }
        good &= as_expected;
        printf("%-58s %-8s %s\n", damage.name,
               as_expected           ? (damage.expected < 0 ? "" : "seen")
               : damage.expected < 0 ? "WRONG"
                                     : "NOT SEEN",
               failed.empty() ? "PASS" : ("FAIL: " + failed).c_str());
        fflush(stdout);
    }
    puts(good ? "PASS" : "FAIL");
    return good ? 0 : 1;
}
