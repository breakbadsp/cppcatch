#include "project.hpp"
#include <algorithm>
#include <clang/Tooling/JSONCompilationDatabase.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <llvm/Support/Allocator.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/GlobPattern.h>
#include <llvm/Support/StringSaver.h>
#include <llvm/Support/raw_ostream.h>
#include <optional>
#include <string_view>

namespace cppcatch
{
namespace
{
namespace fs = std::filesystem;
using Path = fs::path;
using Strings = std::vector<std::string>;
using Variables = std::map<std::string, std::string>;
using Ref = llvm::StringRef;
using namespace clang::tooling;

struct Input
{
  Path file_, directory_;
  std::string module_;
  Strings args_;
};

bool Source(const Path &p_path)
{
  static const std::set<std::string> extensions{".c", ".cc", ".cpp", ".cxx", ".C", ".cppm", ".ixx"};
  return extensions.contains(p_path.extension().string());
}
bool Regular(const Path &p_file)
{
  std::error_code error;
  return fs::is_regular_file(p_file, error);
}
Strings Words(Ref p_text)
{
  llvm::BumpPtrAllocator pool;
  llvm::StringSaver saver(pool);
  llvm::SmallVector<const char *, 32> words;
  llvm::cl::TokenizeGNUCommandLine(p_text, saver, words);
  return {words.begin(), words.end()};
}
void Append(Strings &p_out, const Strings &p_values)
{
  p_out.insert(p_out.end(), p_values.begin(), p_values.end());
}
std::string Module(Ref p_file)
{
  const auto prefix = p_file.split(".dir/").first;
  return prefix == p_file ? "" : fs::path(prefix.str()).filename().string();
}

class Reader final
{
public:
  explicit Reader(Path p_base) : base_(std::move(p_base))
  {
  }
  Strings Lines(const Path &p_path, char p_continuation);
  void Make(const Path &p_path);
  std::set<std::string> Modules(const std::string &p_name);
  void Ninja(const Path &p_path);
  void CMake(const Path &p_path);
  void Database(const Path &p_path);
  void Tree(const Strings &p_flags);
  Strings Flags(const Strings &p_args);
  void Warn(std::string p_message);
  std::set<std::string> warnings_;
  std::vector<Input> inputs_;

private:
  Path base_;
  Variables vars_;
  std::set<Path> visited_;
  std::set<std::string> immediate_;
  Strings rules_;
  size_t expanded_{};

