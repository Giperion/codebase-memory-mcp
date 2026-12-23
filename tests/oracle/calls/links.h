// The symbols of source files, from the scanner of this repository (src/lang), and where a function is defined:
// libclang sees only one source file, so definitions in other files are looked for by name, and overloads are told
// apart by the text of their parameter lists.
#pragma once
#include "refs.h"
extern "C" {
#include "lang/lang.h"
}

struct NamedSymbol {
    std::string file, scope, name;
    int line, kind;
    unsigned flags;
};

class SymbolIndex {
  public:
    explicit SymbolIndex(std::string root) : root_(std::move(root)) {}
    // The symbol of this name that starts at `line`; tools may give the first line of the declaration, so the next one
    // within a few lines counts, too.
    const NamedSymbol *locate(const std::string &file, int line, const std::string &name);
    const std::vector<NamedSymbol> &symbols(const std::string &file);
    bool defines_type(const std::string &file, const std::string &name); // a class body, no forward declaration
    // "const FString &|int32|const": the types of the parameters, without names and default values.
    std::string parameters(const std::string &file, int line, const std::string &name);
    const Strings &lines(const std::string &file);

    size_t scan_tree(); // reads the whole tree, for definitions(); returns the number of files
    std::vector<Place> definitions(const Symbol &symbol, std::string &how);

  private:
    std::string root_;
    std::unordered_map<std::string, std::vector<NamedSymbol>> files_;
    std::unordered_map<std::string, Strings> lines_;
    std::unordered_map<std::string, std::vector<NamedSymbol>> functions_; // defined ones of the tree, by name
};

std::string plain_scope(const std::string &scope); // without template arguments and unnamed parts
bool same_scope(const std::string &a, const std::string &b);
bool is_indexed(const std::string &file); // false for system headers and generated code

using Links = std::unordered_map<std::string, std::vector<Place>>; // by USR
bool load_links(const std::string &file, Links &out);
