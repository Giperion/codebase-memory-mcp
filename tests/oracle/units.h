// What was compiled and how: read from the response files UnrealBuildTool left in the Intermediate folders.
#pragma once
#include "util.h"
#include <unordered_map>

struct SourceUnit {
    std::string path; // relative to the engine root
    char role;        // 'c' compiled file, 'h' header or other included file
    std::string rsp;  // response file of the compilation it takes part in
    std::string module;
};

struct UnitIndex {
    std::string root;
    std::vector<SourceUnit> units; // sorted by path
    bool load(const std::string &index_file);
    const SourceUnit *find(const std::string &path) const;

  private:
    std::unordered_map<std::string, size_t> by_path_; // lower case
};

// Arguments for clang-cl, without the source file. `with_pch` also force-includes the precompiled header text.
Strings clang_arguments(const std::string &root, const std::string &rsp, bool with_pch, const std::string &source);

std::string find_llvm_bin(); // folder with clangd.exe and clang-cl.exe of the newest Visual Studio
