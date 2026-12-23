// The full tables: every kind of call and use, seen from the reference and from the tool.
#include "../commands.h"
#include "judge.h"

static const char *const USAGE =
    "usage: oracle calls compare --ref <folder> --list <files> --links <file of \"calls link\"> --tsv <answers>...\n"
    "                            [--root <engine root>] [--pairs] [--details <file>]\n"
    "  Exit code: 0 good, 2 wrong use, 3 no reference for some of the files.\n";

static double percent(size_t part, size_t whole) {
    return whole ? 100.0 * (double)part / (double)whole : 0;
}

static void print_counts(const char *title, const std::map<std::string, Counts> &rows, bool pairs) {
    printf("\n%-26s %8s %7s | %8s %7s %8s %8s %7s %7s%s\n", title, "wanted", "found", "targets", "right", "overload",
           "relative", "wrong", "none", pairs ? " | other caller" : "");
    for (const auto &[name, c] : rows) {
        printf("%-26s %8zu %6.2f%% | %8zu %6.2f%% %7.2f%% %7.2f%% %6.2f%% %6.2f%%", name.c_str(), c.wanted,
               percent(c.found, c.wanted), c.judged, percent(c.targets[RIGHT], c.judged),
               percent(c.targets[OVERLOAD], c.judged), percent(c.targets[RELATIVE], c.judged),
               percent(c.targets[WRONG], c.judged), percent(c.targets[NONE], c.judged));
        printf(pairs ? " | %6.2f%%\n" : "\n", percent(c.elsewhere, c.wanted));
    }
}

static void print_extra(const std::map<std::string, Extra> &rows) {
    printf("\nanswers of the tool, in files without errors\n%-10s %8s %8s %9s %7s %9s %12s %8s | "
           "%8s %7s %8s %8s %7s\n",
           "kind", "rows", "judged", "in place", "macro", "other use", "other caller", "nothing", "targets", "right",
           "overload", "relative", "wrong");
    for (const auto &[name, e] : rows) {
        printf("%-10s %8zu %8zu %8.2f%% %6.2f%% %8.2f%% %11.2f%% %7.2f%% | %8zu %6.2f%% %7.2f%% "
               "%7.2f%% %6.2f%%\n",
               name.c_str(), e.rows, e.judged, percent(e.in_place, e.judged), percent(e.macro, e.judged),
               percent(e.other_use, e.judged), percent(e.other_caller, e.judged), percent(e.nothing, e.judged),
               e.judged_targets, percent(e.targets[RIGHT], e.judged_targets),
               percent(e.targets[OVERLOAD], e.judged_targets), percent(e.targets[RELATIVE], e.judged_targets),
               percent(e.targets[WRONG], e.judged_targets));
    }
}

int calls_compare(const Options &options) {
    References references(options.get("root", "K:/UE6_Git"));
    ToolFiles tool;
    bool ok = options.has("tsv") && references.load(options);
    for (const std::string &file : options.all("tsv")) {
        ok = ok && read_tool(file, references.root, tool);
    }
    if (!ok) {
        fputs(USAGE, stderr);
        return 2;
    }
    Report report = judge_places(references, tool, options.has("pairs"));
    references.print_summary();
    printf("the tool is silent on %zu\n", report.silent);
    print_counts("calls", report.calls, options.has("pairs"));
    print_counts("uses", report.uses, options.has("pairs"));
    print_counts("overrides", report.overrides, false);
    print_extra(report.extra);
    if (options.has("details") && !write_file(options.get("details"), report.details)) {
        return 1;
    }
    return references.missing ? 3 : 0;
}
