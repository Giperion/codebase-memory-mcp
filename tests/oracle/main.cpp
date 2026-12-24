// The oracle: what the compiler knows about C/C++ files, and the comparison of other tools with it. Two references:
// the symbols of a file from clangd, and its calls, uses and overrides from libclang (folder calls).
//
//   oracle scan    --root D:/UnrealEngine --units units.tsv
//   oracle sample  --units units.tsv --out ref --headers Engine/Source/Runtime/Core/ --pick 100:c:Engine/Plugins/
//   oracle collect --units units.tsv --ref ref --list ref/all.list
//   oracle compare --ref ref --list ref/dev.list --tsv symbols.tsv --missing missing.txt --extra extra.txt
//
//   oracle calls collect   --units units.tsv --ref calls --list ref/all.list
//   oracle calls link      --ref calls --list ref/all.list --out links.tsv
//   oracle calls questions --ref calls --links links.tsv --list ref/dev.list --out questions.tsv
//   oracle calls verdict   --ref calls --links links.tsv --list ref/dev.list --tsv places.tsv
//                          --questions questions.tsv --answers answers.tsv
//
// The formats: places.tsv in calls/judge.h, questions.tsv and answers.tsv in calls/questions.h.
// It needs a tree that UnrealBuildTool has built, and never writes into it. Without --root the folder of that tree is
// taken from the environment variable ORACLE_ROOT.
#include "commands.h"
#include <cstdio>

static const struct {
    const char *name;
    int (*run)(const Options &);
    const char *help;
} COMMANDS[] = {
    {"scan", scan_command, "find what the engine build compiled, and how"},
    {"sample", sample_command, "choose files, reproducibly, and split them into dev and holdout"},
    {"collect", collect_command, "write the reference of these files with clangd"},
    {"compare", compare_command, "compare a symbol list with the reference"},
    {"show", show_command, "print source lines together with their reference symbols"},
    {"graph", graph_command, "print the symbols of an old graph database as a symbol list"},
    {"calls collect", calls_collect, "write the reference of calls and uses of these files with libclang"},
    {"calls parse", calls_parse, "the same for one file, used by collect"},
    {"calls link", calls_link, "find the definitions that lie in other source files"},
    {"calls compare", calls_compare, "compare a list of calls, uses and overrides with the reference"},
    {"calls questions", calls_questions, "choose whole questions: who calls, who overrides, where is it used"},
    {"calls verdict", calls_verdict, "PASS or FAIL: such a list and the answers to the questions against all limits"},
    {"calls selftest", calls_selftest, "the reference as a tool must pass, and with damage it must fail"},
    {"calls answers", calls_answers, "print the reference in the formats of a tool"},
    {"calls selfcheck", calls_selfcheck, "look for calls in the source that the reference does not have"},
    {"calls lines", calls_lines, "look for calls in the source that a list of a tool does not mention"},
    {"calls show", calls_show, "print source lines together with their calls and uses"},
    {"calls stats", calls_stats, "count what the reference has"},
    {"calls graph", calls_graph, "print the edges of an old graph database, for compare --pairs"},
};

static Options parse(int argc, char **argv) {
    static const std::map<std::string, bool> switches = {
        {"force", true}, {"retry", true}, {"coarse", true}, {"any-line", true}, {"pairs", true}};
    Options out;
    for (int i = 0; i < argc; i++) {
        std::string arg = argv[i];
        if (arg.rfind("--", 0) != 0) {
            out.positional.push_back(arg);
            continue;
        }
        arg = arg.substr(2);
        bool has_value = !switches.count(arg) && i + 1 < argc;
        out.values[arg].push_back(has_value ? argv[++i] : "");
    }
    return out;
}

int main(int argc, char **argv) {
    std::string name = argc > 1 ? argv[1] : "";
    int used = 2;
    if (name == "calls" && argc > 2) {
        name += std::string(" ") + argv[2];
        used = 3;
    }
    for (const auto &command : COMMANDS) {
        if (name == command.name) {
            return command.run(parse(argc - used, argv + used));
        }
    }
    fprintf(stderr, "usage: oracle <command> [options]\n");
    for (const auto &command : COMMANDS) {
        fprintf(stderr, "  %-15s %s\n", command.name, command.help);
    }
    return 2;
}
