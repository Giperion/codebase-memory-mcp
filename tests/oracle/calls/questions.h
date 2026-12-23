// Whole questions, as an agent asks them, and the answers of a tool to them.
//
// questions.tsv, one question per line:
//   callers    <TAB> <qualified name>   which places call this function
//   overrides  <TAB> <qualified name>   which methods override it, directly or not; some are not virtual at all
//   uses       <TAB> <qualified name>   where is this field read, written or its address taken
// The name stands for all overloads of the function in that class or namespace, and for the names that the macro which
// declares it makes of it: "Text_Lambda" of "Text". Unnamed namespaces and those that only
// a macro opens are left out.
//
// answers.tsv, for every question one line Q and then as many lines P as there are places:
//   Q <TAB> <kind> <TAB> <name> <TAB> <state>
//   P <TAB> <relation> <TAB> <file> <TAB> <line>
// State: ok; incomplete, a limit was hit and the answer says so; unknown, there is no such name. Relation: exact;
// virtual, a call of a base method that may end up in the wanted one; undecided. Lines count from 1. The line of an
// override is that of its declaration in the class; the start of the declaration or the definition is as good.
//
// A place is judged only in files of the list that libclang parses without errors. Places the reference has nothing to
// say about do not count: other files, code switched off by the preprocessor, the text of #define, names in templates
// that cannot be resolved, and arguments of macros that this build throws away. An override that may depend on a
// template parameter is not called superfluous.
#pragma once
#include "judge.h"
#include <tuple>

struct Answer {
    struct Place {
        std::string relation, file;
        int line;
        bool operator<(const Place &o) const {
            return std::tie(relation, file, line) < std::tie(o.relation, o.file, o.line);
        }
        bool operator==(const Place &o) const {
            return line == o.line && relation == o.relation && file == o.file;
        }
    };
    std::string state;
    std::vector<Place> places;
};
using Answers = std::map<std::string, Answer>; // by question, "callers<TAB>AActor::GetWorld"

bool read_questions(const std::string &file, Strings &out);
bool read_answers(const std::string &file, const std::string &root, Answers &out);
bool read_answers_text(const std::string &text, const std::string &name, const std::string &root, Answers &out);
size_t different_answers(const Answers &a, const Answers &b);

struct Score {
    size_t questions = 0, unanswered = 0, unknown = 0, incomplete = 0;
    size_t wanted = 0, found = 0, undecided = 0; // undecided: among those not found
    size_t given = 0, right = 0;
    size_t complete = 0, spotless = 0; // questions with all places, and without a wrong one
    double found_percent() const;
    double right_percent() const;
};

class QuestionBook {
  public:
    explicit QuestionBook(References &references);
    // `count` random names and the `top` ones with the most places; for overrides also names without any.
    Strings choose(const std::string &kind, size_t count, size_t top, uint64_t seed) const;
    std::map<std::string, Score> judge(const Strings &questions, const Answers &answers, std::string &details);
    std::string answers(const Strings &questions); // what the reference says, in the format of a tool

    static const char *const KINDS[3];
    static const char *const THROUGH_BASE; // the score of "virtual" places in answers about callers

  private:
    using Set = std::set<uint64_t>; // index of the file and line
    using Wanted = std::unordered_map<std::string, Set>;
    References &references_;
    std::map<std::string, Wanted> wanted_; // by kind and name
    Wanted hidden_; // methods that have namesakes in derived classes, but nothing of the list overrides them
    std::unordered_map<std::string, uint32_t> files_;
    // Every known place of a method that is declared in one of the files, and which one it is.
    std::unordered_map<std::string, std::vector<std::pair<uint32_t, const Symbol *>>> methods_;
    std::map<uint32_t, std::vector<bool>> directives_;
    std::map<uint32_t, Strings> code_;
    std::unordered_map<std::string, std::string> names_;

    void choose_from(const Wanted &names, size_t count, size_t top, uint64_t seed, std::set<std::string> &chosen) const;
    void collect_uses(uint32_t file);
    std::string made_from(const Symbol &s);
    void collect_overrides(uint32_t file);
    void ancestors(const CallFile &r, const Symbol &s, Strings &names, bool &uncertain);
    Wanted wanted_through_base(const Strings &questions);
    const std::string &asked_name(const Symbol &s);
    const Strings &code_lines(uint32_t file); // without comments and literals
    bool in_directive(uint32_t file, int line);
    bool is_excused(uint32_t file, int line, const std::string &name);
    void add_overrides(const Answer::Place &place, const std::string &name, const Set &wanted, Set &out);
    Set given_places(const std::string &kind, const std::string &name, const Answer &answer, const char *relation,
                     const Set &wanted);
    void judge_one(const std::string &kind, const std::string &name, const Answer &answer, const Set &wanted,
                   bool through_base, Score &score, std::string &details);
    std::string place_text(uint64_t place) const;
};
