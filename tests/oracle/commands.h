#pragma once
#include "util.h"

int scan_command(const Options &options);    // units.cpp: what was compiled, with which flags
int sample_command(const Options &options);  // sample.cpp: choose files reproducibly
int collect_command(const Options &options); // collect.cpp: write the reference
int compare_command(const Options &options); // compare.cpp: judge a symbol list
int show_command(const Options &options);    // show.cpp: source and reference side by side, for checks by hand
int graph_command(const Options &options);   // graph.cpp: symbol list of the old SQLite graph

int calls_collect(const Options &options);   // calls/collect.cpp: write the reference of calls
int calls_parse(const Options &options);     // calls/parse.cpp: one file, in a process of its own
int calls_link(const Options &options);      // calls/link.cpp
int calls_compare(const Options &options);   // calls/compare.cpp: judge a list of calls, uses and overrides
int calls_questions(const Options &options); // calls/questions.cpp
int calls_verdict(const Options &options);   // calls/verdict.cpp: PASS or FAIL
int calls_selftest(const Options &options);  // calls/verdict.cpp: does the verdict notice damage?
int calls_answers(const Options &options);   // calls/show.cpp: the reference as if a tool had said it
int calls_selfcheck(const Options &options); // calls/selfcheck.cpp: is the reference complete?
int calls_lines(const Options &options);     // calls/selfcheck.cpp: does a tool mention every "name("?
int calls_show(const Options &options);      // calls/show.cpp
int calls_stats(const Options &options);     // calls/show.cpp
int calls_graph(const Options &options);     // calls/graph.cpp: the edges of the old SQLite graph
