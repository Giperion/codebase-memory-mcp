// clangd as a child process, spoken to over the language server protocol; and the macros from the preprocessor.
#pragma once
#include "reference.h"

class Clangd {
  public:
    Clangd(std::string llvm_bin, std::string work_dir, uint64_t memory_limit)
        : llvm_bin_(std::move(llvm_bin)), work_dir_(std::move(work_dir)), memory_limit_(memory_limit) {}
    // Fills errors, inactive lines and symbols (without macros). `text` is the contents of `file`, valid UTF-8.
    bool parse(const std::string &file, const std::string &text, const Strings &arguments, const std::string &cwd,
               double timeout, Reference &out);

  private:
    struct Answers;
    bool ensure_started();
    bool send(const std::string &json);
    bool receive(std::string &json, double deadline);
    void handle(const std::string &json, Answers &answers, Reference &out);
    std::string llvm_bin_, work_dir_, input_;
    uint64_t memory_limit_;
    Process process_;
    int version_ = 0; // also the request id: answers to earlier questions are recognised and dropped
};

// Adds the #define names of `file` that are active with these arguments.
bool collect_macros(const std::string &llvm_bin, const std::string &work_dir, const std::string &file,
                    const Strings &arguments, const std::string &cwd, Reference &out);

void append_symbols(const std::string &text, const void *document_symbols, std::vector<RefSymbol> &out);
