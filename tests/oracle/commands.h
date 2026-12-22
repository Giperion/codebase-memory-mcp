#pragma once
#include "util.h"

int scan_command(const Options &options);    // units.cpp: what was compiled, with which flags
int sample_command(const Options &options);  // sample.cpp: choose files reproducibly
int collect_command(const Options &options); // collect.cpp: write the reference
int compare_command(const Options &options); // compare.cpp: judge a symbol list
int show_command(const Options &options);    // show.cpp: source and reference side by side, for checks by hand
int graph_command(const Options &options);   // graph.cpp: symbol list of the old SQLite graph
