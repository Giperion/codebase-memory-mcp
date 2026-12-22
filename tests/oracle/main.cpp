// The oracle: reference symbols of C/C++ files from clangd, and the comparison of other symbol lists with them.
//
//   oracle scan    --root K:/UE6_Git --units units.tsv
//   oracle sample  --units units.tsv --out ref --headers Engine/Source/Runtime/Core/ --pick 100:c:Engine/Plugins/
//   oracle collect --units units.tsv --ref ref --list ref/all.list
//   oracle compare --ref ref --list ref/dev.list --tsv symbols.tsv --missing missing.txt --extra extra.txt
//
// It needs a tree that UnrealBuildTool has built, and never writes into it.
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
};

static Options parse(int argc, char **argv) {
    static const std::map<std::string, bool> switches = {
        {"force", true}, {"retry", true}, {"coarse", true}, {"any-line", true}};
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
    for (const auto &command : COMMANDS) {
        if (argc > 1 && std::string(argv[1]) == command.name) {
            return command.run(parse(argc - 2, argv + 2));
        }
    }
    fprintf(stderr, "usage: oracle <command> [options]\n");
    for (const auto &command : COMMANDS) {
        fprintf(stderr, "  %-8s %s\n", command.name, command.help);
    }
    return 2;
}
