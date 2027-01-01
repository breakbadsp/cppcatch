#include "evidence.hpp"
#include <algorithm>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/ExprCXX.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Serialization/ASTReader.h>
#include <format>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SHA256.h>

namespace cppcatch
{
namespace
{
using namespace clang;
using llvm::json::Array;
using llvm::json::Object;
constexpr size_t kObservationLimit = 32;
constexpr size_t kAccessLimit = 64;
constexpr size_t kSyntaxLimit = 8192;

Location DefinitionSite(llvm::StringRef p_focus)
{
  auto [file, suffix] = p_focus.rsplit(':');
  Location site{};
  if (file.empty() || suffix.getAsInteger(10, site.line_) || !site.line_)
  {
    return {};
  }
  const auto [prefix, line] = file.rsplit(':');
  unsigned number{};
  if (!prefix.empty() && !line.getAsInteger(10, number))
  {
    site.column_ = site.line_;
    site.line_ = number;
    file = prefix;
  }
  llvm::SmallString<256> path(file);
  if (llvm::sys::fs::make_absolute(path))
  {
    return {};
  }
  llvm::sys::path::remove_dots(path, true);
  site.file_ = path.str().str();
  return site;
}

std::string Digest(llvm::StringRef p_bytes)
{
  llvm::SHA256 hash;
  hash.update(p_bytes);
  return llvm::toHex(hash.final(), true);
}
std::string Label(std::map<int, std::string> &p_labels, int p_id, char p_prefix)
{
  return p_labels.try_emplace(p_id, std::format("{}{}", p_prefix, p_labels.size() + 1))
      .first->second;
}
std::string CaptureKind(const LambdaCapture &p_capture)
{
  if (p_capture.capturesThis())
  {
    return p_capture.getCaptureKind() == LCK_StarThis ? "object_copy" : "this_pointer";
  }
  if (!p_capture.capturesVariable())
  {
    return "unknown";
  }
  if (p_capture.getCaptureKind() == LCK_ByRef)
  {
    return "reference";
  }
  const auto type = p_capture.getCapturedVar()->getType().getNonReferenceType();
  if (type->isPointerType())
  {
    return "pointer_copy";
  }
  if (const auto *record = type->getAsCXXRecordDecl();
      record && record->isInStdNamespace() && record->getIdentifier())
  {
    const auto name = record->getName();
    if (name == "shared_ptr" || name == "weak_ptr" || name == "unique_ptr")
    {
      return name.str();
    }
    if (name == "basic_string_view" || name == "span")
    {
      return "view_copy";
    }
  }
  return type->isArithmeticType() || type->isEnumeralType() ? "scalar_copy" : "object_copy";
}
bool PointerElements(const CXXMethodDecl &p_method)
{
  const auto *record = dyn_cast<ClassTemplateSpecializationDecl>(p_method.getParent());
  if (!record || !record->isInStdNamespace() || !record->getIdentifier())
  {
    return false;
  }
  const auto name = record->getName();
  if (p_method.getIdentifier())
  {
    const auto method = p_method.getName();
    if (method == "empty" || method == "size" || method == "capacity" || method == "max_size")
    {
      return false;
    }
  }
  const auto &args = record->getTemplateArgs();
  const bool mapped = name == "map" || name == "unordered_map";
  const unsigned element = mapped ? 1 : 0;
  return (mapped || name == "vector" || name == "deque" || name == "queue" || name == "list" ||
          name == "set" || name == "unordered_set") &&
         args.size() > element && args[element].getKind() == TemplateArgument::Type &&
         args[element].getAsType()->isPointerType();
}
const LambdaExpr *Callback(const Expr *p_arg)
{
  for (unsigned depth = 0; p_arg && depth < 8; ++depth)
  {
    const auto *expr = p_arg->IgnoreParenImpCasts()->IgnoreImplicit();
    if (const auto *ctor = dyn_cast<CXXConstructExpr>(expr); ctor && ctor->getNumArgs() == 1)
    {
      p_arg = ctor->getArg(0);
    }
    else if (const auto *cast = dyn_cast<CXXFunctionalCastExpr>(expr))
    {
      p_arg = cast->getSubExpr();
    }
    else
    {
      return dyn_cast<LambdaExpr>(expr);
    }
  }
  return nullptr;
}
} // namespace

std::string Evidence::Absolute(const SourceManager &p_sources, llvm::StringRef p_name)
{
  llvm::SmallString<256> path(p_name);
  p_sources.getFileManager().makeAbsolutePath(path);
  llvm::sys::path::remove_dots(path, true);
  return path.str().str();
}

void Evidence::IndexFiles()
{
  for (const auto &[file, hash] : files_)
  {
    file_ids_.emplace(file, file_ids_.size());
  }
}

void Evidence::Arguments(const std::vector<std::string> &p_args)
{
  std::string command;
  for (const auto &arg : p_args)
  {
    command.append(arg).push_back('\0');
  }
  arguments_.push_back(Digest(command));
}
void Evidence::Input(llvm::StringRef p_path, llvm::StringRef p_bytes)
{
  if (!llvm::sys::path::is_absolute(p_path))
  {
    incomplete_ = true;
    return;
  }
  const auto digest = Digest(p_bytes);
  const auto [it, inserted] = files_.try_emplace(p_path.str(), digest);
  incomplete_ |= !inserted && it->second != digest;
}
void Evidence::Inputs(CompilerInstance &p_compiler)
{
  const auto &sources = p_compiler.getSourceManager();
  for (unsigned i = 1; i < sources.local_sloc_entry_size(); ++i)
  {
    const auto &entry = sources.getLocalSLocEntry(i);
    if (!entry.isFile() || SrcMgr::isSystem(entry.getFile().getFileCharacteristic()))
    {
      continue;
    }
    const auto &cache = entry.getFile().getContentCache();
    if (cache.OrigEntry)
    {
      if (const auto bytes = cache.getBufferDataIfLoaded())
      {
        Input(Absolute(sources, cache.OrigEntry->getName()), *bytes);
      }
      else
      {
        incomplete_ = true;
      }
    }
  }
  if (const auto reader = p_compiler.getASTReader())
  {
    for (const auto &unit : reader->getModuleManager())
    {
      if (unit.Buffer)
      {
        Input(Absolute(sources, unit.Buffer->getBufferIdentifier()), unit.Buffer->getBuffer());
      }
      else
      {
        incomplete_ = true;
      }
    }
  }
}
std::string Evidence::Site(const Location &p_at) const
{
  const auto it = file_ids_.find(p_at.file_);
  if (it != file_ids_.end())
  {
    return std::format("@{}:{}:{}", it->second, p_at.line_, p_at.column_);
  }
  return std::format("{}:{}:{}", p_at.file_, p_at.line_, p_at.column_);
}

// Syntax can survive unsupported lowering. Keep it separate from executed paths.
void Evidence::Observe(int p_id, const FunctionDecl &p_fn)
{
  const auto &sources = p_fn.getASTContext().getSourceManager();
  auto &out = observations_[p_id];
  const auto record = [&](SourceLocation p_at, Object p_item)
  {
    const auto loc = sources.getPresumedLoc(p_at);
    if (!loc.isValid() || out.size() >= kObservationLimit)
    {
      truncated_.insert(p_id);
      return;
    }
    out.emplace_back(Location{Absolute(sources, loc.getFilename()), loc.getLine(), loc.getColumn()},
                     std::move(p_item));
  };
  const auto store = [&](const ValueDecl &p_field, const Expr &p_expr, SourceLocation p_at)
  {
    const auto *source = dyn_cast<DeclRefExpr>(p_expr.IgnoreParenImpCasts());
    if (p_field.getType()->isPointerType() && source)
    {
      record(p_at, Object{{"kind", "pointer_field_store"},
                          {"field", p_field.getQualifiedNameAsString()},
                          {"symbol", source->getDecl()->getNameAsString()},
                          {"unknown", "Check transfer versus borrow on each return path"}});
    }
  };
  std::vector<const Stmt *> work;
  if (const auto *body = p_fn.getBody())
  {
    work.push_back(body);
  }
  if (const auto *ctor = dyn_cast<CXXConstructorDecl>(&p_fn))
  {
    for (const auto *init : ctor->inits())
    {
      if (work.size() >= kSyntaxLimit)
      {
        truncated_.insert(p_id);
        break;
      }
      if (const auto *expr = init->getInit())
      {
        work.push_back(expr);
        if (init->isMemberInitializer())
        {
          store(*init->getMember(), *expr, init->getSourceLocation());
        }
      }
    }
  }
  std::map<const LambdaExpr *, std::string> sinks;
  std::map<const Expr *, const CXXDeleteExpr *> releases;
  std::map<const Expr *, const Expr *> writes;
  for (size_t i = 0; i < work.size(); ++i)
  {
    const auto *stmt = work[i];
    if (const auto *lambda = dyn_cast<LambdaExpr>(stmt))
    {
      for (const auto &capture : lambda->captures())
      {
        const auto mode = CaptureKind(capture);
        Object item{{"kind", "capture"}, {"mode", mode}};
        if (const auto it = sinks.find(lambda); it != sinks.end())
        {
          item["argument_to"] = it->second;
        }
        if (capture.capturesVariable())
        {
          item["symbol"] = capture.getCapturedVar()->getNameAsString();
        }
        if (mode != "scalar_copy" && mode != "shared_ptr" && mode != "unique_ptr")
        {
          item[sinks.contains(lambda) ? "unknown" : "check"] =
              "If deferred, verify referent lifetime through last use";
        }
        record(capture.getLocation(), std::move(item));
        if (out.size() >= kObservationLimit)
        {
          truncated_.insert(p_id);
          return;
        }
      }
    }
    if (const auto *release = dyn_cast<CXXDeleteExpr>(stmt))
    {
      releases.emplace(release->getArgument()->IgnoreParenImpCasts(), release);
    }
    if (const auto *assign = dyn_cast<BinaryOperator>(stmt);
        assign && assign->getOpcode() == BO_Assign)
    {
      writes.emplace(assign->getLHS()->IgnoreParenImpCasts(), assign->getRHS());
      if (const auto *member = dyn_cast<MemberExpr>(assign->getLHS()->IgnoreParenImpCasts()))
      {
        store(*member->getMemberDecl(), *assign->getRHS(), assign->getExprLoc());
      }
    }
    if (const auto *ctor = dyn_cast<CXXConstructExpr>(stmt))
    {
      for (const auto *arg : ctor->arguments())
      {
        if (const auto *lambda = Callback(arg))
        {
          sinks.try_emplace(lambda, ctor->getConstructor()->getQualifiedNameAsString());
        }
      }
    }
    if (const auto *call = dyn_cast<CallExpr>(stmt))
    {
      const auto *callee = call->getDirectCallee();
      for (const auto *arg : call->arguments())
      {
        if (const auto *lambda = Callback(arg))
        {
          sinks.try_emplace(lambda, callee ? callee->getQualifiedNameAsString() : "indirect");
        }
      }
      const auto *method = dyn_cast_or_null<CXXMethodDecl>(callee);
      if (method && PointerElements(*method))
      {
        Object item{{"kind", "pointer_container_call"},
                    {"operation", method->getQualifiedNameAsString()},
                    {"unknown", "Element ownership and retained aliases"}};
        if (const auto it = releases.find(call); it != releases.end())
        {
          item["result_use"] = it->second->isArrayForm() ? "delete_array" : "delete_scalar";
        }
        const auto write = writes.find(call);
        const auto *value = write != writes.end() ? write->second
                            : call->getNumArgs()  ? call->getArg(call->getNumArgs() - 1)
                                                  : nullptr;
        if (value)
        {
          if (const auto *ref = dyn_cast<DeclRefExpr>(value->IgnoreParenImpCasts());
              ref && ref->getType()->isPointerType())
          {
            item[write != writes.end() ? "assigned_pointer" : "pointer_argument"] =
                ref->getDecl()->getNameAsString();
          }
        }
        const auto *member = dyn_cast<CXXMemberCallExpr>(call);
        const auto *object = member ? member->getImplicitObjectArgument()
                             : isa<CXXOperatorCallExpr>(call) && call->getNumArgs()
                                 ? call->getArg(0)
                                 : nullptr;
        if (object)
        {
          object = object->IgnoreParenImpCasts();
          if (const auto *ref = dyn_cast<DeclRefExpr>(object))
          {
            item["symbol"] = ref->getDecl()->getNameAsString();
          }
          else if (const auto *field = dyn_cast<MemberExpr>(object))
          {
            item["symbol"] = field->getMemberDecl()->getQualifiedNameAsString();
          }
        }
        record(call->getExprLoc(), std::move(item));
      }
    }
    for (const auto *child : stmt->children())
    {
      if (work.size() >= kSyntaxLimit || out.size() >= kObservationLimit)
      {
        truncated_.insert(p_id);
        return;
      }
      if (child)
      {
        work.push_back(child);
      }
    }
  }
}

std::set<int> Evidence::Select(const Program &p_program, const ThreadTraces &p_threads,
                               const std::string &p_focus) const
{
  std::map<int, std::set<int>> callers;
  std::set<int> selected;
  std::vector<int> work;
  const auto site = DefinitionSite(p_focus);
  for (const auto &[id, fn] : p_program)
  {
    const bool symbol = p_focus.starts_with(fn.name_ + "::") &&
                        std::ranges::any_of(fn.names_,
                                            [&](const auto &p_name)
                                            {
                                              return !p_name.second.contains("::") &&
                                                     fn.name_ + "::" + p_name.second == p_focus;
                                            });
    const bool definition = site.line_ && site.line_ == fn.at_.line_ &&
                            site.file_ == fn.at_.file_ &&
                            (!site.column_ || site.column_ == fn.at_.column_);
    if (symbol || fn.name_ == p_focus || definition)
    {
      selected.insert(id);
      work.push_back(id);
    }
    for (const auto &op : fn.code_)
    {
      if (op.op_ == Op::Call)
      {
        callers[op.number_].insert(id);
      }
    }
  }
  for (const auto &[id, trace] : p_threads)
  {
    for (const auto callee : trace.callees_)
    {
      callers[callee].insert(id);
    }
    for (const auto &call : trace.calls_)
    {
      callers[call.function_].insert(id);
    }
  }
  for (size_t i = 0; i < work.size(); ++i)
  {
    for (const auto caller : callers[work[i]])
    {
      if (selected.insert(caller).second)
      {
        work.push_back(caller);
      }
    }
  }
  return selected;
}
void Evidence::Memory(Object &p_root, int p_id, const Report &p_report)
{
  Array paths;
  for (const auto &path : p_report.paths_)
  {
    Array events, guards;
    std::map<int, std::string> objects, groups;
    for (const auto &guard : path.guards_)
    {
      guards.push_back(Object{{"at", Site(guard.at_)}, {"when", guard.text_}});
    }
    for (const auto &event : path.events_)
    {
      Object item{{"at", Site(event.at_)}, {"op", event.action_}};
      if (event.target_)
      {
        item["object"] = Label(objects, event.target_, 'A');
      }
      if (event.group_)
      {
        item["group"] = Label(groups, event.group_, 'G');
      }
      if (!event.symbol_.empty())
      {
        const auto key =
            event.action_ == "unmodeled" || event.action_ == "abandoned" ? "reason" : "symbol";
        item[key] = event.symbol_;
      }
      if (!event.receiver_.empty())
      {
        item["receiver"] = event.receiver_;
      }
      if (!event.aliases_.empty())
      {
        item["alias_slots"] = Array(event.aliases_);
      }
      if (!event.function_.empty() && event.function_ != p_root.getString("name").value_or(""))
      {
        item["in"] = event.function_;
      }
      if (events.empty() || *events.back().getAsObject() != item)
      {
        events.push_back(std::move(item));
      }
    }
    llvm::json::Value row(Object{{"guards", std::move(guards)},
                                 {"events", std::move(events)},
                                 {"truncated", path.truncated_}});
    if (std::find(paths.begin(), paths.end(), row) == paths.end())
    {
      paths.push_back(std::move(row));
    }
  }
  p_root["paths"] = std::move(paths);
  Array observations;
  for (auto &[loc, item] : observations_[p_id])
  {
    item["at"] = Site(loc);
    observations.push_back(std::move(item));
  }
  p_root["observations"] = std::move(observations);
  p_root["truncated"] =
      p_report.truncated_ || truncated_.contains(p_id) ||
      std::ranges::any_of(p_report.paths_, [](const auto &p_path) { return p_path.truncated_; });
}
void Evidence::Threads(Object &p_root, const ThreadTrace &p_trace) const
{
  Array intervals, accesses;
  std::map<int, std::string> objects, locks;
  for (size_t i = 1; i < p_trace.workers_.size() && i <= kAccessLimit; ++i)
  {
    const auto &worker = p_trace.workers_[i];
    Object row{{"worker", i}, {"launch", Site(worker.launch_)}, {"start", worker.start_}};
    if (worker.join_)
    {
      row["end"] = worker.join_;
      row["join"] = Site(worker.join_at_);
    }
    intervals.push_back(std::move(row));
  }
  for (const auto &access : p_trace.accesses_)
  {
    if (accesses.size() >= kAccessLimit)
    {
      break;
    }
    Array held;
    for (const auto id : access.locks_)
    {
      const auto name = p_trace.lock_names_.find(id);
      held.push_back(Label(locks, id, 'L') +
                     (name == p_trace.lock_names_.end() ? "" : "/" + name->second));
    }
    Object item{{"at", Site(access.at_)},  {"object", Label(objects, access.object_, 'D')},
                {"symbol", access.name_},  {"worker", access.worker_},
                {"step", access.step_},    {"op", access.write_ ? "write" : "read"},
                {"locks", std::move(held)}};
    if (access.call_.line_)
    {
      item["call"] = Site(access.call_);
    }
    if (access.insertion_)
    {
      item["may_insert"] = true;
    }
    if (access.conditional_)
    {
      item["conditional"] = true;
    }
    accesses.push_back(std::move(item));
  }
  p_root["truncated"] =
      accesses.size() < p_trace.accesses_.size() || intervals.size() + 1 < p_trace.workers_.size();
  p_root["intervals"] = std::move(intervals);
  p_root["accesses"] = std::move(accesses);
}
void Evidence::Finish(Object &p_report, const std::string &p_focus, bool p_headers)
{
  Array files;
  for (const auto &[path, digest] : files_)
  {
    files.push_back(Object{{"path", path}, {"sha256", digest}});
  }
  std::ranges::sort(arguments_);
  std::string args = p_headers ? "headers" : "sources";
  for (const auto &digest : arguments_)
  {
    args += digest;
  }
  p_report["schema"] = "cppcatch.evidence.v1";
  p_report["focus"] = p_focus;
  Array limits;
  if (const auto *project = p_report.getObject("project");
      project && project->getBoolean("incomplete").value_or(true))
  {
    incomplete_ = true;
    limits.push_back("Incomplete project configuration");
  }
  if (p_report.getArray("missing_headers"))
  {
    incomplete_ = true;
    limits.push_back("Missing headers can change declarations and conditional compilation");
  }
  p_report["provenance"] = Object{{"files", std::move(files)},
                                  {"arguments_sha256", Digest(args)},
                                  {"incomplete", incomplete_ || files_.empty()}};
  if (const auto *roots = p_report.getArray("functions"); !roots || roots->empty())
  {
    limits.push_back("No matching analysis roots");
  }
  p_report["limits"] = std::move(limits);
  p_report["model"] = Array{
      "@N indexes provenance.files. Object/group labels are path-local. Observations are syntax, "
      "paths are bounded model events.",
      "Raw aliases do not establish ownership. Check transfer on each return and deferred use "
      "against all releases.",
      "Missing race entry means no recognized launch. Worker 0 is the parent. Steps are trace "
      "positions, not a schedule.",
      "No general callback, pool or happens-before model. No findings does not prove safety."};
}
} // namespace cppcatch