  std::string Expand(Ref p_text, unsigned p_depth = 0);
  std::string Wildcard(Ref p_pattern);
  void MakeFile(const Path &p_file, unsigned p_depth);
  void MakeSources(const std::string &p_module, const std::string &p_sources);
};
void Reader::Warn(std::string p_message)
{
  if (warnings_.size() < 100)
  {
    warnings_.insert(std::move(p_message));
  }
}
Strings Reader::Lines(const Path &p_path, char p_continuation)
{
  std::error_code error;
  if (!Regular(p_path) || fs::file_size(p_path, error) > 16 * 1024 * 1024)
  {
    Warn("Missing or oversized input " + p_path.string());
    return {};
  }
  std::ifstream stream(p_path);
  Strings lines;
  std::string row, logical;
  while (std::getline(stream, row))
  {
    auto line = Ref(row).rtrim();
    if (p_continuation && line.ends_with(Ref(&p_continuation, 1)))
    {
      logical += line.drop_back().str() + " ";
      continue;
    }
    logical += line.str();
    lines.push_back(std::move(logical));
    logical.clear();
  }
  if (!stream.eof() || !logical.empty())
  {
    Warn("Incomplete input " + p_path.string());
  }
  return lines;
}

// Only reconstruct parser options. Never pass through a driver, response file,
// plugin, output option, or arbitrary command from a repository.
Strings Reader::Flags(const Strings &p_args)
{
  Strings flags;
  for (size_t i = 0; i < p_args.size(); ++i)
  {
    const Ref arg = p_args[i];
    if (arg == "-I" || arg == "-isystem" || arg == "-iquote" || arg == "-D" || arg == "-U" ||
        arg == "-include" || arg == "-imacros" || arg == "-x")
    {
      if (i + 1 == p_args.size() || p_args[i + 1].empty() || p_args[i + 1].starts_with("-") ||
          p_args[i + 1].starts_with("@"))
      {
        Warn("Missing or unsupported operand for " + arg.str());
        continue;
      }
      flags.push_back(arg.str());
      flags.push_back(p_args[++i]);
    }
    else if (arg.starts_with("-I") || arg.starts_with("-D") || arg.starts_with("-U") ||
             arg.starts_with("-isystem") || arg.starts_with("-iquote") ||
             arg.starts_with("-std=") || arg == "-pthread" || arg == "-fno-exceptions" ||
             arg == "-fno-rtti" || arg == "-fPIC" || arg == "-fopenmp" ||
             arg.starts_with("-stdlib="))
    {
      flags.push_back(arg.str());
    }
    else if (arg == "-o" || arg == "-MF" || arg == "-MT" || arg == "-MQ" || arg == "-MJ")
    {
      ++i;
    }
    else if (arg.starts_with("@") || arg.starts_with("-X") || arg.starts_with("-fplugin") ||
             arg.starts_with("-m") || arg.starts_with("--sysroot") || arg.starts_with("-target") ||
             arg.starts_with("--target") || arg.starts_with("-include") ||
             arg.starts_with("-fmodule"))
    {
      Warn("Unsupported project option " + arg.str());
    }
  }
  return flags;
}

std::string Reader::Wildcard(Ref p_pattern)
{
  const Path glob(p_pattern.trim().str());
  const auto pattern = glob.filename().string();
  auto matcher = llvm::GlobPattern::create(pattern);
  if (!matcher)
  {
    Warn(llvm::toString(matcher.takeError()));
    return {};
  }
  std::error_code error;
  Strings names;
  fs::directory_iterator it(base_ / glob.parent_path(), error);
  for (; !error && it != fs::directory_iterator{}; it.increment(error))
  {
    if (++expanded_ > 100000)
    {
      Warn("Wildcard expansion limit reached");
      return {};
    }
    const auto name = it->path().filename().string();
    if (matcher->match(name) && Regular(it->path()))
    {
      names.push_back((glob.parent_path() / name).string());
    }
  }
  if (error || names.empty())
  {
    Warn("Unresolved wildcard " + glob.string());
  }
  std::ranges::sort(names);
  std::string result;
  for (const auto &name : names)
  {
    result += " " + name;
  }
  return result;
}
const char *EnvironmentPath(const std::string &p_name)
{
  if (p_name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") !=
          std::string::npos ||
      !(p_name.ends_with("_ROOT") || p_name.ends_with("_DIR") || p_name.ends_with("_HOME")))
  {
    return nullptr;
  }
  return std::getenv(p_name.c_str());
}

std::string Reader::Expand(Ref p_text, unsigned p_depth)
{
  std::string out;
  while (!p_text.empty())
  {
    if (p_depth > 24 || ++expanded_ > 100000 || out.size() > 65536)
    {
      Warn("Variable expansion limit reached");
      return {};
    }
    auto [head, tail] = p_text.split('$');
    out += head.str();
    if (tail.empty())
    {
      break;
    }
    if (tail.front() != '(' && tail.front() != '{')
    {
      Warn("Unsupported variable expression $" + tail.take_front(64).str());
      return {};
    }
    const size_t end = tail.find(tail.front() == '(' ? ')' : '}');
    if (end == Ref::npos)
    {
      Warn("Unterminated variable expression");
      return {};
    }
    const auto key = tail.slice(1, end).str();
    if (key.starts_with("wildcard ") && !key.contains('$'))
    {
      out += Wildcard(Ref(key).drop_front(9));
    }
    else if (const auto var = vars_.find(key); var != vars_.end())
    {
      out += Expand(var->second, p_depth + 1);
    }
    else if (const auto *path = EnvironmentPath(key))
    {
      out += path;
    }
    else
    {
      Warn("Unresolved variable or expression " + key);
      return {};
    }
    p_text = tail.drop_front(end + 1);
  }
  return out;
}

void Reader::MakeFile(const Path &p_file, unsigned p_depth)
{
  if (p_depth > 24 || visited_.size() >= 256 || !visited_.insert(p_file).second)
  {
    Warn("Repeated include or include limit at " + p_file.string());
    return;
  }
  unsigned conditional = 0;
  for (const auto &row : Lines(p_file, '\\'))
  {
    if (row.starts_with('\t'))
    {
      continue;
    }
    auto line = Ref(row).split('#').first.trim();
    if (line.empty())
    {
      continue;
    }
    if (line.starts_with("ifeq") || line.starts_with("ifneq") || line.starts_with("ifdef") ||
        line.starts_with("ifndef"))
    {
      ++conditional;
      Warn("Skipped conditional in " + p_file.string());
    }
    if (conditional)
    {
      if (line == "endif")
      {
        --conditional;
      }
      continue;
    }
    const bool optional = line.consume_front("-include ");
    if (optional || line.consume_front("include "))
    {
      for (const auto &name : Words(Expand(line)))
      {
        const auto path = base_ / name;
        if (!optional || Regular(path))
        {
          MakeFile(path, p_depth + 1);
        }
      }
      continue;
    }
    line.consume_front("export ");
    auto [left, right] = line.split('=');
    if (left != line && !left.trim().empty())
    {
      left = left.trim();
      const char op = left.back();
      if (op == ':' || op == '?' || op == '+')
      {
        left = left.drop_back().trim();
      }
      if (left.empty() || left.contains(' ') || left.contains(':') || left.contains('$'))
      {
        Warn("Skipped Make assignment in " + p_file.string());
        continue;
      }
      const auto name = left.str();
      if (op == '?' && (vars_.contains(name) || EnvironmentPath(name)))
      {
        continue;
      }
      if (op == '+')
      {
        vars_[name] +=
            " " + (immediate_.contains(name) ? Expand(right.trim()) : right.trim().str());
      }
      else
      {
        if (op == ':')
        {
          immediate_.insert(name);
          vars_[name] = Expand(right.trim());
        }
        else
        {
          immediate_.erase(name);
          vars_[name] = right.trim().str();
        }
      }
    }
    else if (line.contains(':'))
    {
      rules_.push_back(line.split(':').second.split(';').first.str());
    }
    else if (line.contains('$') || line.contains('='))
    {
      Warn("Skipped Make expression in " + p_file.string());
    }
  }
}
void Reader::MakeSources(const std::string &p_module, const std::string &p_sources)
{
  for (const auto &word : Words(Expand(p_sources)))
  {
    Path file = base_ / word;
    if (file.extension() == ".o")
    {
      for (const auto *ext : {".cpp", ".cc", ".cxx", ".c", ".C"})
      {
        if (Regular(Path(file).replace_extension(ext)))
        {
          file.replace_extension(ext);
          break;
        }
      }
      if (file.extension() == ".o")
      {
        Warn("Unresolved object " + word);
        continue;
      }
    }
    if (!Source(file))
    {
      continue;
    }
    Strings args;
    for (const auto &prefix : {std::string{}, p_module + "_"})
    {
      for (const auto *key :
           {"CPPFLAGS", file.extension() == ".c" ? "CFLAGS" : "CXXFLAGS", "INCLUDES", "DEFINES"})
      {
        if (const auto it = vars_.find(prefix + key); it != vars_.end())
        {
          Append(args, Words(Expand(it->second)));
        }
      }
    }
    const auto combined = file.extension() == ".c" ? "ALL_CFLAGS" : "ALL_CXXFLAGS";
    if (vars_.contains(combined))
    {
      Append(args, Words(Expand(vars_.at(combined))));
    }
    inputs_.push_back({file, base_, p_module, std::move(args)});
  }
}
void Reader::Make(const Path &p_path)
{
  vars_["CURDIR"] = base_.string();

  MakeFile(p_path, 0);
  for (const auto *key : {"CFLAGS", "CPPFLAGS", "CXXFLAGS"})
  {
    vars_.try_emplace(key, "");
  }
  const auto name =
      vars_.contains("MODULE") ? Expand(vars_.at("MODULE")) : base_.filename().string();
  for (const auto &[key, value] : vars_)
  {
    for (const auto *suffix : {"CXX_SOURCES", "CXX_SRCS", "CPP_SOURCES", "CPP_SRCS", "C_SOURCES",
                               "SRCS", "SOURCES", "SRC", "CSRC"})
    {
      if (key == suffix)
      {
        MakeSources(name, value);
        break;
      }
      if (key.ends_with(std::string("_") + suffix))
      {
        MakeSources(key.substr(0, key.size() - Ref(suffix).size() - 1), value);
        break;
      }
    }
  }
  if (inputs_.empty())
  {
    for (const auto &rule : rules_)
    {
      MakeSources(name, rule);
    }
  }
  if (inputs_.empty())
  {
    Warn("No explicit Make sources resolved, scanning the source tree");
    Strings args;
    for (const auto *key : {"CPPFLAGS", "CXXFLAGS", "INCLUDES", "DEFINES"})
    {
      if (vars_.contains(key))
      {
        Append(args, Words(Expand(vars_.at(key))));
      }
    }
    Tree(args);
  }
}

std::set<std::string> Reader::Modules(const std::string &p_name)
{
  if (p_name.empty())
  {
    return {};
  }
  std::set<std::string> available, selected;
  for (const auto &input : inputs_)
  {
    available.insert(input.module_);
  }
  Strings pending{p_name};
  while (!pending.empty())
  {
    const auto name = std::move(pending.back());
    pending.pop_back();
    if (!selected.insert(name).second)
    {
      continue;
    }
    if (!available.contains(name))
    {
      Warn("No sources for module " + name);
      continue;
    }
    if (const auto it = vars_.find(name + "_DEPS"); it != vars_.end())
    {
      Append(pending, Words(Expand(it->second)));
    }
  }
  return selected;
}

// Compile features set a minimum. C90, C99 and C++98 precede the two-digit 2000s.
void RequireStandard(std::string &p_current, const std::string &p_requested)
{
  static const Strings order{"90", "98", "99", "11", "14", "17", "20", "23", "26"};
  if (p_current.empty() ||
      std::ranges::find(order, p_requested) > std::ranges::find(order, p_current))
  {
    p_current = p_requested;
  }
}

void Reader::CMake(const Path &p_path)
{
  vars_["CMAKE_CURRENT_SOURCE_DIR"] = vars_["CMAKE_SOURCE_DIR"] = base_.string();
  vars_["PROJECT_SOURCE_DIR"] = base_.string();
  std::map<std::string, Strings> sources, flags, includePaths;
  Strings directoryOptions, directoryIncludes;
  Variables cStandards, cxxStandards;
  std::string statement;
  unsigned conditional = 0;
  for (const auto &row : Lines(p_path, 0))
  {
    const auto line = Ref(row).split('#').first.trim();
    if (line.empty())
    {
      continue;
    }
    statement += " " + line.str();
    if (!line.ends_with(")"))
    {
      continue;
    }
    const auto [cmd, rest] = Ref(statement).trim().split('(');
    const auto op = cmd.trim().lower();
    if (rest.empty())
    {
      statement.clear();
      continue;
    }
    std::string body = rest.drop_back().str();
    statement.clear();
    if (op == "if" || op == "function" || op == "macro" || op == "foreach" || op == "while")
    {
      ++conditional;
      continue;
    }
    if (op == "endif" || op == "endfunction" || op == "endmacro" || op == "endforeach" ||
        op == "endwhile")
    {
      if (conditional)
      {
        --conditional;
      }
      continue;
    }
    const bool create = op == "add_library" || op == "add_executable" || op == "target_sources";
    const bool includes = op == "include_directories" || op == "target_include_directories";
    const bool definitions = op == "add_compile_definitions" || op == "target_compile_definitions";
    if (op == "add_subdirectory" || op == "execute_process" || op == "configure_file" ||
        (op == "file" && Ref(body).starts_with("GLOB")))
    {
      Warn("Unexpanded CMake command " + op);
    }
    if (!create && !includes && !definitions && op != "set" && op != "project" &&
        op != "target_compile_features" && op != "add_compile_options" &&
        op != "target_compile_options" && op != "add_definitions")
    {
      continue;
    }
    if (conditional)
    {
      Warn("Skipped conditional or deferred CMake command " + op);
      continue;
    }
    std::replace(body.begin(), body.end(), ';', ' ');
    auto words = Words(body);
    if (words.empty())
    {
      continue;
    }
    const auto target = Expand(words.front());
    if (op == "project")
    {
      vars_["PROJECT_NAME"] = target;
      continue;
    }
    if (op == "set")
    {
      std::string value;
      for (size_t i = 1; i < words.size(); ++i)
      {
        value += " " + Expand(words[i]);
      }
      // CMake evaluates the right hand side before replacing the previous binding.
      vars_[target] = Ref(value).trim().str();
      continue;
    }
    if (op == "add_library" || op == "add_executable")
    {
      // Directory compile options initialize targets only at creation time.
      flags[target] = directoryOptions;
      includePaths[target] = directoryIncludes;
      for (const auto &lang : {std::string("C"), std::string("CXX")})
      {
        auto &level = lang == "C" ? cStandards[target] : cxxStandards[target];
        const auto prefix = "CMAKE_" + lang;
        const auto standard = vars_.find(prefix + "_STANDARD");
        if (standard != vars_.end() && !standard->second.empty())
        {
          RequireStandard(level, standard->second);
        }
      }
    }
    if (words.size() > 1 && (words[1] == "ALIAS" || words[1] == "IMPORTED"))
    {
      continue;
    }
    const bool scoped = create || op.starts_with("target_");
    Strings paths;
    bool modifiers = includes, system = false, prepend = false;
    bool interface = false;
    for (size_t i = scoped ? 1 : 0; i < words.size(); ++i)
    {
      auto token = Ref(words[i]);
      if (token == "INTERFACE" || token == "PUBLIC" || token == "PRIVATE")
      {
        modifiers = false;
        interface = token == "INTERFACE";
        continue;
      }
      if (interface || token.starts_with("$<INSTALL_INTERFACE:"))
      {
        continue;
      }
      if (token.consume_front("$<BUILD_INTERFACE:") && token.ends_with(">"))
      {
        token = token.drop_back();
      }
      if (token.contains("$<"))
      {
        Warn("Unresolved CMake generator expression in " + target);
        continue;
      }
      const auto expanded = Expand(token);
      const auto items =
          token.starts_with("${") && token.ends_with("}") ? Words(expanded) : Strings{expanded};
      for (const auto &item : items)
      {
        if (item.empty())
        {
          continue;
        }
        auto &args = flags[scoped ? target : ""];
        if (create)
        {
          if (Source(item))
          {
            sources[target].push_back(item);
          }
        }
        else if (includes)
        {
          // Modifier position is determined after expanding CMake variables.
          if (modifiers && item == "SYSTEM")
          {
            system = true;
            continue;
          }
          if (modifiers && (item == "BEFORE" || item == "AFTER"))
          {
            prepend = item == "BEFORE";
            continue;
          }
          modifiers = false;
          if (scoped && (item == "INTERFACE" || item == "PUBLIC" || item == "PRIVATE"))
          {
            interface = item == "INTERFACE";
            continue;
          }
          if (interface)
          {
            continue;
          }
          if (system)
          {
            paths.push_back("-isystem");
            paths.push_back(item);
          }
          else
          {
            paths.push_back("-I" + item);
          }
        }
        else if (op == "add_compile_options")
        {
          directoryOptions.push_back(item);
        }
        else if (definitions)
        {
          args.push_back(item.starts_with("-D") ? item : "-D" + item);
        }
        else if (item.starts_with("cxx_std_"))
        {
          RequireStandard(cxxStandards[target], item.substr(8));
        }
        else if (item.starts_with("c_std_"))
        {
          RequireStandard(cStandards[target], item.substr(6));
        }
        else
        {
          args.push_back(item);
        }
      }
    }
    if (includes)
    {
      const auto insert = [&](Strings &p_dest)
      { p_dest.insert(prepend ? p_dest.begin() : p_dest.end(), paths.begin(), paths.end()); };
      if (scoped)
      {
        insert(includePaths[target]);
      }
      else
      {
        insert(directoryIncludes);
        for (auto &[name, existing] : includePaths)
        {
          insert(existing);
        }
      }
    }
  }
  for (const auto &[target, files] : sources)
  {
    for (const auto &file : files)
    {
      const bool c = Path(file).extension() == ".c";
      auto args = Words(vars_[c ? "CMAKE_C_FLAGS" : "CMAKE_CXX_FLAGS"]);
      const auto &level = c ? cStandards[target] : cxxStandards[target];
      if (!level.empty())
      {
        args.push_back(std::string(c ? "-std=c" : "-std=c++") + level);
      }
      Append(args, includePaths[target]);
      Append(args, flags[""]);
      Append(args, flags[target]);
      inputs_.push_back({base_ / file, base_, target, std::move(args)});
    }
  }
}

bool FlagBinding(Ref p_key)
{
  const auto name = p_key.lower();
  return name == "flags" || name == "defines" || name == "includes" || name == "args" ||
         name == "cflags" || name == "cxxflags" || name == "cppflags";
}

// Read references in command order. No command text is used as a driver argument.
Strings NinjaOrder(Ref p_command)
{
  Strings order;
  for (const auto &word : Words(p_command))
  {
    auto key = Ref(word);
    if (!key.consume_front("$"))
    {
      continue;
    }
    if (key.consume_front("{"))
    {
      key.consume_back("}");
    }
    if (FlagBinding(key))
    {
      order.push_back(key.str());
    }
  }
  return order;
}

struct Bindings
{
  Variables values_;
  Strings order_;
  void Set(Ref p_line)
  {
    const auto [key, value] = p_line.split('=');
    const auto name = key.trim().str();
    if (p_line.contains('=') && FlagBinding(name))
    {
      if (!values_.contains(name))
      {
        order_.push_back(name);
      }
      values_[name] = value.trim().str();
    }
  }
};
void Reader::Ninja(const Path &p_path)
{
  std::optional<Input> edge;
  Bindings common, local;
  std::map<std::string, Strings> orders;
  std::string rule;
  const auto flush = [&]()
  {
    if (!edge)
    {
      return;
    }
    const auto found = orders.find(rule);
    const bool known = found != orders.end();
    if (!known)
    {
      Warn("Inferred Ninja flag order for unknown rule " + rule);
    }
    else if (found->second.empty() && !local.order_.empty())
    {
      Warn("Inferred Ninja flag order unavailable for " + rule +
           ", ignoring unreferenced bindings");
    }
    for (const auto &key : known ? found->second : local.order_)
    {
      if (const auto it = local.values_.find(key); it != local.values_.end())
      {
        Append(edge->args_, Words(Expand(it->second)));
      }
    }
    inputs_.push_back(std::move(*edge));
    edge.reset();
  };
  const auto readRule = [&](Ref line)
  {
    if (line.consume_front("rule "))
    {
      rule = line.trim().str();
    }
    else if (!rule.empty() && line.starts_with("command"))
    {
      orders[rule] = NinjaOrder(line.split('=').second);
      if (line.contains(" -D") || line.contains(" -I") || line.contains(" -std="))
      {
        Warn("Ninja rule-local flags require a compilation database");
      }
    }
  };
  for (const auto &row : Lines(p_path, '$'))
  {
    auto line = Ref(row).trim();
    if (line.empty() || line.starts_with("#"))
    {
      continue;
    }
    if (row.front() == ' ' || row.front() == '\t')
    {
      if (edge)
      {
        local.Set(line);
      }
      else
      {
        readRule(line);
      }
      continue;
    }
    flush();
    rule.clear();
    if (line.consume_front("include "))
    {
      for (const auto &entry : Lines(base_ / line.trim().str(), '$'))
      {
        if (entry.starts_with("build ") || entry.starts_with("include ") ||
            entry.starts_with("subninja "))
        {
          Warn("Skipped included Ninja graph");
        }
        if (!entry.empty() && entry.front() != ' ' && entry.front() != '\t')
        {
          common.Set(entry);
        }
        readRule(Ref(entry).trim());
      }
      rule.clear();
      continue;
    }
    if (line.starts_with("subninja "))
    {
      Warn("Skipped Ninja subgraph");
    }
    if (!line.consume_front("build "))
    {
      readRule(line);
      common.Set(line);
      continue;
    }
    const auto [out, in] = line.split(": ");
    if (!out.ends_with(".o") && !out.ends_with(".obj"))
    {
      continue;
    }
    const auto parts = Words(in);
    if (parts.size() < 2 || !Source(parts[1]) || parts[1].contains('$'))
    {
      Warn("Unresolved Ninja input for " + out.str());
      continue;
    }
    local = common;
    rule = parts.front();
    edge = Input{base_ / parts[1], base_, Module(out), {}};
  }
  flush();
}
void Reader::Database(const Path &p_path)
{
  std::string error;
  auto db = JSONCompilationDatabase::loadFromFile(p_path.string(), error,
                                                  JSONCommandLineSyntax::AutoDetect);
  if (!db)
  {
    Warn("Invalid compilation database " + error);
    return;
  }
  for (auto &cmd : db->getAllCompileCommands())
  {
    if (!Source(cmd.Filename))
    {
      continue;
    }
    auto name = Module(cmd.Output);
    if (name.empty())
    {
      for (size_t i = 1; i < cmd.CommandLine.size(); ++i)
      {
        if (cmd.CommandLine[i - 1] == "-o")
        {
          name = Module(cmd.CommandLine[i]);
        }
      }
    }
    Path dir = base_ / cmd.Directory;
    inputs_.push_back({dir / cmd.Filename, dir, name, std::move(cmd.CommandLine)});
  }
}
void Reader::Tree(const Strings &p_flags)
{
  std::error_code err;
  fs::recursive_directory_iterator it(base_, err);
  for (size_t count = 0; !err && it != fs::recursive_directory_iterator{}; it.increment(err))
  {
    if (++count > 100000)
    {
      Warn("Source tree traversal limit");
      break;
    }
    const auto leaf = it->path().filename().string();
    if (leaf.starts_with(".") || leaf == "build" || leaf.starts_with("cmake-build-") ||
        leaf == "CMakeFiles" || leaf == "node_modules")
    {
      it.disable_recursion_pending();
      continue;
    }
    if (Source(it->path()) && Regular(it->path()))
    {
      const auto folder = it->path().parent_path();
      const auto module = folder == base_ ? "." : folder.lexically_relative(base_).generic_string();
      inputs_.push_back({it->path(), base_, module, p_flags});
    }
  }
  if (err)
  {
    Warn(err.message());
  }
}
} // namespace

bool Project::Discover(const ProjectOptions &p_options)
{
  const auto &[p_root, p_makefile, p_module, before, after] = p_options;
  std::error_code error;
  auto root = fs::absolute(p_root.empty() ? "." : p_root, error);
  if (error)
  {
    llvm::errs() << error.message() << "\n";
    return false;
  }
  while (root.has_relative_path() && (root.filename() == "." || root.filename().empty()))
  {
    root = root.parent_path();
  }
  Path file;
  if (!p_makefile.empty())
  {
    file = root / p_makefile;
    if (p_root.empty())
    {
      root = file.parent_path();
    }
  }
  else if (Regular(root))
  {
    file = root;
    root = file.parent_path();
  }
  else
  {
    for (const auto *candidate :
         {"compile_commands.json", "build/compile_commands.json", "compile_flags.txt",
          "build.ninja", "build/build.ninja", "CMakeLists.txt", "GNUmakefile", "makefile",
          "Makefile", "modules.mk"})
    {
      if (Regular(root / candidate))
      {
        file = root / candidate;
        break;
      }
    }
  }
  const auto name = file.filename().string();
  file_ = file.string();
  Reader reader((name == "build.ninja" || name == "compile_commands.json") ? file.parent_path()
                                                                           : root);
  if (!Regular(file))
  {
    reader.Warn("No readable build metadata in " + root.string());
  }
  else if (name == "compile_commands.json")
  {
    system_ = "database";
    reader.Database(file);
  }
  else if (name == "compile_flags.txt")
  {
    system_ = "flags";
    reader.Tree(reader.Lines(file, 0));
  }
  else if (name == "build.ninja")
  {
    system_ = "ninja";
    reader.Ninja(file);
  }
  else if (name == "CMakeLists.txt")
  {
    system_ = "cmake";
    reader.CMake(file);
  }
  else if (!p_makefile.empty() || name == "Makefile" || name == "makefile" ||
           name == "GNUmakefile" || file.extension() == ".mk")
  {
    system_ = "make";
    reader.Make(file);
  }
  else
  {
    reader.Warn("Unknown project format " + file_);
  }
  const auto selected = reader.Modules(p_module);
  for (auto &input : reader.inputs_)
  {
    if (!selected.empty() && !selected.contains(input.module_))
    {
      continue;
    }
    const auto path = input.file_.string();
    if (!Regular(input.file_))
    {
      reader.Warn("Unavailable source " + path);
      continue;
    }
    auto flags = reader.Flags(before);
    Append(flags, reader.Flags(input.args_));
    Append(flags, reader.Flags(after));
    flags.insert(flags.begin(), input.file_.extension() == ".c" ? "clang" : "clang++");
    flags.push_back(path);
    CompileCommand cmd(input.directory_.string(), path, std::move(flags), "");
    auto [it, added] = commands_.try_emplace(path, std::move(cmd));
    if (!added && it->second != cmd)
    {
      reader.Warn("Multiple configurations for " + path + ", using the first");
    }
    if (added)
    {
      modules_[path] = input.module_;
    }
  }
  if (commands_.empty())
  {
    reader.Warn(p_module.empty() ? "No C or C++ inputs discovered"
                                 : "No sources for module " + p_module);
  }
  warnings_ = std::move(reader.warnings_);
  for (const auto &warning : warnings_)
  {
    llvm::errs() << "cppcatch: " << warning << "\n";
  }
  return !commands_.empty();
}

std::vector<std::string> Project::getAllFiles() const
{
  Strings files;
  for (const auto &[path, cmd] : commands_)
  {
    files.push_back(path);
  }
  return files;
}
std::vector<CompileCommand> Project::getCompileCommands(llvm::StringRef p_file) const
{
  if (const auto it = commands_.find(p_file.str()); it != commands_.end())
  {
    return {it->second};
  }
  return {};
}
llvm::json::Object Project::Describe(bool p_details) const
{
  llvm::json::Array warnings;
  for (const auto &warning : warnings_)
  {
    warnings.push_back(warning);
  }
  llvm::json::Object result{{"system", system_},
                            {"metadata", file_},
                            {"source_count", commands_.size()},
                            {"warnings", std::move(warnings)},
                            {"incomplete", Incomplete()}};
  if (p_details)
  {
    llvm::json::Array files;
    for (const auto &[path, cmd] : commands_)
    {
      llvm::json::Array flags;
      for (size_t i = 1; i + 1 < cmd.CommandLine.size(); ++i)
      {
        flags.push_back(cmd.CommandLine[i]);
      }
      files.push_back(llvm::json::Object{{"file", path},
                                         {"directory", cmd.Directory},
                                         {"module", modules_.at(path)},
                                         {"flags", std::move(flags)}});
    }
    result["files"] = std::move(files);
  }
  return result;
}
} // namespace cppcatch
