#pragma once
#include "ir.hpp"
#include "races.hpp"
#include <llvm/ADT/StringRef.h>
#include <llvm/Support/JSON.h>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace clang
{
class CompilerInstance;
class FunctionDecl;
class SourceManager;
} // namespace clang
namespace cppcatch
{
class Evidence final
{
public:
  static std::string Absolute(const clang::SourceManager &p_sources, llvm::StringRef p_name);
  void IndexFiles();
  void Arguments(const std::vector<std::string> &p_args);
  void Inputs(clang::CompilerInstance &p_compiler);
  void Observe(int p_id, const clang::FunctionDecl &p_fn);
  std::set<int> Select(const Program &p_program, const ThreadTraces &p_threads,
                       const std::string &p_focus) const;
  void Memory(llvm::json::Object &p_root, int p_id, const Report &p_report);
  void Threads(llvm::json::Object &p_root, const ThreadTrace &p_trace) const;
  void Finish(llvm::json::Object &p_report, const std::string &p_focus, bool p_headers);

private:
  std::map<std::string, std::string> files_;
  std::map<std::string, size_t> file_ids_;
  std::vector<std::string> arguments_;
  std::map<int, std::vector<std::pair<Location, llvm::json::Object>>> observations_;
  std::set<int> truncated_;
  bool incomplete_{};
  void Input(llvm::StringRef p_path, llvm::StringRef p_bytes);
  std::string Site(const Location &p_at) const;
};
} // namespace cppcatch
