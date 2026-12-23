// Walks through the syntax tree of a translation unit and records the calls and uses of its main file.
#pragma once
#include "clang_c.h"
#include "refs.h"

std::string take(CXString s); // copies and frees
void walk(CXTranslationUnit tu, CXFile main_file, const std::string &root, CallFile &out);
