#pragma once
#include <clang/Tooling/CompilationDatabase.h>
#include <llvm/Support/JSON.h>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace cppcatch
{
struct ProjectOptions
{
  std::string root_, makefile_, module_;
  std::vector<std::string> before_, after_;
};
class Project final : public clang::tooling::CompilationDatabase
{
public:
  bool Discover(const ProjectOptions &p_options);
  std::vector<std::string> getAllFiles() const override;
  std::vector<clang::tooling::CompileCommand>
  getCompileCommands(llvm::StringRef p_file) const override;
  llvm::json::Object Describe(bool p_details) const;
  bool Incomplete() const
  {
    return !warnings_.empty();
  }

private:
  std::string file_, system_;
  std::set<std::string> warnings_;
  std::map<std::string, clang::tooling::CompileCommand> commands_;
  std::map<std::string, std::string> modules_;
};
} // namespace cppcatch
