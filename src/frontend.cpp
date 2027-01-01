#include "evidence.hpp"
#include "ir.hpp"
#include "library.hpp"
#include "project.hpp"
#include "thread_lowering.hpp"
#include <algorithm>
#include <clang/AST/ASTConsumer.h>
#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/ExprCXX.h>
#include <clang/AST/Mangle.h>
#include <clang/AST/RecordLayout.h>
#include <clang/AST/StmtCXX.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Driver/Driver.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendActions.h>
#include <clang/Lex/PPCallbacks.h>
#include <clang/Lex/Preprocessor.h>
#include <clang/Tooling/CommonOptionsParser.h>
#include <clang/Tooling/Tooling.h>
#include <format>
#include <limits>
#include <llvm/ADT/SmallString.h>
#include <llvm/Option/ArgList.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/raw_ostream.h>
#include <optional>
#include <utility>

namespace cppcatch
{
namespace
{
using namespace clang;
namespace cl = llvm::cl;
cl::OptionCategory category("CppCatch options");
cl::opt<bool> json("json", cl::desc("Emit JSON findings and per-function coverage"),
                   cl::cat(category));
cl::opt<bool>
    evidence("evidence",
             cl::desc("Emit JSON findings, lifetime paths, aliases, race accesses and coverage"),
             cl::cat(category));
cl::opt<std::string> focus("focus", cl::value_desc("selector"),
                           cl::desc("With --evidence, select a function, Function::local or "
                                    "definition file:line and visible callers"),
                           cl::cat(category));
cl::opt<std::string>
    projectPath("project", cl::value_desc("path"),
                cl::desc("Discover project sources and flags without running a build"),
                cl::cat(category));
cl::opt<std::string> makefile("makefile", cl::value_desc("file"),
                              cl::desc("Read a Makefile or modules.mk directly"),
                              cl::cat(category));
cl::opt<std::string> moduleName("module", cl::value_desc("name"),
                                cl::desc("Select a module or target in project mode"),
                                cl::cat(category));
cl::opt<bool> showConfig("show-config",
                         cl::desc("Print discovered files, flags and gaps as JSON, then exit"),
                         cl::cat(category));
cl::extrahelp examples(R"(
Discover compile_commands.json, compile_flags.txt, Ninja, CMake or Make metadata.
  cppcatch --project . --show-config
  cppcatch --makefile modules.mk --module Orders --json
  cppcatch --project . --evidence --focus=Dispatch
Project discovery reads a static subset. Check project warnings for unresolved inputs.

CppCatch parses saved sources without building or running the target. Supply
include paths and defines after -- or use -p for the directory containing
compile_commands.json. Imported modules require existing module files.
  cppcatch app.cpp -- -std=c++20 -Iinclude -DFEATURE=1
  cppcatch --json app.cpp -- -std=c++20
  cppcatch -p build --headers --evidence --focus=Dispatch app.cpp factory.cpp > before.json

Missing headers are skipped. If the remaining source parses, findings are
provisional. The run exits 2 and JSON lists missing_headers. Supply -I paths
or add --extra-arg=-I/path/to/include with -p for a complete parse.

For a coding agent, include the source or patch with the evidence. Follow each
guarded path separately. Check aliases at release, pending callbacks and worker
accesses. Use qualified names or a definition file:line[:column] relative to the
current directory or absolute. Omit --focus for a full review of the inputs.

After editing, rerun with the same files and flags, saving after.json. Compare
trusted reports with cppcatch-evidence-diff before.json after.json (installed)
or python3 tools/evidence_diff.py before.json after.json (source tree).
Inspect incomplete_reasons before treating a missing finding as resolved.

Exit codes for cppcatch
  0  No findings in the selected roots. Check coverage and truncation.
  1  Findings present. The report is still usable.
  2  Missing headers, invocation or parse error, or no match for --focus.
)");
cl::opt<bool> trace("trace", cl::desc("Print path events to stderr"), cl::cat(category));
cl::opt<bool> dump("dump-ir", cl::desc("Print lowered instructions to stderr"), cl::cat(category));
cl::opt<bool> headers("headers", cl::desc("Analyze definitions in project headers"),
                      cl::cat(category));
using ExprPtr = const Expr *;
using StmtPtr = const Stmt *;
Kind Classify(QualType p_type)
{
  if (p_type.isNull())
  {
    return Kind::Plain;
  }
  const auto type = p_type.getNonReferenceType();
  if (type->isPointerType())
  {
    return Kind::Raw;
  }
  const auto *record = type->getAsCXXRecordDecl();
  if (record && record->isInStdNamespace() && record->getIdentifier())
  {
    const auto name = record->getName();
    if (name == "vector")
    {
      return Kind::Vector;
    }
    if (name == "unique_ptr")
    {
      return Kind::Unique;
    }
    if (name == "shared_ptr")
    {
      return Kind::Shared;
    }
    if (name == "weak_ptr")
    {
      return Kind::Weak;
    }
    if (name == "basic_string_view" || name == "span")
    {
      return Kind::Borrow;
    }
    if (name == "basic_string")
    {
      return Kind::String;
    }
  }
  return Kind::Plain;
}
bool IsOwner(Kind p_kind)
{
  return p_kind == Kind::Unique || p_kind == Kind::Shared;
}
Family Deleter(QualType p_type)
{
  const auto *record = p_type.getNonReferenceType()->getAsCXXRecordDecl();
  if (const auto *spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(record))
  {
    const auto &args = spec->getTemplateArgs();
    if (Classify(p_type) == Kind::Unique && args.size() > 1)
    {
      const auto *deleter = args[1].getAsType()->getAsCXXRecordDecl();
      if (!deleter || !deleter->isInStdNamespace() || !deleter->getIdentifier() ||
          deleter->getName() != "default_delete")
      {
        return Family::None;
      }
    }
    if (args.size() && args[0].getKind() == TemplateArgument::Type &&
        args[0].getAsType()->isArrayType())
    {
      return Family::Array;
    }
  }
  return Family::Scalar;
}
ExprPtr Strip(ExprPtr p_expr, bool p_keep_integer_cast = false, bool p_keep_temporary = false)
{
  for (int i = 0; p_expr && i < 64; ++i)
  {
    p_expr = p_expr->IgnoreParens();
    if (const auto *cast = dyn_cast<CastExpr>(p_expr))
    {
      if (cast->getCastKind() == CK_PointerToIntegral ||
          (p_keep_integer_cast &&
           (cast->getCastKind() == CK_IntegralCast || cast->getCastKind() == CK_IntegralToBoolean ||
            cast->getCastKind() == CK_FloatingToIntegral ||
            cast->getCastKind() == CK_FloatingToBoolean ||
            cast->getCastKind() == CK_IntegralToFloating ||
            cast->getCastKind() == CK_FloatingCast)))
      {
        break;
      }
      p_expr = cast->getSubExpr();
    }
    else if (const auto *clean = dyn_cast<ExprWithCleanups>(p_expr))
    {
      p_expr = clean->getSubExpr();
    }
    else if (const auto *temp = dyn_cast<MaterializeTemporaryExpr>(p_expr))
    {
      if (p_keep_temporary)
      {
        break;
      }
      p_expr = temp->getSubExpr();
    }
    else if (const auto *bind = dyn_cast<CXXBindTemporaryExpr>(p_expr))
    {
      p_expr = bind->getSubExpr();
    }
    else if (const auto *def = dyn_cast<CXXDefaultArgExpr>(p_expr))
    {
      p_expr = def->getExpr();
    }
    else
    {
      break;
    }
  }
  return p_expr;
}
struct CaptureParam
{
  const ValueDecl *decl_;
  bool indirect_;
};
struct CallArguments
{
  std::vector<Slot> slots_;
  std::vector<Slot> mutable_pointers_;
  std::vector<Slot> mutable_scalars_;

  void Attach(Instruction &p_op) &&
  {
    p_op.args_ = std::move(slots_);
    p_op.mutable_pointers_ = std::move(mutable_pointers_);
    p_op.mutable_scalars_ = std::move(mutable_scalars_);
  }
};
struct Cleanup
{
  Slot slot_;
  Op op_;
  int callee_{};
};
struct Loop
{
  size_t depth_;
  std::vector<int> breaks_, continues_;
  bool switch_{};
};
// Identifiers shared by every translation unit of one run. A function, global
// or member keeps one number, so a call can reach a body in another source file.
struct Linker
{
  Evidence evidence_;
  const Project *project_{};
  std::set<std::pair<std::string, std::string>> missing_headers_;
  Program program_;
  ThreadTraces threads_;
  std::map<std::string, int> functions_, globals_, fields_;
  int next_function_{1}, next_global_{1};
  int units_{};
  // Names with a body in more than one source file, which happens when the files
  // belong to different programs.
  std::set<int> ambiguous_;
  void Separate();
};
// A file that calls an ambiguous name without defining it could mean any of them.
void Linker::Separate()
{
  for (auto &[id, fn] : program_)
  {
    for (auto &op : fn.code_)
    {
      if (op.op_ == Op::Call && ambiguous_.contains(op.number_) &&
          (!fn.unit_ || program_.at(op.number_).unit_ != fn.unit_))
      {
        op.number_ = 0;
      }
    }
  }
}
// An operation on floating-point numbers. Only what its result depends on is known.
constexpr const char *kReal = "real";
class Lower final
{
public:
  Lower(ASTContext &p_context, Linker &p_linker)
      : context_(&p_context), linker_(&p_linker), names_(p_context), program_(p_linker.program_)
  {
  }
  void Build();

private:
  ASTContext *context_;
  Linker *linker_;
  ASTNameGenerator names_;
  Program &program_;
  int Link(const NamedDecl &p_decl, std::map<std::string, int> &p_known, int &p_next);
  std::map<const FunctionDecl *, int> ids_;
  std::map<const ValueDecl *, Slot> slots_;
  std::map<const Decl *, int> globals_;
  std::map<Slot, Slot> addresses_;
  Slot self_{};
  std::map<Slot, std::vector<Slot>> closures_;
  std::map<const FunctionDecl *, std::vector<CaptureParam>> captures_;
  std::vector<const FunctionDecl *> pending_;
  // Functions of this file, and the ones that got their own identity because
  // another file already defines the name.
  std::vector<int> built_;
  std::map<int, int> moved_;
  bool InitializeWrapper(Slot p_base, const CXXConstructExpr &p_ctor);
  void InitializeOwner(Slot p_base, const FieldDecl &p_field, const Expr &p_init);
  void Capture(const LambdaExpr &p_expr, Slot p_slot, bool p_temporary);
  Slot Invoke(const CXXOperatorCallExpr &p_call, bool p_bind);
  Slot CallResult(Slot p_out, const CallExpr &p_call, bool p_bind);
  std::map<const Decl *, int> field_ids_;
  void InitializeRecord(Slot p_base, const CXXRecordDecl &p_type, const InitListExpr &p_init,
                        int p_depth = 0);
  Slot Field(Slot p_base, const ValueDecl &p_field, SourceLocation p_at, int p_offset = -1);
  Slot Member(Slot p_base, const FieldDecl &p_field, int p_offset, SourceLocation p_at);
  std::optional<int> BaseOffset(const Expr &p_object) const;
  void Address(Slot p_slot, SourceLocation p_at, bool p_temporary = false, int p_bytes = 0);
  void Swap(Slot p_first, Slot p_second, SourceLocation p_at);
  std::set<Slot> global_, references_;
  std::vector<Cleanup> locals_, temps_;
  std::vector<Loop> loops_;
  struct Attempt
  {
    const CXXTryStmt *stmt_;
    size_t depth_;
    // One list of jumps per handler.
    std::vector<std::vector<int>> entries_;
  };
  std::vector<Attempt> handlers_;
  void Throw(const CXXThrowExpr &p_throw);
  Function *fn_{};
  int depth_{};
  bool failed_{};
  Slot result_{};
  struct Depth
  {
    int *depth_;
    ~Depth()
    {
      --*depth_;
    }
  };
  Location At(SourceLocation p_location) const;
  void Scan(const DeclContext &p_context, int p_depth);
  void BuildFunction(const FunctionDecl &p_decl, bool p_root = true);
  int Id(const FunctionDecl &p_decl);
  void InitializeText(Slot p_array, QualType p_type, const Expr &p_init, SourceLocation p_at);
  void InitializeArray(Slot p_array, QualType p_element, const InitListExpr &p_list, int p_depth);
  Slot Constant(SourceLocation p_at, int p_value);
  Slot Scale(Slot p_count, int p_bytes, SourceLocation p_at);
  Slot Place(const CXXNewExpr &p_new, Slot p_count);
  std::optional<Slot> LibraryCall(const CallExpr &p_call, const std::vector<Slot> &p_args);
  std::optional<Slot> FormatCall(const CallExpr &p_call, const FormatRule &p_rule,
                                 const std::vector<Slot> &p_args);
  Slot Alias(Slot p_source, const char *p_place, bool p_nullable, SourceLocation p_at);
  Slot TextCall(const CallExpr &p_call, llvm::StringRef p_mode, const std::vector<Slot> &p_args,
                int p_width);
  int Pc() const
  {
    return static_cast<int>(fn_->code_.size());
  }
  Slot Fresh()
  {
    return ++fn_->slots_;
  }
  Instruction &Emit(Op p_op, SourceLocation p_at, Slot p_out = 0, Slot p_a = 0, Slot p_b = 0);
  void Gap(SourceLocation p_at, const std::string &p_reason, bool p_stop = true);
  void Clean(const std::vector<Cleanup> &p_list, size_t p_from, SourceLocation p_at);
  void Flush(SourceLocation p_at);
  void Finish(size_t p_base, SourceLocation p_at);
  void Body(StmtPtr p_stmt);
  void Scoped(StmtPtr p_stmt);
  void Switch(const SwitchStmt &p_switch);
  void LoopBody(StmtPtr p_stmt, ExprPtr p_test, ExprPtr p_inc, bool p_post,
                StmtPtr p_decl = nullptr);
  void Declare(const VarDecl &p_decl);
  void Vector(Slot p_slot, const VarDecl &p_decl);
  // Without a source type the operand is a result that already belongs to p_type.
  void Convert(Slot p_out, Slot p_in, QualType p_type, SourceLocation p_at, QualType p_from = {});
  [[nodiscard]] int Domain(QualType p_type) const;
  Slot Array(const VarDecl &p_decl, SourceLocation p_at);
  [[nodiscard]] static bool MayThrow(StmtPtr p_stmt);
  [[nodiscard]] std::optional<int> Literal(ExprPtr p_expr) const;
  Slot ExprSlot(ExprPtr p_expr, bool p_bind = false, bool p_write = false);
  Slot PointerSlot(ExprPtr p_expr);
  Slot ScalarReference(ExprPtr p_expr);
  void Argument(CallArguments &p_args, ExprPtr p_arg, const FunctionProtoType *p_prototype,
                unsigned p_index, bool p_visible = false);
  Slot LowerCall(const CallExpr &p_call, bool p_bind, bool p_write);
  Slot Construct(const CXXConstructExpr &p_ctor);
  Slot Binary(const BinaryOperator &p_expr, bool p_bind);
  void FitBitField(const Expr &p_target);
  [[nodiscard]] std::optional<std::string> NarrowLiteral(const Expr &p_expr) const;
  std::optional<Slot> Match(const Expr &p_left, Slot p_first, const Expr &p_right, Slot p_second,
                            SourceLocation p_at);
  int Bytes(QualType p_type) const;
  Slot Local(SourceLocation p_at, Family p_family, bool p_temp = false, int p_bytes = 0);
  Slot Temp(Kind p_kind);
  void Assign(Slot p_to, Slot p_from, ExprPtr p_expr, Kind p_kind, SourceLocation p_at);
  Slot Unknown(SourceLocation p_at);
  Slot Use(Slot p_slot, SourceLocation p_at, bool p_bind, int p_bytes = 0, Slot p_index = 0,
           int p_domain = 0);
  // A truth value as a number, for use as an index.
  Slot Index(const Expr &p_index);
  Slot Read(Slot p_address, SourceLocation p_at, QualType p_type, Slot p_index = 0);
  Slot Test(ExprPtr p_expr);
  int Jump(Op p_op, SourceLocation p_at, Slot p_source = 0);
  void Patch(int p_pc)
  {
    fn_->code_[p_pc].number_ = Pc();
  }
};
Location Lower::At(SourceLocation p_location) const
{
  const auto source = context_->getSourceManager().getPresumedLoc(p_location);
  if (source.isInvalid())
  {
    return fn_ ? fn_->at_ : Location{};
  }
  return {evidence ? Evidence::Absolute(context_->getSourceManager(), source.getFilename())
                   : source.getFilename(),
          source.getLine(), source.getColumn()};
}
int Lower::Link(const NamedDecl &p_decl, std::map<std::string, int> &p_known, int &p_next)
{
  // A local static follows the linkage of its enclosing function, including
  // inline definitions and template specializations shared across units.
  const NamedDecl *owner = &p_decl;
  if (const auto *var = dyn_cast<VarDecl>(&p_decl); var && var->isStaticLocal())
  {
    const auto *fn = dyn_cast<FunctionDecl>(var->getDeclContext());
    if (fn)
    {
      owner = fn;
    }
  }
  if (!owner->hasExternalFormalLinkage() && owner->getFormalLinkage() != Linkage::Module)
  {
    return p_next++;
  }
  const auto name = names_.getName(&p_decl);
  if (name.empty())
  {
    return p_next++;
  }
  const auto [it, created] = p_known.try_emplace(name, p_next);
  p_next += created;
  return it->second;
}
int Lower::Id(const FunctionDecl &p_decl)
{
  auto &id = ids_[p_decl.getCanonicalDecl()];
  if (!id)
  {
    id = Link(p_decl, linker_->functions_, linker_->next_function_);
  }
  return id;
}
Instruction &Lower::Emit(Op p_op, SourceLocation p_at, Slot p_out, Slot p_a, Slot p_b)
{
  static constexpr std::string_view kNames[] = {
      "unknown",   "constant",   "null",          "allocate",       "realloc",     "local",
      "copy",      "move",       "borrow",        "offset",         "use",         "release",
      "destroy",   "drop",       "reset",         "detach",         "swap",        "escape",
      "opaque",    "call",       "branch",        "jump",           "return",      "test",
      "add",       "end-object", "gap",           "field",          "copy-fields", "bind",
      "store",     "load",       "field-address", "indirect-owner", "terminate",   "stack-allocate",
      "multiply",  "convert",    "compound",      "clobber",        "complement",  "length",
      "construct", "text",       "fill",          "copy-text",      "format",      "read",
      "alias",     "view",       "same-length",   "match",          "expired",     "lock-weak",
      "vector"};
  static_assert(std::size(kNames) == std::to_underlying(Op::Vector) + 1);
  auto &item = fn_->code_.emplace_back();
  item.op_ = p_op;
  item.at_ = At(p_at);
  item.out_ = p_out;
  item.a_ = p_a;
  item.b_ = p_b;
  item.text_ = kNames[std::to_underlying(p_op)];
  return item;
}
void Lower::Gap(SourceLocation p_at, const std::string &p_reason, bool p_stop)
{
  auto &op = Emit(Op::Gap, p_at);
  op.number_ = p_stop;
  op.text_ = p_reason;
}
void Lower::Clean(const std::vector<Cleanup> &p_list, size_t p_from, SourceLocation p_at)
{
  for (size_t i = p_list.size(); i > p_from; --i)
  {
    const auto &entry = p_list[i - 1];
    if (entry.op_ == Op::Call)
    {
      auto &op = Emit(Op::Call, p_at, Fresh());
      op.number_ = entry.callee_;
      op.args_ = {entry.slot_};
    }
    else
    {
      Emit(entry.op_, p_at, 0, entry.slot_);
    }
  }
}
void Lower::Finish(size_t p_base, SourceLocation p_at)
{
  Clean(locals_, p_base, p_at);
  locals_.resize(p_base);
}
void Lower::Flush(SourceLocation p_at)
{
  Clean(temps_, 0, p_at);
  temps_.clear();
}
int Lower::Bytes(QualType p_type) const
{
  if (p_type.isNull() || !p_type->isObjectType() || p_type->isDependentType() ||
      p_type->isIncompleteType() || p_type->isVariablyModifiedType() || p_type->isSizelessType())
  {
    return 0;
  }
  const auto bytes = context_->getTypeSizeInChars(p_type).getQuantity();
  return bytes > 0 && bytes <= INT_MAX ? static_cast<int>(bytes) : 0;
}
Slot Lower::Local(SourceLocation p_at, Family p_family, bool p_temp, int p_bytes)
{
  const Slot slot = Fresh();
  auto &op = Emit(Op::Local, p_at, slot);
  op.family_ = p_family;
  op.bytes_ = p_bytes;
  if (p_family == Family::Stack)
  {
    (p_temp ? temps_ : locals_).push_back({slot, Op::Destroy});
  }
  return slot;
}
// Constant arrays never change, so each function can have its own copy.
Slot Lower::Array(const VarDecl &p_decl, SourceLocation p_at)
{
  const auto bytes = Bytes(p_decl.getType());
  if (p_decl.getType().isConstant(*context_))
  {
    return Local(p_at, Family::Static, false, bytes);
  }
  auto &id = globals_[p_decl.getCanonicalDecl()];
  if (!id)
  {
    id = Link(p_decl, linker_->globals_, linker_->next_global_);
  }
  const auto slot = Fresh();
  fn_->arrays_.push_back({slot, id, bytes, At(p_decl.getLocation())});
  return slot;
}
Slot Lower::Temp(Kind p_kind)
{
  const Slot slot = Fresh();
  if (IsOwner(p_kind))
  {
    temps_.push_back({slot, Op::Drop});
  }
  return slot;
}
Slot Lower::Unknown(SourceLocation p_at)
{
  const Slot out = Fresh();
  Emit(Op::Unknown, p_at, out);
  return out;
}
Slot Lower::Use(Slot p_slot, SourceLocation p_at, bool p_bind, int p_bytes, Slot p_index,
                int p_domain)
{
  if (!p_bind)
  {
    auto &op = Emit(Op::Use, p_at, 0, p_slot, p_index);
    op.bytes_ = p_bytes;
    op.domain_ = p_domain;
  }
  const Slot out = Fresh();
  Emit(Op::Borrow, p_at, out, p_slot);
  return out;
}
Slot Lower::Index(const Expr &p_index)
{
  const auto slot = ExprSlot(&p_index);
  if (!p_index.getType()->isBooleanType())
  {
    return slot;
  }
  const auto out = Fresh();
  Convert(out, slot, context_->IntTy, p_index.getExprLoc(), p_index.getType());
  return out;
}
Slot Lower::Read(Slot p_address, SourceLocation p_at, QualType p_type, Slot p_index)
{
  const Slot out = Fresh();
  auto &op = Emit(Op::Read, p_at, out, p_address, p_index);
  op.bytes_ = Bytes(p_type);
  return out;
}
void Lower::Assign(Slot p_to, Slot p_from, ExprPtr p_expr, Kind p_kind, SourceLocation p_at)
{
  if (p_kind == Kind::Vector)
  {
    return Gap(p_at, "vector copy or move");
  }
  const bool move = IsOwner(p_kind) && p_expr &&
                    (p_expr->isXValue() || p_expr->isPRValue() || p_kind == Kind::Unique);
  const bool move_weak = p_kind == Kind::Weak && p_expr && p_expr->isXValue() &&
                         !p_expr->getType().isConstQualified() &&
                         Classify(p_expr->getType()) == Kind::Weak;
  Emit(move || move_weak ? Op::Move : Op::Copy, p_at, p_to, p_from).kind_ = p_kind;
  if (global_.contains(p_to))
  {
    Emit(Op::Escape, p_at, 0, p_to);
  }
}
int Lower::Jump(Op p_op, SourceLocation p_at, Slot p_source)
{
  const int pc = Pc();
  Emit(p_op, p_at, 0, p_source);
  return pc;
}
Slot Lower::Test(ExprPtr p_expr)
{
  const auto slot = ExprSlot(p_expr);
  if (temps_.empty())
  {
    return slot;
  }
  const Slot copy = Fresh();
  Emit(Op::Copy, p_expr->getExprLoc(), copy, slot);
  Flush(p_expr->getEndLoc());
  return copy;
}
// The address of a record or array member. Those have no slot of their own.
Slot Lower::Member(Slot p_base, const FieldDecl &p_field, int p_offset, SourceLocation p_at)
{
  const auto out = Fresh();
  auto &op = Emit(Op::Offset, p_at, out, p_base);
  op.text_ = "member";
  op.number_ = p_offset;
  if (const auto *array = context_->getAsConstantArrayType(p_field.getType()))
  {
    const auto *parent = p_field.getParent();
    const bool last =
        p_field.getFieldIndex() + 1 ==
        static_cast<unsigned>(std::distance(parent->field_begin(), parent->field_end()));
    // A trailing array of one element often stands for a longer allocation.
    if (!last || array->getSize().ugt(1))
    {
      op.length_ = Bytes(p_field.getType());
    }
  }
  if (global_.contains(p_base))
  {
    global_.insert(out);
  }
  return out;
}
// The distance from an object to the base class that a member is looked up in.
std::optional<int> Lower::BaseOffset(const Expr &p_object) const
{
  std::int64_t total = 0;
  const auto *expr = p_object.IgnoreParens();
  while (const auto *cast = dyn_cast<ImplicitCastExpr>(expr))
  {
    if (cast->getCastKind() == CK_DerivedToBase || cast->getCastKind() == CK_UncheckedDerivedToBase)
    {
      auto type = cast->getSubExpr()->getType();
      type = type->isPointerType() ? type->getPointeeType() : type;
      const auto *record = type->getAsCXXRecordDecl();
      for (const auto *step : cast->path())
      {
        const auto *base = step->getType()->getAsCXXRecordDecl();
        if (!record || !base || step->isVirtual() || !record->hasDefinition())
        {
          return std::nullopt;
        }
        total += context_->getASTRecordLayout(record).getBaseClassOffset(base).getQuantity();
        record = base;
      }
    }
    expr = cast->getSubExpr()->IgnoreParens();
  }
  return total <= INT_MAX ? std::optional(static_cast<int>(total)) : std::nullopt;
}
void Lower::Address(Slot p_slot, SourceLocation p_at, bool p_temporary, int p_bytes)
{
  const auto address = Local(p_at, Family::Stack, p_temporary, p_bytes);
  addresses_[p_slot] = address;
  Emit(Op::Bind, p_at, 0, address, p_slot);
}
Slot Lower::Field(Slot p_base, const ValueDecl &p_field, SourceLocation p_at, int p_offset)
{
  const auto slot = Fresh();
  const auto *field = dyn_cast<FieldDecl>(&p_field);
  if (!field || field->getParent()->isUnion())
  {
    Gap(p_at, "unsupported field layout");
    return slot;
  }
  // Indexes are local to the declaring class. Reserve a range for each record in declaration order.
  if (!field_ids_.contains(field->getCanonicalDecl()))
  {
    const auto *record = field->getParent();
    auto &known = linker_->fields_;
    // Records of one name are the same type in every file only with external linkage.
    // C has no such rule, but compatible declarations share a tag.
    std::string name = std::format("#{}", known.size());
    if (!context_->getLangOpts().CPlusPlus || record->hasExternalFormalLinkage())
    {
      auto policy = context_->getPrintingPolicy();
      policy.SuppressTagKeyword = true;
      policy.FullyQualifiedName = true;
      name = QualType(context_->getCanonicalTagType(record)).getAsString(policy);
    }
    for (const auto *member : record->fields())
    {
      const auto key = std::format("{}/{}", name, member->getFieldIndex());
      field_ids_[member->getCanonicalDecl()] =
          known.try_emplace(key, static_cast<int>(known.size() + 1)).first->second;
    }
  }
  const auto id = field_ids_.find(field->getCanonicalDecl());
  if (id == field_ids_.end())
  {
    Gap(p_at, "unresolved field");
    return slot;
  }
  if (evidence)
  {
    fn_->names_[slot] = p_field.getQualifiedNameAsString();
  }
  auto &op = Emit(Op::Field, p_at, slot, p_base);
  op.number_ = id->second;
  if (!field->isBitField() && !field->getType()->isReferenceType())
  {
    op.length_ =
        p_offset >= 0
            ? p_offset
            : static_cast<int>(
                  context_->toCharUnitsFromBits(context_->getFieldOffset(field)).getQuantity());
    op.bytes_ = Bytes(field->getType());
  }
  if (global_.contains(p_base))
  {
    global_.insert(slot);
  }
  return slot;
}
void Lower::Swap(Slot p_first, Slot p_second, SourceLocation p_at)
{
  Emit(Op::Swap, p_at, 0, p_first, p_second);
  for (const auto slot : {p_first, p_second})
  {
    if (global_.contains(slot))
    {
      Emit(Op::Escape, p_at, 0, slot);
    }
  }
}
void Lower::InitializeRecord(Slot p_base, const CXXRecordDecl &p_type, const InitListExpr &p_init,
                             int p_depth)
{
  const auto at = p_init.getBeginLoc();
  if (p_depth >= 32 || p_type.getNumBases() > 1 || p_type.isUnion())
  {
    Gap(at, "unsupported record initializer");
    return;
  }
  unsigned i = 0;
  for (const auto &base : p_type.bases())
  {
    const auto *sub =
        i < p_init.getNumInits() ? dyn_cast_or_null<InitListExpr>(p_init.getInit(i++)) : nullptr;
    const auto *record = base.getType()->getAsCXXRecordDecl();
    if (!record || !sub || base.isVirtual())
    {
      Gap(at, "unsupported base initializer");
      return;
    }
    InitializeRecord(p_base, *record, *sub, p_depth + 1);
  }
  for (const auto *field : p_type.fields())
  {
    if (i >= p_init.getNumInits())
    {
      break;
    }
    if (field->isUnnamedBitField())
    {
      continue;
    }
    const auto *child = p_init.getInit(i++);
    const auto type = field->getType();
    if (child && !field->isBitField() &&
        (type->isArrayType() || (type->isRecordType() && Classify(type) == Kind::Plain)))
    {
      const auto offset = context_->toCharUnitsFromBits(context_->getFieldOffset(field));
      const auto member = Member(p_base, *field, static_cast<int>(offset.getQuantity()), at);
      const auto *list = dyn_cast<InitListExpr>(Strip(child));
      const auto *record = type->getAsCXXRecordDecl();
      if (list && record)
      {
        InitializeRecord(member, *record, *list, p_depth + 1);
      }
      else if (type->isArrayType() && context_->getBaseElementType(type)->isIntegerType())
      {
        InitializeText(member, type, *Strip(child), at);
      }
      else if (list && type->isArrayType())
      {
        InitializeArray(member, context_->getAsArrayType(type)->getElementType(), *list,
                        p_depth + 1);
      }
      else if (!isa<ImplicitValueInitExpr>(Strip(child)))
      {
        ExprSlot(child);
        Gap(at, "aggregate initialization", false);
      }
      continue;
    }
    if (child && IsOwner(Classify(type)) && !type->isReferenceType() &&
        isa<CXXDefaultInitExpr>(child))
    {
      InitializeOwner(p_base, *field, *child);
    }
    else if (child)
    {
      const auto dest = Field(p_base, *field, at);
      Assign(dest, ExprSlot(child), child, Classify(field->getType()), at);
    }
  }
}
// Integer arrays go through InitializeText, which also proves string lengths.
void Lower::InitializeArray(Slot p_array, QualType p_element, const InitListExpr &p_list,
                            int p_depth)
{
  const auto at = p_list.getBeginLoc();
  const auto width = Bytes(p_element);
  const auto *record = p_element->getAsCXXRecordDecl();
  // Nothing releases the elements of an array of owners yet.
  const bool plain =
      Classify(p_element) == Kind::Plain && (!record || record->hasTrivialDestructor());
  if (p_depth >= 32 || !width || p_list.getNumInits() > kListedElements ||
      !(plain || p_element->isPointerType()))
  {
    for (const auto *child : p_list.inits())
    {
      ExprSlot(child);
    }
    Gap(at, "array element initialization", false);
    return;
  }
  for (unsigned i = 0; i < p_list.getNumInits(); ++i)
  {
    const auto *child = p_list.getInit(i);
    const auto *list = dyn_cast<InitListExpr>(Strip(child));
    const auto address = Fresh();
    auto &offset = Emit(Op::Offset, at, address, p_array);
    offset.bytes_ = width;
    offset.number_ = static_cast<int>(i);
    if (p_element->isPointerType())
    {
      // Field ID zero is reserved for the value in a pointer element.
      const auto element = Fresh();
      Emit(Op::Field, at, element, address);
      Assign(element, ExprSlot(child), child, Classify(p_element), at);
    }
    else if (list && record)
    {
      InitializeRecord(address, *record, *list, p_depth + 1);
    }
    else if (p_element->isArrayType() && context_->getBaseElementType(p_element)->isIntegerType())
    {
      InitializeText(address, p_element, *Strip(child), at);
    }
    else if (list && p_element->isArrayType())
    {
      InitializeArray(address, context_->getAsArrayType(p_element)->getElementType(), *list,
                      p_depth + 1);
    }
    else
    {
      ExprSlot(child);
      if (record && !isa<ImplicitValueInitExpr>(Strip(child)))
      {
        Gap(at, "array element initialization", false);
      }
    }
  }
}
void Lower::InitializeOwner(Slot p_base, const FieldDecl &p_field, const Expr &p_init)
{
  const auto *implicit = dyn_cast<CXXDefaultInitExpr>(&p_init);
  const auto *expr = implicit ? implicit->getExpr() : &p_init;
  const auto at = expr->getExprLoc();
  const auto member = Field(p_base, p_field, at);
  // A member initializer sees the new object as this, even inside another method.
  const auto caller = self_;
  self_ = p_base;
  const auto source = ExprSlot(expr);
  self_ = caller;
  Assign(member, source, expr, Classify(p_field.getType()), at);
}
bool Lower::InitializeWrapper(Slot p_base, const CXXConstructExpr &p_ctor)
{
  const auto *ctor = p_ctor.getConstructor();
  const auto *record = ctor->getParent();
  const auto *body = dyn_cast_or_null<CompoundStmt>(ctor->getBody());
  if (!body || !body->body_empty() || record->isUnion() || record->getNumBases() ||
      ctor->getNumCtorInitializers() != 1 ||
      std::distance(record->field_begin(), record->field_end()) != 1)
  {
    return false;
  }
  const auto *init = *ctor->init_begin();
  const auto *field = init->getMember();
  if (!field)
  {
    return false;
  }
  if (!ctor->getNumParams() && !p_ctor.getNumArgs() && !record->hasUserDeclaredDestructor() &&
      !field->getType()->isReferenceType() && IsOwner(Classify(field->getType())))
  {
    InitializeOwner(p_base, *field, *init->getInit());
    return true;
  }
  if (ctor->getNumParams() != 1 || p_ctor.getNumArgs() != 1 ||
      !ctor->getParamDecl(0)->getType()->isPointerType() || !field->getType()->isPointerType())
  {
    return false;
  }
  const auto *source = dyn_cast_or_null<DeclRefExpr>(Strip(init->getInit()));
  if (!source || source->getDecl() != ctor->getParamDecl(0))
  {
    return false;
  }
  const auto *dtor = record->getDestructor();
  if (!record->hasTrivialDestructor() && (!dtor || !dtor->hasBody()))
  {
    return false;
  }
  const auto at = p_ctor.getExprLoc();
  const auto member = Field(p_base, *field, at);
  Assign(member, ExprSlot(p_ctor.getArg(0)), p_ctor.getArg(0), Kind::Raw, at);
  if (!record->hasTrivialDestructor())
  {
    locals_.push_back({p_base, Op::Call, Id(*dtor)});
    pending_.push_back(dtor);
  }
  return true;
}
void Lower::Capture(const LambdaExpr &p_expr, Slot p_slot, bool p_temporary)
{
  const auto at = p_expr.getExprLoc();
  const auto *fn = p_expr.getCallOperator();
  if (p_expr.isGenericLambda() || !fn || fn->isDependentContext())
  {
    Gap(at, "generic lambda");
    return;
  }
  auto &args = closures_[p_slot];
  std::vector<CaptureParam> params;
  auto init = p_expr.capture_init_begin();
  for (const auto &capture : p_expr.captures())
  {
    const auto *expr = *init++;
    if (!capture.capturesVariable() || !expr || capture.isPackExpansion())
    {
      Gap(at, "unsupported lambda capture");
      return;
    }
    const auto *var = capture.getCapturedVar();
    const auto type = var->getType().getNonReferenceType();
    const auto kind = Classify(type);
    if (type->isArrayType() || (type->isRecordType() && !IsOwner(kind) && kind != Kind::Borrow))
    {
      Gap(at, "unsupported lambda capture");
      return;
    }
    if (capture.getCaptureKind() == LCK_ByRef)
    {
      const auto *ref = dyn_cast<DeclRefExpr>(Strip(expr));
      if (!ref || !slots_.contains(ref->getDecl()))
      {
        Gap(at, "unsupported lambda capture");
        return;
      }
      // Capturing a reference binds it. Only a read inside the body uses it.
      const auto source = slots_.at(ref->getDecl());
      const bool indirect = references_.contains(source);
      params.push_back({var, indirect});
      args.push_back(source);
      args.push_back(indirect ? source : ExprSlot(expr, true));
      continue;
    }
    params.push_back({var, false});
    const auto source = ExprSlot(expr);
    const auto slot = Fresh();
    Assign(slot, source, expr, kind, at);
    Address(slot, at, p_temporary);
    args.push_back(slot);
    args.push_back(addresses_.at(slot));
    if (IsOwner(kind))
    {
      (p_temporary ? temps_ : locals_).push_back({slot, Op::Drop});
    }
  }
  if (captures_.try_emplace(fn, std::move(params)).second)
  {
    pending_.push_back(fn);
  }
}
Slot Lower::CallResult(Slot p_out, const CallExpr &p_call, bool p_bind)
{
  const auto *fn = p_call.getDirectCallee();
  const auto kind = Classify(p_call.getType());
  if (kind == Kind::Vector)
  {
    Gap(p_call.getExprLoc(), "unsupported vector result");
    return Unknown(p_call.getExprLoc());
  }
  if (!fn || !fn->getReturnType()->isReferenceType())
  {
    if (IsOwner(kind))
    {
      temps_.push_back({p_out, Op::Drop});
    }
    else if (kind == Kind::String && fn)
    {
      temps_.push_back({p_out, Op::Destroy});
    }
    return p_out;
  }
  if (!p_bind && (IsOwner(kind) || kind == Kind::Weak || kind == Kind::Raw || kind == Kind::Borrow))
  {
    const auto slot = Fresh();
    Emit(Op::IndirectOwner, p_call.getExprLoc(), slot, p_out);
    return slot;
  }
  return p_out;
}
Slot Lower::Invoke(const CXXOperatorCallExpr &p_call, bool p_bind)
{
  const auto at = p_call.getExprLoc();
  const auto *fn = p_call.getDirectCallee();
  const auto *object = Strip(p_call.getArg(0));
  Slot closure = 0;
  if (const auto *lambda = dyn_cast<LambdaExpr>(object))
  {
    closure = Fresh();
    Capture(*lambda, closure, true);
  }
  else if (const auto *ref = dyn_cast<DeclRefExpr>(object); ref && slots_.contains(ref->getDecl()))
  {
    closure = slots_.at(ref->getDecl());
  }
  if (!closures_.contains(closure) || !captures_.contains(fn))
  {
    Gap(at, "unknown closure");
    return Unknown(at);
  }
  CallArguments args;
  args.slots_ = closures_.at(closure);
  const auto *prototype = fn->getType()->getAs<FunctionProtoType>();
  unsigned effects = 0;
  // The closure expression precedes the call arguments in C++17 and later.
  for (unsigned i = 1; i < p_call.getNumArgs(); ++i)
  {
    const auto *arg = p_call.getArg(i);
    effects += arg->HasSideEffects(*context_);
    Argument(args, arg, prototype, i - 1, true);
  }
  if (effects > 1)
  {
    Gap(at, "unspecified argument evaluation order");
  }
  const auto result = Fresh();
  auto &op = Emit(Op::Call, at, result);
  op.number_ = Id(*fn);
  std::move(args).Attach(op);
  return CallResult(result, p_call, p_bind);
}
void Lower::Vector(Slot p_slot, const VarDecl &p_decl)
{
  const auto at = p_decl.getLocation();
  const auto *spec =
      dyn_cast_or_null<ClassTemplateSpecializationDecl>(p_decl.getType()->getAsCXXRecordDecl());
  const auto *ctor = dyn_cast_or_null<CXXConstructExpr>(Strip(p_decl.getInit()));
  if (!spec || spec->getTemplateArgs().size() != 2 || !ctor || p_decl.hasGlobalStorage())
  {
    return Gap(at, "unsupported vector construction");
  }
  const auto element = spec->getTemplateArgs()[0].getAsType();
  const auto *allocator = spec->getTemplateArgs()[1].getAsType()->getAsCXXRecordDecl();
  if (!element->isArithmeticType() || element->isBooleanType() || !Bytes(element) || !allocator ||
      !allocator->isInStdNamespace() || !allocator->getIdentifier() ||
      allocator->getName() != "allocator")
  {
    return Gap(at, "unsupported vector element or allocator");
  }
  Slot count = 0;
  std::vector<Slot> initial;
  for (unsigned i = 0; i < ctor->getNumArgs(); ++i)
  {
    const auto *arg = ctor->getArg(i);
    if (isa<CXXDefaultArgExpr>(arg))
    {
      continue;
    }
    const auto *list = dyn_cast<CXXStdInitializerListExpr>(Strip(arg));
    const auto *values = list ? dyn_cast<InitListExpr>(Strip(list->getSubExpr())) : nullptr;
    if (!i && values && values->getNumInits() <= kListedElements)
    {
      for (const auto *item : values->inits())
      {
        const auto value = ExprSlot(item);
        const auto snapshot = Fresh();
        Emit(Op::Copy, item->getExprLoc(), snapshot, value);
        initial.push_back(snapshot);
      }
      count = Constant(at, values->getNumInits());
    }
    else if (!i && arg->getType()->isIntegerType() &&
             ctor->getConstructor()->getParamDecl(0)->getType()->isIntegerType())
    {
      count = ExprSlot(arg);
    }
    else if (i == 1 && arg->getType()->isArithmeticType())
    {
      initial.push_back(ExprSlot(arg));
    }
    else
    {
      return Gap(at, "unsupported vector construction");
    }
  }
  auto &op = Emit(Op::Vector, at, p_slot, 0, count);
  op.text_ = "init";
  op.args_ = std::move(initial);
  op.bytes_ = Bytes(element);
  locals_.push_back({p_slot, Op::Destroy});
}
void Lower::Declare(const VarDecl &p_decl)
{
  const auto at = p_decl.getLocation();
  const auto type = p_decl.getType();
  const auto kind = Classify(type);
  const auto *init = p_decl.getInit();
  const bool global = p_decl.hasGlobalStorage();
  auto slot = Fresh();
  slots_[&p_decl] = slot;
  if (global)
  {
    global_.insert(slot);
  }
  if (!global && init && !type->isReferenceType() && isa<LambdaExpr>(Strip(init)))
  {
    Capture(*cast<LambdaExpr>(Strip(init)), slot, false);
  }
  else if (type->isReferenceType() && init)
  {
    const auto start = temps_.size();
    const auto source = type.getNonReferenceType()->isArithmeticType() ? ScalarReference(init)
                        : kind == Kind::Raw && !type.getNonReferenceType().isConstQualified()
                            ? PointerSlot(init)
                            : ExprSlot(init, kind == Kind::Plain);
    if (IsOwner(kind) || kind == Kind::Weak || kind == Kind::Vector || kind == Kind::Raw ||
        kind == Kind::String || kind == Kind::Borrow)
    {
      slots_[&p_decl] = source;
    }
    else
    {
      Emit(Op::Borrow, at, slot, source);
      references_.insert(slot);
    }
    for (size_t i = start; i < temps_.size(); ++i)
    {
      if (temps_[i].slot_ == source)
      {
        locals_.push_back(temps_[i]);
        temps_.erase(temps_.begin() + i);
        break;
      }
    }
  }
  else if (kind == Kind::Vector)
  {
    Vector(slot, p_decl);
  }
  else if (kind == Kind::String || type->isArrayType())
  {
    Slot source{};
    if (init && kind == Kind::String)
    {
      source = ExprSlot(init);
      Emit(Op::Use, at, 0, source);
    }
    slots_[&p_decl] = global && type->isArrayType()
                          ? Array(p_decl, at)
                          : Local(at, global ? Family::Static : Family::Stack, false,
                                  type->isArrayType() ? Bytes(type) : 0);
    if (source)
    {
      Emit(Op::SameLength, at, 0, slots_[&p_decl], source).kind_ = kind;
    }
    // A mutable static array may have changed since it was initialized.
    if (type->isArrayType() && init && (!global || type.isConstant(*context_)))
    {
      InitializeText(slots_[&p_decl], type, *Strip(init), at);
    }
    if (const auto *list = init ? dyn_cast<InitListExpr>(Strip(init)) : nullptr;
        list && type->isArrayType() && !global &&
        !context_->getAsArrayType(type)->getElementType()->isIntegerType())
    {
      InitializeArray(slots_[&p_decl], context_->getAsArrayType(type)->getElementType(), *list, 0);
    }
  }
  else
  {
    if (!global && IsOwner(kind))
    {
      locals_.push_back({slot, Op::Drop});
    }
    if (!global)
    {
      Address(slot, at, false, Bytes(type));
    }
    else if (kind == Kind::Plain && type->isRecordType())
    {
      addresses_[slot] = Local(at, Family::Static);
      global_.insert(addresses_[slot]);
    }
    const auto *record = type->getAsCXXRecordDecl();
    if (!global && kind == Kind::Plain && record && init && isa<CXXConstructExpr>(Strip(init)) &&
        InitializeWrapper(addresses_[slot], *cast<CXXConstructExpr>(Strip(init))))
    {
      Flush(p_decl.getEndLoc());
      return;
    }
    if (kind == Kind::Plain && record && record->hasDefinition() &&
        record->hasUserDeclaredDestructor())
    {
      Gap(at, "user destructor", false);
    }
    if (!global && kind == Kind::Plain && record && init && isa<InitListExpr>(Strip(init)))
    {
      InitializeRecord(addresses_[slot], *record, *cast<InitListExpr>(Strip(init)));
    }
    else if (!global && init && kind == Kind::Plain && type->isRecordType() &&
             isa<CXXConstructExpr>(Strip(init)) &&
             cast<CXXConstructExpr>(Strip(init))->getConstructor()->isCopyConstructor() &&
             cast<CXXConstructExpr>(Strip(init))->getConstructor()->isTrivial())
    {
      const auto src = ExprSlot(cast<CXXConstructExpr>(Strip(init))->getArg(0));
      Emit(Op::CopyFields, at, addresses_[slot], src).bytes_ = Bytes(type);
    }
    else if (init)
    {
      const auto source = ExprSlot(init);
      Assign(slot, source, init, kind, at);
    }
    else
    {
      Emit(Op::Unknown, at, slot);
    }
  }
  Flush(p_decl.getEndLoc());
}
void Lower::Scoped(StmtPtr p_stmt)
{
  if (!p_stmt)
  {
    return;
  }
  const auto start = locals_.size();
  Body(p_stmt);
  Finish(start, p_stmt->getEndLoc());
}
void Lower::LoopBody(StmtPtr p_stmt, ExprPtr p_test, ExprPtr p_inc, bool p_post, StmtPtr p_decl)
{
  const auto at = p_stmt->getBeginLoc();
  const int head = Pc();
  const auto start = locals_.size();
  Body(p_decl);
  int done = -1;
  if (p_test && !p_post)
  {
    done = Jump(Op::Branch, at, Test(p_test));
  }
  loops_.push_back({locals_.size(), {}, {}});
  Scoped(p_stmt);
  for (auto pc : loops_.back().continues_)
  {
    Patch(pc);
  }
  if (p_inc)
  {
    ExprSlot(p_inc);
    Flush(at);
  }
  if (p_post)
  {
    done = Jump(Op::Branch, at, Test(p_test));
  }
  Clean(locals_, start, at);
  Emit(Op::Jump, at).number_ = head;
  if (done >= 0)
  {
    Patch(done);
  }
  for (auto pc : loops_.back().breaks_)
  {
    Patch(pc);
  }
  Finish(start, p_stmt->getEndLoc());
  loops_.pop_back();
}
void Lower::Switch(const SwitchStmt &p_switch)
{
  const auto at = p_switch.getBeginLoc();
  std::vector<StmtPtr> statements;
  if (const auto *body = dyn_cast<CompoundStmt>(p_switch.getBody()))
  {
    statements.assign(body->body_begin(), body->body_end());
  }
  else
  {
    statements.push_back(p_switch.getBody());
  }
  const auto start = locals_.size();
  Body(p_switch.getInit());
  Body(p_switch.getConditionVariableDeclStmt());
  const auto value = Test(p_switch.getCond());
  std::map<const SwitchCase *, int> targets;
  const SwitchCase *fallback = nullptr;
  for (const auto *stmt : statements)
  {
    for (const auto *label = dyn_cast<SwitchCase>(stmt); label;
         label = dyn_cast<SwitchCase>(label->getSubStmt()))
    {
      if (targets.size() >= 128)
      {
        return Gap(at, "switch case limit");
      }
      const auto *item = dyn_cast<CaseStmt>(label);
      if (!item)
      {
        fallback = label;
        continue;
      }
      const auto *key = dyn_cast<ConstantExpr>(Strip(item->getLHS()));
      if (item->getRHS() || !key || !key->hasAPValueResult() || !key->getAPValueResult().isInt())
      {
        return Gap(at, "unsupported case value");
      }
      const auto number = key->getResultAsAPSInt();
      if (!number.isRepresentableByInt64() || number.getExtValue() < INT_MIN ||
          number.getExtValue() > INT_MAX)
      {
        return Gap(at, "wide case value");
      }
      const auto match = Fresh();
      auto &op = Emit(Op::Test, label->getBeginLoc(), match, value);
      op.number_ = static_cast<int>(number.getExtValue());
      op.text_ = "case";
      if (p_switch.getCond()->IgnoreParenImpCasts()->getType()->isBooleanType() && op.number_ == 1)
      {
        op.text_ = "!=";
        op.number_ = 0;
      }
      const auto next = Jump(Op::Branch, at, match);
      targets[label] = Jump(Op::Jump, at);
      Patch(next);
    }
  }
  for (const auto *label = p_switch.getSwitchCaseList(); label; label = label->getNextSwitchCase())
  {
    if (!targets.contains(label) && label != fallback)
    {
      return Gap(at, "nested case label");
    }
  }
  if (!fallback && p_switch.isAllEnumCasesCovered())
  {
    // A fixed underlying type can hold an unnamed value. Keep exploring that
    // arm, but do not infer a leak solely from assuming such an input.
    Emit(Op::Gap, at, 0, value).text_ = "unnamed enum value";
  }
  const auto other = Jump(Op::Jump, at);
  if (fallback)
  {
    targets[fallback] = other;
  }
  loops_.push_back({locals_.size(), {}, {}, true});
  for (const auto *stmt : statements)
  {
    while (const auto *label = dyn_cast<SwitchCase>(stmt))
    {
      Patch(targets.at(label));
      stmt = label->getSubStmt();
    }
    if (const auto *attr = dyn_cast<AttributedStmt>(stmt))
    {
      stmt = attr->getSubStmt();
    }
    Body(stmt);
  }
  Clean(locals_, loops_.back().depth_, p_switch.getEndLoc());
  locals_.resize(loops_.back().depth_);
  if (!fallback)
  {
    Patch(other);
  }
  for (const auto pc : loops_.back().breaks_)
  {
    Patch(pc);
  }
  loops_.pop_back();
  Finish(start, p_switch.getEndLoc());
}
bool Lower::MayThrow(StmtPtr p_stmt)
{
  if (!p_stmt || isa<LambdaExpr>(p_stmt))
  {
    return false;
  }
  if (const auto *call = dyn_cast<CallExpr>(p_stmt))
  {
    const auto *callee = call->getDirectCallee();
    const auto *type = callee ? callee->getType()->getAs<FunctionProtoType>() : nullptr;
    if (!type || !type->isNothrow())
    {
      return true;
    }
  }
  if (const auto *made = dyn_cast<CXXNewExpr>(p_stmt); made && !made->getNumPlacementArgs())
  {
    return true;
  }
  if (const auto *built = dyn_cast<CXXConstructExpr>(p_stmt);
      built && !built->getConstructor()->isTrivial())
  {
    const auto *type = built->getConstructor()->getType()->getAs<FunctionProtoType>();
    if (!type || !type->isNothrow())
    {
      return true;
    }
  }
  return isa<CXXDynamicCastExpr, CXXTypeidExpr>(p_stmt) ||
         std::ranges::any_of(p_stmt->children(), [](StmtPtr p_child) { return MayThrow(p_child); });
}
void Lower::Throw(const CXXThrowExpr &p_throw)
{
  const auto at = p_throw.getExprLoc();
  const auto *value = p_throw.getSubExpr();
  if (value)
  {
    ExprSlot(value);
  }
  for (size_t i = handlers_.size(); value && i > 0; --i)
  {
    auto &attempt = handlers_[i - 1];
    for (unsigned n = 0; n < attempt.stmt_->getNumHandlers(); ++n)
    {
      const auto caught = attempt.stmt_->getHandler(n)->getCaughtType();
      const auto type = context_->getCanonicalType(value->getType()).getUnqualifiedType();
      const auto target =
          caught.isNull()
              ? type
              : context_->getCanonicalType(caught.getNonReferenceType()).getUnqualifiedType();
      const auto *from = type->getAsCXXRecordDecl();
      const auto *to = target->getAsCXXRecordDecl();
      if (type != target && (!from || !to || !from->hasDefinition() || !from->isDerivedFrom(to)))
      {
        if (type->getTypeClass() == Type::Pointer && target->getTypeClass() == Type::Pointer)
        {
          return Gap(at, "typed exception handler");
        }
        continue;
      }
      Clean(temps_, 0, at);
      Clean(locals_, attempt.depth_, at);
      attempt.entries_[n].push_back(Jump(Op::Jump, at));
      return;
    }
  }
  Gap(at, "unhandled throw");
}
void Lower::Body(StmtPtr p_stmt)
{
  if (!p_stmt || failed_)
  {
    return;
  }
  Depth guard{&depth_};
  if (++depth_ > 160 || Pc() > 16000)
  {
    failed_ = true;
    return;
  }
  const auto at = p_stmt->getBeginLoc();
  const auto start = locals_.size();
  if (const auto *block = dyn_cast<CompoundStmt>(p_stmt))
  {
    for (const auto *stmt : block->body())
    {
      Body(stmt);
    }
    Finish(start, block->getRBracLoc());
  }
  else if (const auto *decl = dyn_cast<DeclStmt>(p_stmt))
  {
    for (const auto *item : decl->decls())
    {
      if (const auto *variable = dyn_cast<VarDecl>(item))
      {
        Declare(*variable);
      }
    }
  }
  else if (const auto *ret = dyn_cast<ReturnStmt>(p_stmt))
  {
    if (const auto *expr = ret->getRetValue())
    {
      const auto *record = expr->getType()->getAsCXXRecordDecl();
      if (fn_->result_ == Kind::Plain && record && !record->isInStdNamespace() &&
          !record->isLambda())
      {
        Gap(at, "record returned by value", false);
      }
      const auto value = ExprSlot(expr, fn_->result_ == Kind::Reference);
      Assign(result_, value, expr, fn_->result_, at);
    }
    Flush(at);
    Clean(locals_, 0, at);
    Emit(Op::Return, at, 0, result_);
  }
  else if (const auto *branch = dyn_cast<IfStmt>(p_stmt))
  {
    Body(branch->getInit());
    Body(branch->getConditionVariableDeclStmt());
    const int no = Jump(Op::Branch, at, Test(branch->getCond()));
    Scoped(branch->getThen());
    const int done = Jump(Op::Jump, at);
    Patch(no);
    Scoped(branch->getElse());
    Patch(done);
    Finish(start, p_stmt->getEndLoc());
  }
  else if (const auto *selection = dyn_cast<SwitchStmt>(p_stmt))
  {
    Switch(*selection);
  }
  else if (const auto *loop = dyn_cast<WhileStmt>(p_stmt))
  {
    LoopBody(loop->getBody(), loop->getCond(), nullptr, false,
             loop->getConditionVariableDeclStmt());
  }
  else if (const auto *loop = dyn_cast<DoStmt>(p_stmt))
  {
    LoopBody(loop->getBody(), loop->getCond(), nullptr, true);
  }
  else if (const auto *range = dyn_cast<CXXForRangeStmt>(p_stmt))
  {
    Body(range->getInit());
    Body(range->getRangeStmt());
    Body(range->getBeginStmt());
    Body(range->getEndStmt());
    Gap(at, "range iterator effects", false);
    LoopBody(range->getBody(), range->getCond(), range->getInc(), false);
    Finish(start, p_stmt->getEndLoc());
  }
  else if (const auto *loop = dyn_cast<ForStmt>(p_stmt))
  {
    Body(loop->getInit());
    LoopBody(loop->getBody(), loop->getCond(), loop->getInc(), false,
             loop->getConditionVariableDeclStmt());
    Finish(start, p_stmt->getEndLoc());
  }
  else if (!loops_.empty() && (isa<ContinueStmt>(p_stmt) || isa<BreakStmt>(p_stmt)))
  {
    auto target = loops_.rbegin();
    while (target != loops_.rend() && target->switch_ && isa<ContinueStmt>(p_stmt))
    {
      ++target;
    }
    if (target == loops_.rend())
    {
      return Gap(at, "continue outside loop");
    }
    auto &loop = *target;
    Clean(locals_, loop.depth_, at);
    (isa<BreakStmt>(p_stmt) ? loop.breaks_ : loop.continues_).push_back(Jump(Op::Jump, at));
  }
  else if (const auto *attempt = dyn_cast<CXXTryStmt>(p_stmt))
  {
    handlers_.push_back({attempt, start, std::vector<std::vector<int>>(attempt->getNumHandlers())});
    Body(attempt->getTryBlock());
    const auto &reached = handlers_.back().entries_;
    if (std::ranges::any_of(reached, &std::vector<int>::empty) && MayThrow(attempt->getTryBlock()))
    {
      // A call or an allocation can reach a handler that no visible throw does.
      Gap(at, "exception handler", false);
    }
    std::vector<int> exits{Jump(Op::Jump, at)};
    const auto entries = std::move(handlers_.back().entries_);
    handlers_.pop_back();
    for (unsigned i = 0; i < attempt->getNumHandlers(); ++i)
    {
      if (entries[i].empty())
      {
        continue;
      }
      for (const int pc : entries[i])
      {
        Patch(pc);
      }
      const auto *handler = attempt->getHandler(i);
      const auto scope = locals_.size();
      if (const auto *caught = handler->getExceptionDecl())
      {
        slots_[caught] = Unknown(at);
      }
      Scoped(handler->getHandlerBlock());
      Finish(scope, at);
      exits.push_back(Jump(Op::Jump, at));
    }
    for (const int pc : exits)
    {
      Patch(pc);
    }
    Finish(start, at);
  }
  else if (const auto *expr = dyn_cast<Expr>(p_stmt))
  {
    ExprSlot(expr);
    Flush(expr->getEndLoc());
  }
  else if (!isa<NullStmt>(p_stmt))
  {
    Gap(at, p_stmt->getStmtClassName());
  }
}
Slot Lower::Constant(SourceLocation p_at, int p_value)
{
  const auto out = Fresh();
  Emit(Op::Constant, p_at, out).number_ = p_value;
  return out;
}
Slot Lower::Scale(Slot p_count, int p_bytes, SourceLocation p_at)
{
  if (p_bytes == 1)
  {
    return p_count;
  }
  const auto out = Fresh();
  Emit(Op::Multiply, p_at, out, p_count, Constant(p_at, p_bytes));
  return out;
}
void Lower::InitializeText(Slot p_array, QualType p_type, const Expr &p_init, SourceLocation p_at)
{
  const auto *array = context_->getAsConstantArrayType(p_type);
  if (!array || !array->getElementType()->isIntegerType() || !Bytes(p_type))
  {
    return;
  }
  const auto width = Bytes(array->getElementType());
  int length = 0;
  int total = Bytes(p_type);
  const auto *literal = dyn_cast<StringLiteral>(&p_init);
  const auto *list = dyn_cast<InitListExpr>(&p_init);
  if (list && list->getNumInits() == 1)
  {
    // Braces around a string literal.
    literal = dyn_cast<StringLiteral>(Strip(list->getInit(0)));
  }
  if (literal)
  {
    const auto count = std::min<unsigned>(literal->getLength(), total / width);
    while (static_cast<unsigned>(length) < count && literal->getCodeUnit(length))
    {
      ++length;
    }
    // Characters after an embedded terminator do not change the length.
    total = static_cast<unsigned>(length) < count ? (length + 1) * width : total;
  }
  else if (!list && !isa<ImplicitValueInitExpr, CXXScalarValueInitExpr>(p_init))
  {
    return;
  }
  else if (list && list->getNumInits() > kListedElements)
  {
    return;
  }
  auto &text = Emit(Op::Text, p_at, 0, p_array);
  text.length_ = length;
  text.bytes_ = width;
  text.number_ = total;
  if (literal && width == 1 && length)
  {
    text.text_ = literal->getBytes().take_front(std::min<unsigned>(length, kListedElements)).str();
  }
  for (unsigned i = 0; list && !literal && i < list->getNumInits(); ++i)
  {
    const auto value = ExprSlot(list->getInit(i));
    // Emit first: a later instruction would invalidate the reference to this one.
    const auto index = Constant(p_at, static_cast<int>(i));
    auto &store = Emit(Op::Store, p_at, 0, p_array, value);
    store.bytes_ = width;
    store.extent_ = index;
  }
}
std::optional<int> Lower::Literal(ExprPtr p_expr) const
{
  const auto *inner = Strip(p_expr);
  if (isa<CXXNullPtrLiteralExpr, GNUNullExpr>(inner) ||
      (p_expr->getType()->isPointerType() && isa<IntegerLiteral>(inner) &&
       cast<IntegerLiteral>(inner)->getValue().isZero()))
  {
    return 0;
  }
  if (!p_expr->getType()->isIntegralOrEnumerationType() || p_expr->isValueDependent())
  {
    return std::nullopt;
  }
  // Ask for the typed constant, including conversions, before choosing an immediate.
  const auto value = p_expr->getIntegerConstantExpr(*context_);
  if (!value || !value->isRepresentableByInt64() || value->getExtValue() < -INT_MAX ||
      value->getExtValue() > INT_MAX)
  {
    return std::nullopt;
  }
  return static_cast<int>(value->getExtValue());
}
int Lower::Domain(QualType p_type) const
{
  const auto type = p_type.isNull() ? p_type : p_type.getNonReferenceType();
  if (type.isNull() || type->isDependentType() || !type->isIntegralOrEnumerationType())
  {
    return 0;
  }
  const auto bits = static_cast<int>(context_->getIntWidth(type));
  return type->isBooleanType() || !type->isSignedIntegerOrEnumerationType() ? bits : -bits;
}
void Lower::Convert(Slot p_out, Slot p_in, QualType p_type, SourceLocation p_at, QualType p_from)
{
  auto &op = Emit(Op::Convert, p_at, p_out, p_in);
  op.domain_ = Domain(p_from);
  op.number_ = static_cast<int>(context_->getIntWidth(p_type));
  op.text_ = p_type->isBooleanType()                      ? "bool"
             : p_type->isSignedIntegerOrEnumerationType() ? "signed"
                                                          : "unsigned";
}
// A bit-field keeps only its own bits of the conversion that was just emitted.
void Lower::FitBitField(const Expr &p_target)
{
  if (const auto *field = p_target.getSourceBitField(); field && !p_target.isValueDependent())
  {
    fn_->code_.back().number_ = static_cast<int>(field->getBitWidthValue());
  }
}
// The characters of a narrow literal before its first terminator.
std::optional<std::string> Lower::NarrowLiteral(const Expr &p_expr) const
{
  const auto *source = Strip(&p_expr);
  if (const auto *view = dyn_cast<CXXConstructExpr>(source);
      view && Classify(view->getType()) == Kind::Borrow && view->getNumArgs() == 1)
  {
    source = Strip(view->getArg(0));
  }
  const auto *literal = dyn_cast<StringLiteral>(source);
  if (!literal || literal->getCharByteWidth() != 1)
  {
    return std::nullopt;
  }
  const auto text = literal->getBytes();
  return text.substr(0, text.find('\0')).str();
}
// Compares a text with a literal, or gives nothing when neither side is one.
std::optional<Slot> Lower::Match(const Expr &p_left, Slot p_first, const Expr &p_right,
                                 Slot p_second, SourceLocation p_at)
{
  const auto left = NarrowLiteral(p_left), right = NarrowLiteral(p_right);
  const auto &text = left ? p_right : p_left;
  auto kind = Classify(Strip(&text)->getType());
  if (Strip(&text)->getType()->isArrayType())
  {
    kind = Kind::Raw;
  }
  if (left.has_value() == right.has_value() || kind == Kind::Plain || IsOwner(kind))
  {
    return std::nullopt;
  }
  const auto out = Fresh();
  auto &op = Emit(Op::Match, p_at, out, left ? p_second : p_first);
  op.kind_ = kind;
  op.text_ = left ? *left : *right;
  return out;
}
bool VectorElement(ExprPtr p_expr)
{
  const auto *call = dyn_cast<CallExpr>(Strip(p_expr));
  const auto *method = call ? dyn_cast_or_null<CXXMethodDecl>(call->getDirectCallee()) : nullptr;
  return method && method->getReturnType()->isReferenceType() &&
         method->getParent()->isInStdNamespace() && method->getParent()->getIdentifier() &&
         method->getParent()->getName() == "vector";
}
Slot Lower::Binary(const BinaryOperator &p_expr, bool p_bind)
{
  const auto at = p_expr.getOperatorLoc();
  const auto *lhs = p_expr.getLHS();
  const auto *rhs = p_expr.getRHS();
  const auto opcode = p_expr.getOpcode();
  if (opcode == BO_LAnd || opcode == BO_LOr)
  {
    const auto out = Fresh();
    const auto left = ExprSlot(lhs);
    Emit(Op::Constant, at, out).number_ = opcode == BO_LOr;
    const auto no = Jump(Op::Branch, at, left);
    int done = -1;
    if (opcode == BO_LOr)
    {
      done = Jump(Op::Jump, at);
      Patch(no);
    }
    const auto right = ExprSlot(rhs);
    Emit(Op::Copy, at, out, right);
    Patch(done < 0 ? no : done);
    return out;
  }
  if (p_expr.isCompoundAssignmentOp())
  {
    const auto right = ExprSlot(rhs);
    const auto address = ExprSlot(lhs, false, true);
    const auto *unary = dyn_cast<UnaryOperator>(Strip(lhs));
    const bool indirect = lhs->getType()->isIntegerType() &&
                          ((unary && unary->getOpcode() == UO_Deref) || VectorElement(lhs));
    const auto left = indirect ? Read(address, at, lhs->getType()) : address;
    if (!indirect && (!isa<DeclRefExpr, MemberExpr>(Strip(lhs)) || references_.contains(left)))
    {
      Emit(Op::Clobber, at, 0, left);
      Gap(at, "indirect compound assignment", false);
      return Unknown(at);
    }
    auto &op = Emit(Op::Compound, at, left, left, right);
    const bool real = lhs->getType()->isFloatingType() || rhs->getType()->isFloatingType();
    op.text_ = real ? kReal : p_expr.getOpcodeStr().str();
    op.domain_ = Domain(lhs->getType());
    op.right_domain_ = Domain(rhs->getType());
    if (lhs->getType()->isPointerType())
    {
      op.bytes_ = Bytes(lhs->getType()->getPointeeType());
      op.kind_ = Kind::Raw;
    }
    else if (lhs->getType()->isIntegerType())
    {
      Convert(left, left, lhs->getType(), at);
      FitBitField(*lhs);
      if (indirect)
      {
        Emit(Op::Store, at, 0, address, left).bytes_ = Bytes(lhs->getType());
      }
    }
    return indirect && p_bind ? address : left;
  }
  if (opcode == BO_Assign)
  {
    const auto right = ExprSlot(rhs);
    if (const auto *element = dyn_cast<ArraySubscriptExpr>(Strip(lhs));
        element && lhs->getType()->isArithmeticType())
    {
      const auto base = ExprSlot(element->getBase());
      const auto position = Index(*element->getIdx());
      const auto width = Bytes(lhs->getType());
      auto &use = Emit(Op::Use, at, 0, base, position);
      use.bytes_ = width;
      use.domain_ = Domain(element->getIdx()->getType());
      auto &op = Emit(Op::Store, at, 0, base, right);
      op.bytes_ = width;
      op.extent_ = position;
      if (p_bind)
      {
        const auto address = Fresh();
        Emit(Op::Offset, at, address, base, position).bytes_ = width;
        return address;
      }
      return right;
    }
    const auto *indirect = dyn_cast<UnaryOperator>(Strip(lhs));
    const bool dereference = indirect && indirect->getOpcode() == UO_Deref;
    const bool returned_slot = lhs->getType()->isPointerType() && isa<CallExpr>(Strip(lhs));
    const auto left =
        dereference ? ExprSlot(indirect->getSubExpr()) : ExprSlot(lhs, returned_slot, true);
    if (dereference)
    {
      Emit(Op::Use, at, 0, left).bytes_ = Bytes(lhs->getType());
    }
    if ((isa<DeclRefExpr, MemberExpr>(Strip(lhs)) ||
         (isa<ArraySubscriptExpr>(Strip(lhs)) && lhs->getType()->isPointerType())) &&
        !references_.contains(left))
    {
      Assign(left, right, rhs, Classify(lhs->getType()), at);
      if (lhs->getSourceBitField())
      {
        Convert(left, left, lhs->getType(), at);
        FitBitField(*lhs);
      }
    }
    else
    {
      auto &op = Emit(Op::Store, at, 0, left, right);
      op.kind_ = Classify(lhs->getType());
      op.bytes_ = Bytes(lhs->getType());
      return p_bind ? left : right;
    }
    return left;
  }
  if (opcode == BO_Cmp)
  {
    ExprSlot(lhs);
    ExprSlot(rhs);
    Gap(at, "three-way comparison", false);
    return Unknown(at);
  }
  // A double represents every 32-bit integer exactly. Keep the integer check when
  // both the conversion and the constant are lossless.
  if (p_expr.isComparisonOp() && lhs->getType()->isSpecificBuiltinType(BuiltinType::Double))
  {
    const auto *conversion = dyn_cast<CastExpr>(Strip(lhs, true));
    const auto *literal = dyn_cast<FloatingLiteral>(Strip(rhs, true));
    if (conversion && conversion->getCastKind() == CK_IntegralToFloating && literal &&
        literal->getType()->isSpecificBuiltinType(BuiltinType::Double))
    {
      const auto *source = conversion->getSubExpr();
      const auto bound = literal->getValue().convertToDouble();
      if (std::abs(Domain(source->getType())) <= 32 && Domain(source->getType()) &&
          bound >= INT_MIN && bound <= INT_MAX && static_cast<int>(bound) == bound)
      {
        const auto input = ExprSlot(source);
        const auto out = Fresh();
        auto &op = Emit(Op::Test, at, out, input);
        op.domain_ = Domain(source->getType());
        op.number_ = static_cast<int>(bound);
        op.text_ = p_expr.getOpcodeStr().str();
        return out;
      }
    }
  }
  if (const auto value = Literal(lhs); value && p_expr.isComparisonOp())
  {
    const auto input = ExprSlot(rhs);
    const auto out = Fresh();
    auto &op = Emit(Op::Test, at, out, input);
    op.number_ = *value;
    op.domain_ = Domain(rhs->getType());
    op.text_ = BinaryOperator::getOpcodeStr(BinaryOperator::reverseComparisonOp(opcode)).str();
    return out;
  }
  if (opcode == BO_Mul && p_expr.getType()->isIntegerType() &&
      context_->getIntWidth(p_expr.getType()) >= 32)
  {
    const auto first = ExprSlot(lhs);
    const auto second = ExprSlot(rhs);
    const auto out = Fresh();
    auto &op = Emit(Op::Multiply, at, out, first, second);
    op.domain_ = Domain(lhs->getType());
    op.right_domain_ = Domain(rhs->getType());
    return out;
  }
  const auto left = ExprSlot(lhs);
  if (opcode == BO_Comma)
  {
    return ExprSlot(rhs);
  }
  const auto literal = Literal(rhs);
  if (literal && p_expr.isComparisonOp())
  {
    const auto out = Fresh();
    auto &op = Emit(Op::Test, at, out, left);
    op.number_ = *literal;
    op.domain_ = Domain(lhs->getType());
    op.text_ = p_expr.getOpcodeStr().str();
    return out;
  }
  if (literal && (opcode == BO_Add || opcode == BO_Sub))
  {
    const auto out = Fresh();
    const bool pointer = lhs->getType()->isPointerType();
    auto &op = Emit(pointer ? Op::Offset : Op::Add, at, out, left);
    if (pointer)
    {
      op.bytes_ = Bytes(lhs->getType()->getPointeeType());
    }
    op.number_ = *literal * (opcode == BO_Add ? 1 : -1);
    op.domain_ = pointer ? 0 : Domain(lhs->getType());
    if (!pointer && p_expr.getType()->isUnsignedIntegerType())
    {
      Convert(out, out, p_expr.getType(), at);
    }
    return out;
  }
  const auto right = ExprSlot(rhs);
  if (lhs->getType()->isFloatingType() || rhs->getType()->isFloatingType())
  {
    const auto out = Fresh();
    Emit(Op::Compound, at, out, left, right).text_ = kReal;
    return out;
  }
  if (p_expr.isComparisonOp() && lhs->getType()->isIntegerType() && rhs->getType()->isIntegerType())
  {
    const auto out = Fresh();
    auto &op = Emit(Op::Test, at, out, left, right);
    op.text_ = p_expr.getOpcodeStr().str();
    op.domain_ = Domain(lhs->getType());
    op.right_domain_ = Domain(rhs->getType());
    return out;
  }
  if (p_expr.isComparisonOp() && lhs->getType()->isPointerType() && rhs->getType()->isPointerType())
  {
    const auto out = Fresh();
    auto &op = Emit(Op::Test, at, out, left, right);
    op.text_ = p_expr.getOpcodeStr().str();
    op.kind_ = Kind::Raw;
    return out;
  }
  if (p_expr.getType()->isPointerType())
  {
    const bool forward = lhs->getType()->isPointerType();
    const auto pointee = p_expr.getType()->getPointeeType();
    if (const auto bytes = Bytes(pointee); bytes && (forward || opcode == BO_Add))
    {
      // Only a known displacement keeps the target. The engine marks the rest.
      const auto out = Fresh();
      Emit(Op::Copy, at, out, forward ? left : right).kind_ = Kind::Raw;
      auto &op = Emit(Op::Compound, at, out, out, forward ? right : left);
      op.text_ = opcode == BO_Add ? "+=" : "-=";
      op.right_domain_ = Domain((forward ? rhs : lhs)->getType());
      op.bytes_ = bytes;
      op.kind_ = Kind::Raw;
      return out;
    }
    Gap(at, "symbolic offset", false);
    Emit(Op::Escape, at, 0, left);
  }
  if (p_expr.getType()->isIntegerType() && lhs->getType()->isIntegerType() &&
      rhs->getType()->isIntegerType() && opcode >= BO_Mul && opcode <= BO_Or &&
      !p_expr.isComparisonOp())
  {
    const auto out = Fresh();
    auto &op = Emit(Op::Compound, at, out, left, right);
    op.text_ = p_expr.getOpcodeStr().str() + "=";
    op.domain_ = Domain(lhs->getType());
    op.right_domain_ = Domain(rhs->getType());
    Convert(out, out, p_expr.getType(), at);
    return out;
  }
  return Unknown(at);
}
Slot Lower::ExprSlot(ExprPtr p_expr, bool p_bind, bool p_write)
{
  if (!p_expr || failed_)
  {
    return 0;
  }
  Depth guard{&depth_};
  if (++depth_ > 160 || Pc() > 16000)
  {
    failed_ = true;
    return 0;
  }
  const auto *expr = Strip(p_expr, true);
  if (!expr)
  {
    Gap(p_expr->getExprLoc(), "missing expression");
    return 0;
  }
  const auto at = expr->getExprLoc();
  if (const auto *cast = dyn_cast<CastExpr>(expr);
      cast && cast->getCastKind() == CK_PointerToIntegral)
  {
    ExprSlot(cast->getSubExpr());
    Gap(at, "pointer converted to integer");
    return Unknown(at);
  }
  if (isa<BinaryOperator, UnaryOperator, DeclRefExpr, CharacterLiteral, ConditionalOperator>(
          expr) &&
      !p_bind && !p_write)
  {
    if (const auto value = Literal(expr))
    {
      return Constant(at, *value);
    }
  }
  if (const auto *conversion = dyn_cast<CastExpr>(expr);
      conversion && (conversion->getType()->isFloatingType() ||
                     conversion->getSubExpr()->getType()->isFloatingType()))
  {
    const auto input = ExprSlot(conversion->getSubExpr());
    const auto out = Fresh();
    Emit(Op::Compound, at, out, input).text_ = kReal;
    return out;
  }
  if (const auto *conversion = dyn_cast<CastExpr>(expr);
      conversion && (conversion->getCastKind() == CK_IntegralCast ||
                     conversion->getCastKind() == CK_IntegralToBoolean))
  {
    if (const auto value = Literal(expr))
    {
      const auto out = Fresh();
      Emit(Op::Constant, at, out).number_ = *value;
      return out;
    }
    const auto input = ExprSlot(conversion->getSubExpr());
    const auto type = conversion->getType();
    const auto from = conversion->getSubExpr()->getType();
    const auto bits = context_->getIntWidth(type);
    if (from->isIntegralOrEnumerationType() && !type->isBooleanType() &&
        bits == context_->getIntWidth(from) &&
        type->isSignedIntegerOrEnumerationType() == from->isSignedIntegerOrEnumerationType())
    {
      return input;
    }
    const auto out = Fresh();
    Convert(out, input, type, at, from);
    return out;
  }
  if (const auto *trait = dyn_cast<UnaryExprOrTypeTraitExpr>(expr);
      trait && trait->getKind() == UETT_SizeOf)
  {
    const auto type = trait->getTypeOfArgument();
    if (type->isObjectType() && !type->isDependentType() && !type->isIncompleteType() &&
        !type->isVariablyModifiedType() && !type->isSizelessType())
    {
      const auto bytes = context_->getTypeSizeInChars(type).getQuantity();
      if (bytes >= 0 && bytes <= INT_MAX)
      {
        const auto out = Fresh();
        Emit(Op::Constant, at, out).number_ = static_cast<int>(bytes);
        return out;
      }
    }
    return Unknown(at);
  }
  if (const auto *constant = dyn_cast<ConstantExpr>(expr))
  {
    return ExprSlot(constant->getSubExpr(), p_bind);
  }
  if (isa<SourceLocExpr, PredefinedExpr>(expr))
  {
    return Unknown(at);
  }
  if (const auto *rewritten = dyn_cast<CXXRewrittenBinaryOperator>(expr))
  {
    return ExprSlot(rewritten->getSemanticForm(), p_bind);
  }
  if (const auto *ref = dyn_cast<DeclRefExpr>(expr))
  {
    const auto *decl = ref->getDecl();
    if (const auto *enumerator = dyn_cast<EnumConstantDecl>(decl))
    {
      const auto &number = enumerator->getInitVal();
      if (!number.isRepresentableByInt64() || number.getExtValue() < INT_MIN ||
          number.getExtValue() > INT_MAX)
      {
        return Unknown(at);
      }
      const auto out = Fresh();
      Emit(Op::Constant, at, out).number_ = static_cast<int>(number.getExtValue());
      return out;
    }
    if (!slots_.contains(decl))
    {
      auto slot = Fresh();
      slots_[decl] = slot;
      global_.insert(slot);
      if (decl->getType()->isArrayType())
      {
        const auto *array = dyn_cast<VarDecl>(decl);
        slots_[decl] =
            array ? Array(*array, at) : Local(at, Family::Static, false, Bytes(decl->getType()));
        const auto *init = array ? array->getAnyInitializer() : nullptr;
        if (init && !init->isValueDependent() && decl->getType().isConstant(*context_))
        {
          InitializeText(slots_[decl], decl->getType(), *Strip(init), at);
        }
      }
      else if (const auto *var = dyn_cast<VarDecl>(decl); var && var->hasGlobalStorage())
      {
        auto &id = globals_[var->getCanonicalDecl()];
        if (!id)
        {
          id = Link(*var, linker_->globals_, linker_->next_global_);
        }
        fn_->globals_[slot] = id;
      }
      else
      {
        Emit(Op::Unknown, at, slot);
      }
    }
    const auto slot = slots_[decl];
    if (closures_.contains(slot))
    {
      Gap(at, "escaping closure", !closures_[slot].empty());
      return Unknown(at);
    }
    const auto kind = Classify(expr->getType());
    if (p_bind && !addresses_.contains(slot) && !global_.contains(slot) &&
        (IsOwner(kind) || kind == Kind::Weak || kind == Kind::Raw || kind == Kind::Borrow))
    {
      const auto address = Fresh();
      Emit(Op::FieldAddress, at, address, 0, slot);
      return address;
    }
    if (!p_bind && references_.contains(slot))
    {
      auto &use = Emit(Op::Use, at, 0, slot);
      if (expr->getType()->isArithmeticType())
      {
        use.bytes_ = Bytes(expr->getType());
      }
      if (!p_write && expr->getType()->isScalarType() && !expr->getType()->isPointerType())
      {
        return Read(slot, at, expr->getType());
      }
    }
    if ((p_bind || (expr->getType()->isRecordType() && kind == Kind::Plain)) &&
        addresses_.contains(slot))
    {
      return addresses_[slot];
    }
    return slot;
  }
  if (const auto *alloc = dyn_cast<CXXNewExpr>(expr))
  {
    const auto size = alloc->getArraySize();
    const auto count = size ? ExprSlot(*size) : 0;
    bool nullable = false;
    Slot placed = 0;
    if (alloc->getNumPlacementArgs())
    {
      nullable = alloc->getNumPlacementArgs() == 1 &&
                 alloc->getPlacementArg(0)->getType().getAsString().contains("nothrow_t");
      placed = nullable ? 0 : Place(*alloc, count);
    }
    const auto *init = alloc->getInitializer();
    const auto *record = alloc->getAllocatedType()->getAsCXXRecordDecl();
    const auto *list = dyn_cast_or_null<InitListExpr>(init);
    const auto out = placed ? placed : Fresh();
    if (!placed)
    {
      auto &op = Emit(Op::Allocate, at, out);
      op.family_ = alloc->isArray() ? Family::Array : Family::Scalar;
      op.number_ = nullable;
      op.extent_ = count;
      op.heap_destructor_ = record && record->hasDefinition() &&
                            record->hasUserDeclaredDestructor() && !record->hasTrivialDestructor();
      if (!alloc->isArray() || count)
      {
        op.bytes_ = Bytes(alloc->getAllocatedType());
      }
    }
    const int done = nullable && init ? Jump(Op::Branch, at, out) : -1;
    if (const auto *zeros = alloc->isArray() && init ? Strip(init) : nullptr;
        zeros && alloc->getAllocatedType()->isIntegerType() &&
        (isa<ImplicitValueInitExpr>(zeros) || (list && !list->getNumInits())))
    {
      auto &op = Emit(Op::Fill, at, 0, out);
      op.extent_ = count;
      op.bytes_ = Bytes(alloc->getAllocatedType());
    }
    if (list && record && !alloc->isArray())
    {
      InitializeRecord(out, *record, *list);
    }
    else if (list && alloc->isArray() && !alloc->getAllocatedType()->isIntegerType())
    {
      InitializeArray(out, alloc->getAllocatedType(), *list, 0);
    }
    else if (init)
    {
      ExprSlot(init);
    }
    if (done >= 0)
    {
      Patch(done);
    }
    return out;
  }
  if (const auto *del = dyn_cast<CXXDeleteExpr>(expr))
  {
    const auto pointer = ExprSlot(del->getArgument());
    Emit(Op::Release, at, 0, pointer).family_ = del->isArrayForm() ? Family::Array : Family::Scalar;
    return 0;
  }
  if (const auto *unary = dyn_cast<UnaryOperator>(expr))
  {
    const auto opcode = unary->getOpcode();
    if (opcode == UO_AddrOf)
    {
      if (Classify(unary->getSubExpr()->getType()) == Kind::Vector)
      {
        Gap(at, "address of vector object");
        return Unknown(at);
      }
      const auto slot = ExprSlot(unary->getSubExpr(), true);
      if (global_.contains(slot))
      {
        return Local(at, Family::Static);
      }
      return slot;
    }
    if (opcode == UO_Minus)
    {
      const auto *number = dyn_cast<IntegerLiteral>(Strip(unary->getSubExpr()));
      if (number && number->getValue().getActiveBits() <= 31 &&
          unary->getType()->isSignedIntegerType())
      {
        const auto out = Fresh();
        Emit(Op::Constant, at, out).number_ =
            -static_cast<int>(number->getValue().getLimitedValue());
        return out;
      }
      const auto source = ExprSlot(unary->getSubExpr());
      if (!unary->getType()->isIntegerType() && !unary->getType()->isFloatingType())
      {
        return Unknown(at);
      }
      const auto zero = Constant(at, 0), out = Fresh();
      auto &op = Emit(Op::Compound, at, out, zero, source);
      op.text_ = unary->getType()->isIntegerType() ? "-=" : kReal;
      op.domain_ = op.right_domain_ = Domain(unary->getType());
      return out;
    }
    auto value = ExprSlot(unary->getSubExpr(), false, unary->isIncrementDecrementOp());
    if (opcode == UO_Deref)
    {
      if (!p_bind &&
          (IsOwner(Classify(unary->getType())) || Classify(unary->getType()) == Kind::Weak))
      {
        Emit(Op::Use, at, 0, value);
        const auto slot = Fresh();
        Emit(Op::IndirectOwner, at, slot, value);
        return slot;
      }
      if (!p_bind && unary->getType()->isPointerType())
      {
        Emit(Op::Use, at, 0, value);
        const auto loaded = Fresh();
        Emit(Op::Load, at, loaded, value);
        return loaded;
      }
      if (!p_bind && !p_write && unary->getType()->isArithmeticType())
      {
        Emit(Op::Use, at, 0, value).bytes_ = Bytes(unary->getType());
        return Read(value, at, unary->getType());
      }
      return Use(value, at, p_bind || unary->getType()->isArrayType(), Bytes(unary->getType()));
    }
    if (opcode == UO_Not && unary->getType()->isIntegerType())
    {
      const auto out = Fresh();
      Emit(Op::Complement, at, out, value);
      Convert(out, out, unary->getType(), at);
      return out;
    }
    if (opcode == UO_LNot)
    {
      const auto out = Fresh();
      Emit(Op::Test, at, out, value).text_ = "==";
      return out;
    }
    if (unary->isIncrementDecrementOp())
    {
      if (unary->getType()->isIntegerType() &&
          (isa<ArraySubscriptExpr, UnaryOperator>(Strip(unary->getSubExpr())) ||
           references_.contains(value)))
      {
        Emit(Op::Clobber, at, 0, value);
        return Unknown(at);
      }
      const auto address =
          unary->getType()->isIntegerType() && VectorElement(unary->getSubExpr()) ? value : 0;
      if (address)
      {
        value = Read(address, at, unary->getType());
      }
      Slot result = value;
      if (unary->isPostfix())
      {
        result = Fresh();
        Emit(Op::Copy, at, result, value);
      }
      const bool pointer = unary->getType()->isPointerType();
      auto &op = Emit(pointer ? Op::Offset : Op::Add, at, value, value);
      if (pointer)
      {
        op.bytes_ = Bytes(unary->getType()->getPointeeType());
      }
      op.number_ = unary->isIncrementOp() ? 1 : -1;
      op.domain_ = pointer ? 0 : Domain(unary->getType());
      if (unary->getType()->isIntegerType())
      {
        Convert(value, value, unary->getType(), at);
        FitBitField(*unary->getSubExpr());
        if (address)
        {
          Emit(Op::Store, at, 0, address, value).bytes_ = Bytes(unary->getType());
        }
      }
      return address && unary->isPrefix() && (p_bind || p_write) ? address : result;
    }
    return value;
  }
  if (const auto *op = dyn_cast<BinaryOperator>(expr))
  {
    return Binary(*op, p_bind || p_write);
  }
  if (const auto *index = dyn_cast<ArraySubscriptExpr>(expr))
  {
    auto base = ExprSlot(index->getBase());
    const auto position = Index(*index->getIdx());
    const auto domain = Domain(index->getIdx()->getType());
    if (!p_bind && (index->getType()->isRecordType() || index->getType()->isPointerType()))
    {
      const auto width = Bytes(index->getType());
      auto &use = Emit(Op::Use, at, 0, base, position);
      use.bytes_ = width;
      use.domain_ = domain;
      const auto address = Fresh();
      auto &offset = Emit(Op::Offset, at, address, base, position);
      offset.bytes_ = width;
      if (!p_write && !IsOwner(Classify(index->getType())))
      {
        offset.text_ = "element read";
      }
      if (index->getType()->isPointerType() || IsOwner(Classify(index->getType())))
      {
        // Field ID zero is reserved for the value in a pointer or owner element.
        const auto element = Fresh();
        Emit(Op::Field, at, element, address);
        return element;
      }
      return address;
    }
    if (p_bind || index->getType()->isArrayType())
    {
      if (const auto num = Literal(index->getIdx()))
      {
        const auto out = Fresh();
        auto &op = Emit(Op::Offset, at, out, base);
        op.bytes_ = Bytes(index->getType());
        op.number_ = *num;
        base = out;
      }
      else
      {
        Gap(at, "symbolic element address");
      }
    }
    if (!p_bind && !p_write && index->getType()->isArithmeticType())
    {
      auto &use = Emit(Op::Use, at, 0, base, position);
      use.bytes_ = Bytes(index->getType());
      use.domain_ = domain;
      return Read(base, at, index->getType(), position);
    }
    return Use(base, at, p_bind || index->getType()->isArrayType(), Bytes(index->getType()),
               position, domain);
  }
  if (const auto *field = dyn_cast<MemberExpr>(expr))
  {
    const auto base = ExprSlot(field->getBase(), false, p_write || p_bind);
    const auto *declared = dyn_cast<FieldDecl>(field->getMemberDecl());
    const auto shift = BaseOffset(*field->getBase());
    const bool addressable = declared && !declared->isBitField() && shift &&
                             !declared->getParent()->isUnion() &&
                             !declared->getParent()->isInvalidDecl();
    const auto offset =
        addressable
            ? *shift +
                  static_cast<int>(context_->toCharUnitsFromBits(context_->getFieldOffset(declared))
                                       .getQuantity())
            : 0;
    if (field->isArrow() || !p_bind)
    {
      auto &use = Emit(Op::Use, at, 0, base);
      if (declared && !declared->getParent()->isInvalidDecl())
      {
        // Naming a member of an object uses all of it, not just its first member.
        use.maximum_ = Bytes(context_->getCanonicalTagType(declared->getParent()));
      }
      if (addressable && !p_bind && !declared->getType()->isReferenceType() &&
          !declared->getType()->isArrayType() && !declared->getType()->isRecordType())
      {
        use.text_ = "member";
        use.number_ = offset;
        use.bytes_ = Bytes(declared->getType());
      }
    }
    if (const auto type = field->getType();
        addressable && !declared->getType()->isReferenceType() &&
        (type->isArrayType() || (type->isRecordType() && Classify(type) == Kind::Plain)))
    {
      return Member(base, *declared, offset, at);
    }
    const auto member = Field(base, *field->getMemberDecl(), at, addressable ? offset : -1);
    if (p_bind)
    {
      const auto address = Fresh();
      Emit(Op::FieldAddress, at, address, base, member);
      return address;
    }
    return member;
  }
  if (const auto *thrown = dyn_cast<CXXThrowExpr>(expr))
  {
    Throw(*thrown);
    return Unknown(at);
  }
  if (const auto *lambda = dyn_cast<LambdaExpr>(expr))
  {
    for (const auto *init : lambda->capture_inits())
    {
      if (init)
      {
        Emit(Op::Escape, at, 0, ExprSlot(init));
      }
    }
    Gap(at, "escaping closure", lambda->capture_size() != 0);
    return Unknown(at);
  }
  if (const auto *call = dyn_cast<CallExpr>(expr))
  {
    return LowerCall(*call, p_bind, p_write);
  }
  if (const auto *ctor = dyn_cast<CXXConstructExpr>(expr))
  {
    return Construct(*ctor);
  }
  if (const auto *cond = dyn_cast<ConditionalOperator>(expr))
  {
    const auto kind = Classify(expr->getType());
    if (kind == Kind::Weak && cond->isGLValue())
    {
      const auto slot = PointerSlot(cond);
      if (!p_bind)
      {
        return slot;
      }
      const auto address = Fresh();
      Emit(Op::FieldAddress, at, address, 0, slot);
      return address;
    }
    const bool bind =
        (p_bind || p_write) && cond->isGLValue() && expr->getType()->isArithmeticType();
    const auto out = Temp(kind);
    const auto no = Jump(Op::Branch, at, ExprSlot(cond->getCond()));
    Assign(out, ExprSlot(cond->getTrueExpr(), bind), cond->getTrueExpr(), kind, at);
    const auto done = Jump(Op::Jump, at);
    Patch(no);
    Assign(out, ExprSlot(cond->getFalseExpr(), bind), cond->getFalseExpr(), kind, at);
    Patch(done);
    return out;
  }
  if (isa<CXXNullPtrLiteralExpr, GNUNullExpr, CXXScalarValueInitExpr, ImplicitValueInitExpr>(expr))
  {
    const auto out = Fresh();
    Emit(Op::Null, at, out);
    return out;
  }
  if (const auto *num = dyn_cast<IntegerLiteral>(expr))
  {
    if (num->getValue().getActiveBits() > 31)
    {
      return Unknown(at);
    }
    const auto out = Fresh();
    Emit(Op::Constant, at, out).number_ = static_cast<int>(num->getValue().getLimitedValue());
    return out;
  }
  if (const auto *boolean = dyn_cast<CXXBoolLiteralExpr>(expr))
  {
    const auto out = Fresh();
    Emit(Op::Constant, at, out).number_ = boolean->getValue();
    return out;
  }
  if (const auto *literal = dyn_cast<StringLiteral>(expr))
  {
    const auto slot = Local(at, Family::Static, false,
                            literal->getLength() <= 65536 ? Bytes(literal->getType()) : 0);
    if (literal->getLength() <= 65536)
    {
      InitializeText(slot, literal->getType(), *literal, at);
    }
    return slot;
  }
  if (isa<CXXThisExpr>(expr))
  {
    return self_;
  }
  if (const auto *list = dyn_cast<InitListExpr>(expr))
  {
    const auto *record = list->getType()->getAsCXXRecordDecl();
    if (record && Classify(list->getType()) == Kind::Plain && !record->isUnion())
    {
      const auto object = Local(at, Family::Stack, true, Bytes(list->getType()));
      InitializeRecord(object, *record, *list);
      return object;
    }
    Slot last = 0;
    for (const auto *child : list->inits())
    {
      last = ExprSlot(child);
    }
    if (list->getNumInits() > 1)
    {
      Gap(at, "aggregate initialization", false);
    }
    return last;
  }
  if (!isa<UnaryExprOrTypeTraitExpr, CharacterLiteral, FloatingLiteral, CXXDefaultInitExpr>(expr))
  {
    Gap(at, expr->getStmtClassName());
  }
  return Unknown(at);
}
Slot Lower::Construct(const CXXConstructExpr &p_ctor)
{
  const auto kind = Classify(p_ctor.getType());
  const auto at = p_ctor.getExprLoc();
  const auto *first = p_ctor.getNumArgs() ? p_ctor.getArg(0) : nullptr;
  const auto *prototype = p_ctor.getConstructor()->getType()->getAs<FunctionProtoType>();
  CallArguments args;
  for (unsigned i = 0; i < p_ctor.getNumArgs(); ++i)
  {
    const auto *arg = p_ctor.getArg(i);
    if (!i || !isa<CXXDefaultArgExpr>(arg))
    {
      Argument(args, arg, prototype, i);
    }
  }
  const auto source = first ? args.slots_.front() : 0;
  if (kind == Kind::String)
  {
    if (first)
    {
      Emit(Op::Use, at, 0, source);
    }
    const auto out = Local(at, Family::Stack, true);
    if (first && args.slots_.size() == 1 && isa<StringLiteral>(Strip(first)) &&
        first->getType()->isPointerType() && Bytes(first->getType()->getPointeeType()) == 1)
    {
      Emit(Op::SameLength, at, 0, out, source).kind_ = Kind::Raw;
    }
    if (const auto from = first ? Classify(first->getType()) : Kind::Plain;
        args.slots_.size() == 1 && from == Kind::String)
    {
      Emit(Op::SameLength, at, 0, out, source).kind_ = from;
      if (p_ctor.getConstructor()->isMoveConstructor())
      {
        // What the old string holds now is unspecified.
        Emit(Op::Clobber, at, 0, source);
      }
    }
    return out;
  }
  if (kind == Kind::Borrow)
  {
    const auto from = first ? Classify(first->getType()) : Kind::Plain;
    if (from == Kind::Borrow && args.slots_.size() == 1)
    {
      return Use(source, at, true);
    }
    const auto out = Fresh();
    const bool counted = args.slots_.size() == 2 && p_ctor.getArg(1)->getType()->isIntegerType();
    const bool text = args.slots_.size() == 1 && from == Kind::Raw &&
                      Bytes(first->getType()->getPointeeType()) == 1;
    auto &op = Emit(Op::View, at, out, source, counted ? args.slots_[1] : 0);
    op.text_ = !first ? "empty" : counted ? "counted" : text ? "whole" : "part";
    op.kind_ = from;
    return out;
  }
  if (kind == Kind::Vector)
  {
    Gap(at, "vector copy or move");
    return Unknown(at);
  }
  if (kind == Kind::Weak)
  {
    const auto out = Fresh();
    if (first)
    {
      Assign(out, source, first, kind, at);
    }
    else
    {
      Emit(Op::Null, at, out);
    }
    return out;
  }
  if (IsOwner(kind))
  {
    const auto out = Temp(kind);
    if (first && Classify(first->getType()) == Kind::Weak)
    {
      Gap(at, "throwing weak promotion");
      return out;
    }
    if (!first)
    {
      Emit(Op::Null, at, out);
      return out;
    }
    if (p_ctor.getNumArgs() > 1 && !isa<CXXDefaultArgExpr>(p_ctor.getArg(1)))
    {
      const auto *argument = Strip(p_ctor.getArg(1));
      if (const auto *address = dyn_cast<UnaryOperator>(argument);
          address && address->getOpcode() == UO_AddrOf)
      {
        argument = Strip(address->getSubExpr());
      }
      const auto *decl = dyn_cast<DeclRefExpr>(argument);
      const auto *deleter = decl ? dyn_cast<FunctionDecl>(decl->getDecl()) : nullptr;
      if (!deleter || !deleter->getIdentifier() || deleter->getName() != "free" ||
          (!deleter->isExternC() && !deleter->isInStdNamespace()))
      {
        Gap(at, "custom deleter or aliasing constructor");
        return out;
      }
    }
    if (kind == Kind::Unique && Deleter(p_ctor.getType()) == Family::None &&
        args.slots_.size() < 2 && !IsOwner(Classify(first->getType())))
    {
      Gap(at, "custom deleter");
      return out;
    }
    auto &op = Emit(first->isXValue() || first->isPRValue() ? Op::Move : Op::Copy, at, out, source);
    op.kind_ = kind;
    if (kind == Kind::Shared && (first->getType()->isPointerType() || args.slots_.size() > 1))
    {
      op.text_ = "adopt";
    }
    op.family_ = p_ctor.getNumArgs() > 1 && !isa<CXXDefaultArgExpr>(p_ctor.getArg(1))
                     ? Family::C
                     : Deleter(p_ctor.getType());
    return out;
  }
  if (p_ctor.getConstructor()->isTrivial() && p_ctor.getConstructor()->isCopyOrMoveConstructor())
  {
    const auto copy = Local(at, Family::Stack, true);
    Emit(Op::CopyFields, at, copy, source).bytes_ = Bytes(p_ctor.getType());
    return copy;
  }
  if (isa<CXXTemporaryObjectExpr>(&p_ctor))
  {
    if (!args.slots_.empty())
    {
      std::move(args).Attach(Emit(Op::Opaque, at, Fresh()));
    }
    else
    {
      Gap(at, "user constructor", false);
    }
    return Local(at, Family::Stack, true);
  }
  if (!p_ctor.getConstructor()->isTrivial() && (first || p_ctor.getConstructor()->isUserProvided()))
  {
    const auto result = Fresh();
    std::move(args).Attach(Emit(Op::Opaque, at, result));
    return result;
  }
  return Unknown(at);
}
// A mutable pointer reference names the caller's slot. Loading a copy here would
// leave a stale target in the caller when a helper replaces the pointer.
Slot Lower::PointerSlot(ExprPtr p_expr)
{
  Depth guard{&depth_};
  if (++depth_ > 160 || Pc() > 16000)
  {
    failed_ = true;
    return 0;
  }
  const auto *expr = Strip(p_expr);
  const auto at = expr->getExprLoc();
  if (const auto *unary = dyn_cast<UnaryOperator>(expr); unary && unary->getOpcode() == UO_Deref)
  {
    const auto address = ExprSlot(unary->getSubExpr());
    Emit(Op::Use, at, 0, address);
    const auto slot = Fresh();
    Emit(Op::IndirectOwner, at, slot, address).kind_ = Kind::Raw;
    return slot;
  }
  if (const auto *cond = dyn_cast<ConditionalOperator>(expr); cond && cond->isGLValue())
  {
    const auto address = Fresh();
    const auto no = Jump(Op::Branch, at, ExprSlot(cond->getCond()));
    Emit(Op::FieldAddress, at, address, 0, PointerSlot(cond->getTrueExpr()));
    const auto done = Jump(Op::Jump, at);
    Patch(no);
    Emit(Op::FieldAddress, at, address, 0, PointerSlot(cond->getFalseExpr()));
    Patch(done);
    const auto slot = Fresh();
    Emit(Op::IndirectOwner, at, slot, address).kind_ = Kind::Raw;
    return slot;
  }
  return ExprSlot(p_expr);
}
Slot Lower::ScalarReference(ExprPtr p_expr)
{
  // A cast to a value can materialize a separate object even when the
  // underlying expression is an lvalue of the same arithmetic type.
  const auto *source = Strip(p_expr, true, true);
  if (source->isGLValue() && !isa<MaterializeTemporaryExpr>(source))
  {
    return ExprSlot(p_expr, true);
  }
  const auto at = p_expr->getExprLoc();
  const auto input = ExprSlot(p_expr);
  const auto snapshot = Fresh();
  Emit(Op::Copy, at, snapshot, input);
  const auto address = Local(at, Family::Stack, true, Bytes(p_expr->getType()));
  Emit(Op::Bind, at, 0, address, snapshot);
  return address;
}
bool ConstScalarReference(QualType p_type)
{
  return !p_type.isNull() && p_type->isReferenceType() &&
         p_type.getNonReferenceType().isConstQualified() &&
         p_type.getNonReferenceType()->isArithmeticType();
}
void Lower::Argument(CallArguments &p_args, ExprPtr p_arg, const FunctionProtoType *p_prototype,
                     unsigned p_index, bool p_visible)
{
  const auto type = p_prototype && p_index < p_prototype->getNumParams()
                        ? p_prototype->getParamType(p_index)
                        : QualType{};
  if (p_visible && ConstScalarReference(type))
  {
    p_args.slots_.push_back(ScalarReference(p_arg));
    return;
  }
  const bool writable =
      !type.isNull() && type->isReferenceType() && !type.getNonReferenceType().isConstQualified();
  if (writable && type.getNonReferenceType()->isPointerType())
  {
    p_args.slots_.push_back(PointerSlot(p_arg));
    p_args.mutable_pointers_.push_back(p_args.slots_.back());
    return;
  }
  p_args.slots_.push_back(ExprSlot(p_arg));
  if (writable && (Classify(type) == Kind::Borrow || Classify(type) == Kind::Weak))
  {
    // The callee can redirect the view or observer.
    p_args.mutable_pointers_.push_back(p_args.slots_.back());
  }
  if (writable && type.getNonReferenceType()->isArithmeticType())
  {
    // A read of an element is a temporary value. Binding the callee to that
    // slot would silently lose its writes to the underlying storage.
    const auto *ref = dyn_cast<DeclRefExpr>(Strip(p_arg));
    if (type->isLValueReferenceType() && ((!ref && !isa<MemberExpr>(Strip(p_arg))) ||
                                          (ref && slots_.contains(ref->getDecl()) &&
                                           references_.contains(slots_.at(ref->getDecl())))))
    {
      Gap(p_arg->getExprLoc(), "indirect mutable argument");
    }
    p_args.mutable_scalars_.push_back(p_args.slots_.back());
  }
}
// Headers and macros often reach a library function through its builtin name.
static std::string LibraryName(const FunctionDecl &p_callee)
{
  llvm::StringRef name = p_callee.getIdentifier() ? p_callee.getName() : "";
  return name.consume_front("__builtin_") ? name.str() : p_callee.getNameAsString();
}
Slot Lower::LowerCall(const CallExpr &p_call, bool p_bind, bool p_write)
{
  const auto at = p_call.getExprLoc();
  const auto *callee = p_call.getDirectCallee();
  if (const auto *op = dyn_cast<CXXOperatorCallExpr>(&p_call);
      op && op->getOperator() == OO_Call && op->getNumArgs() && callee &&
      isa<CXXMethodDecl>(callee) && cast<CXXMethodDecl>(callee)->getParent()->isLambda())
  {
    return Invoke(*op, p_bind);
  }
  const auto name = callee ? LibraryName(*callee) : std::string{};
  const bool standard = callee && callee->isInStdNamespace();
  const auto kind = Classify(p_call.getType());
  const auto *member = dyn_cast<CXXMemberCallExpr>(&p_call);
  const auto *object = member ? member->getImplicitObjectArgument() : nullptr;
  auto receiver = object ? ExprSlot(object) : 0;
  auto owner_type = object ? Classify(Strip(object)->getType()) : Kind::Plain;
  if (owner_type == Kind::Raw && Classify(Strip(object)->getType()->getPointeeType()) == Kind::Weak)
  {
    const auto address = receiver;
    receiver = Fresh();
    Emit(Op::Use, at, 0, address);
    Emit(Op::IndirectOwner, at, receiver, address);
    owner_type = Kind::Weak;
  }
  const auto *method = dyn_cast_or_null<CXXMethodDecl>(callee);
  const bool record_receiver =
      owner_type == Kind::Plain ||
      (owner_type == Kind::Raw &&
       Classify(Strip(object)->getType()->getPointeeType()) == Kind::Plain);
  const bool visible =
      callee && !standard &&
      ((!member && (!method || method->isStatic())) ||
       (method && member && !method->isVariadic() && !method->isVirtual() && !method->isStatic() &&
        record_receiver && !context_->getSourceManager().isInSystemHeader(method->getLocation())));
  const auto callee_type = callee ? callee->getType() : p_call.getCallee()->getType();
  const auto signature = callee_type->isPointerType() ? callee_type->getPointeeType() : callee_type;
  const auto *prototype = signature->getAs<FunctionProtoType>();
  const unsigned offset = isa<CXXOperatorCallExpr>(p_call) && method && !method->isStatic() ? 1 : 0;
  CallArguments arguments;
  auto &args = arguments.slots_;
  for (unsigned i = 0; i < p_call.getNumArgs(); ++i)
  {
    const auto *arg = p_call.getArg(i);
    if (isa<CXXDefaultArgExpr>(arg) && !visible)
    {
      continue;
    }
    if (i < offset)
    {
      args.push_back(ExprSlot(arg));
      continue;
    }
    Argument(arguments, arg, prototype, i - offset, visible);
  }
  const auto first = args.empty() ? 0 : args.front();
  const auto second = args.size() > 1 ? args[1] : 0;
  const bool subscript = callee && callee->getOverloadedOperator() == OO_Subscript && offset &&
                         Classify(p_call.getArg(0)->getType()) == Kind::Vector;
  if (owner_type == Kind::Vector || subscript)
  {
    const auto base = subscript ? first : receiver;
    const auto index = subscript ? second : first;
    if (!subscript && name != "data" && name != "size" && name != "capacity" && name != "empty" &&
        name != "front" && name != "back" && name != "reserve" && name != "push_back" &&
        name != "clear" && name != "resize")
    {
      Gap(at, "unsupported vector operation");
      return Unknown(at);
    }
    const auto out = Fresh();
    auto &op = Emit(Op::Vector, at, out, base, index);
    op.text_ = subscript ? "index" : name;
    if (name == "push_back" || (name == "resize" && second))
    {
      op.args_ = {name == "push_back" ? first : second};
    }
    if (subscript || name == "front" || name == "back")
    {
      const auto width = Bytes(p_call.getType());
      Emit(Op::Use, at, 0, out).bytes_ = width;
      if (!p_bind && !p_write)
      {
        return Read(out, at, p_call.getType());
      }
    }
    return out;
  }
  if (callee && callee->getBuiltinID() && name == "alloca")
  {
    const auto out = Fresh();
    auto &op = Emit(Op::StackAllocate, at, out);
    op.family_ = Family::Stack;
    op.bytes_ = 1;
    op.extent_ = first;
    return out;
  }
  if (callee && callee->isNoReturn())
  {
    if ((!standard && !callee->isExternC()) || !handlers_.empty())
    {
      // It can leave by throwing, and that path is not followed.
      Gap(at, "opaque call", false);
    }
    Emit(Op::Terminate, at);
    return 0;
  }
  if (callee && callee->isReplaceableGlobalAllocationFunction())
  {
    const auto form = callee->getOverloadedOperator();
    const auto family =
        form == OO_Array_New || form == OO_Array_Delete ? Family::Array : Family::Scalar;
    if (form == OO_Delete || form == OO_Array_Delete)
    {
      Emit(Op::Release, at, 0, first).family_ = family;
      return 0;
    }
    const auto out = Fresh();
    auto &op = Emit(Op::Allocate, at, out);
    op.family_ = family;
    op.bytes_ = 1;
    op.extent_ = first;
    op.number_ =
        std::ranges::any_of(callee->parameters(), [](const ParmVarDecl *p_arg)
                            { return p_arg->getType().getAsString().contains("nothrow_t"); });
    return out;
  }
  if (callee && callee->getOverloadedOperator() == OO_LessLess && args.size() == 2 && standard)
  {
    // Formatted output reads its operand and keeps nothing.
    const auto *stream = Strip(p_call.getArg(0))->getType()->getAsCXXRecordDecl();
    const auto type = p_call.getArg(1)->getType();
    if (stream && stream->isInStdNamespace() && stream->getIdentifier() &&
        stream->getName() != "byte")
    {
      if (type->isPointerType() && type->getPointeeType()->isAnyCharacterType())
      {
        const auto width = Bytes(type->getPointeeType());
        Emit(Op::Use, at, 0, second).bytes_ = width;
        Emit(Op::Length, at, 0, second).bytes_ = width;
      }
      else if (const auto value = Classify(type); value == Kind::String || value == Kind::Borrow)
      {
        Emit(Op::Use, at, 0, second);
      }
      return first;
    }
  }
  // C++ headers declare some C functions as overloads with C++ linkage.
  const bool global = callee && callee->getDeclContext()->getRedeclContext()->isTranslationUnit() &&
                      context_->getSourceManager().isInSystemHeader(callee->getLocation());
  if (callee && (standard || callee->isExternC() || global))
  {
    const auto width =
        args.empty() || !callee->getNumParams() ||
                !callee->getParamDecl(0)->getType()->isPointerType()
            ? 1
            : std::max(1, Bytes(callee->getParamDecl(0)->getType()->getPointeeType()));
    if ((name == "strlen" || name == "wcslen") && args.size() == 1 &&
        p_call.getType()->isIntegerType())
    {
      Emit(Op::Use, at, 0, first).bytes_ = width;
      const auto out = Fresh();
      Emit(Op::Length, at, out, first).bytes_ = width;
      return out;
    }
    if ((name == "strdup" || name == "wcsdup") && args.size() == 1 &&
        p_call.getType()->isPointerType())
    {
      return TextCall(p_call, "duplicate", args, width);
    }
    if (args.size() == 2 && (name == "strcpy" || name == "wcscpy"))
    {
      return TextCall(p_call, "copy", args, width);
    }
    if (args.size() == 3 && (name == "strncpy" || name == "wcsncpy"))
    {
      return TextCall(p_call, "copy", args, width);
    }
    if ((args.size() == 2 && (name == "strcat" || name == "wcscat")) ||
        (args.size() == 3 && (name == "strncat" || name == "wcsncat")))
    {
      return TextCall(p_call, "append", args, width);
    }
    if ((name == "memcpy" || name == "memmove" || name == "memset" || name == "wmemcpy" ||
         name == "wmemmove" || name == "wmemset") &&
        args.size() == 3)
    {
      const bool fill = name.ends_with("set");
      const auto bytes = Scale(args[2], width, at);
      Emit(Op::Use, at, 0, first).extent_ = bytes;
      if (!fill)
      {
        Emit(Op::Use, at, 0, second).extent_ = bytes;
      }
      auto &write = Emit(Op::Clobber, at, 0, first);
      write.extent_ = bytes;
      write.text_ = fill ? write.text_ : "bytes";
      if (const auto value = Literal(p_call.getArg(1)); fill && value == 0)
      {
        write.text_ = "zero";
        const auto type = Strip(p_call.getArg(0))->getType();
        write.length_ = type->isPointerType() ? Bytes(type->getPointeeType()) : 0;
      }
      const auto element = [&](unsigned p_index)
      {
        const auto type = Strip(p_call.getArg(p_index))->getType();
        const auto *array = context_->getAsArrayType(type);
        return array                   ? array->getElementType()
               : type->isPointerType() ? type->getPointeeType()
                                       : QualType{};
      };
      const auto to = element(0), from = element(1);
      if (!fill && !to.isNull() && to->isPointerType() && !from.isNull() && from->isPointerType())
      {
        write.b_ = second;
        write.bytes_ = Bytes(to);
      }
      auto &text = Emit(fill ? Op::Fill : Op::CopyText, at, 0, first, second);
      text.extent_ = fill ? args[2] : bytes;
      text.bytes_ = width;
      if (!fill)
      {
        text.text_ = "bytes";
      }
      return first;
    }
    if (name == "free")
    {
      Emit(Op::Release, at, 0, first).family_ = Family::C;
      return 0;
    }
    if (name == "malloc" || name == "aligned_alloc" || name == "calloc" || name == "realloc")
    {
      const auto out = Fresh();
      if (name == "realloc" && args.size() > 1)
      {
        if (const auto *size = dyn_cast<IntegerLiteral>(Strip(p_call.getArg(1)));
            size && size->getValue().isZero())
        {
          Gap(at, "zero size realloc");
          return out;
        }
      }
      auto bytes = name == "malloc" ? first : second;
      if (name == "calloc")
      {
        bytes = Fresh();
        Emit(Op::Multiply, at, bytes, first, second);
      }
      auto &op = Emit(name == "realloc" ? Op::Resize : Op::Allocate, at, out, first, second);
      op.bytes_ = bytes ? 1 : 0;
      op.extent_ = bytes;
      op.family_ = Family::C;
      op.number_ = 1;
      if (name == "calloc")
      {
        auto &fill = Emit(Op::Fill, at, 0, out);
        fill.extent_ = bytes;
        fill.bytes_ = 1;
      }
      return out;
    }
    if (const auto result = LibraryCall(p_call, args))
    {
      return *result;
    }
  }
  if (standard && (name == "move" || name == "forward"))
  {
    return first;
  }
  if (standard && (name == "make_shared" || name == "make_unique"))
  {
    const auto out = Temp(kind);
    auto &op = Emit(Op::Allocate, at, out);
    op.kind_ = kind;
    op.family_ = kind == Kind::Shared ? Family::Managed : Deleter(p_call.getType());
    if (const auto *spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(
            p_call.getType()->getAsCXXRecordDecl()))
    {
      const auto type = spec->getTemplateArgs()[0].getAsType();
      if (type->isIncompleteArrayType() && first)
      {
        op.bytes_ = Bytes(context_->getAsArrayType(type)->getElementType());
        op.extent_ = first;
      }
      const auto *record = context_->getBaseElementType(type)->getAsCXXRecordDecl();
      if (record && !args.empty() && !type->isArrayType())
      {
        std::move(arguments).Attach(Emit(Op::Opaque, at, Fresh()));
      }
      else if (record && record->hasDefinition() && record->hasUserDeclaredDestructor() &&
               !record->hasTrivialDestructor())
      {
        Gap(at, "heap destructor", false);
      }
    }
    return out;
  }
  if (standard && name == "swap")
  {
    Swap(first, second, at);
    return 0;
  }
  if (const auto *op = dyn_cast<CXXOperatorCallExpr>(&p_call); op && !args.empty())
  {
    const auto lhs = Classify(Strip(op->getArg(0))->getType());
    if (args.size() == 2 &&
        (op->getOperator() == OO_EqualEqual || op->getOperator() == OO_ExclaimEqual) &&
        ((IsOwner(lhs) && op->getArg(1)->getType()->isNullPtrType()) ||
         (IsOwner(Classify(op->getArg(1)->getType())) &&
          op->getArg(0)->getType()->isNullPtrType())))
    {
      const auto out = Fresh();
      Emit(Op::Test, at, out, IsOwner(lhs) ? first : second).text_ =
          op->getOperator() == OO_EqualEqual ? "==" : "!=";
      return out;
    }
    if (standard && args.size() == 2 &&
        (op->getOperator() == OO_EqualEqual || op->getOperator() == OO_ExclaimEqual))
    {
      if (const auto match = Match(*op->getArg(0), first, *op->getArg(1), second, at))
      {
        Emit(Op::Use, at, 0, first);
        Emit(Op::Use, at, 0, second);
        const auto out = Fresh();
        Emit(Op::Test, at, out, *match).text_ = op->getOperator() == OO_EqualEqual ? "==" : "!=";
        return out;
      }
    }
    if (IsOwner(lhs) || lhs == Kind::Weak || lhs == Kind::Borrow || lhs == Kind::String)
    {
      if (op->getOperator() == OO_Equal && args.size() == 2)
      {
        if (lhs == Kind::String)
        {
          Gap(at, "string mutation");
          return first;
        }
        Assign(first, second, op->getArg(1), lhs, at);
        return first;
      }
      if (op->getOperator() == OO_Star || op->getOperator() == OO_Subscript ||
          op->getOperator() == OO_Arrow)
      {
        if (op->getOperator() == OO_Subscript && IsOwner(lhs))
        {
          return Use(first, at, p_bind, Bytes(p_call.getType()), second);
        }
        return Use(first, at, p_bind);
      }
    }
  }
  if (member && object && (!method || !method->isStatic()))
  {
    if (isa_and_nonnull<CXXDestructorDecl>(callee))
    {
      Emit(Op::EndObject, at, 0, receiver).bytes_ =
          Bytes(object->getType()->isPointerType() ? object->getType()->getPointeeType()
                                                   : object->getType());
      return 0;
    }
    if (owner_type == Kind::Weak)
    {
      if (name == "reset")
      {
        Emit(Op::Null, at, receiver);
        return 0;
      }
      if (name == "swap")
      {
        Swap(receiver, first, at);
        return 0;
      }
      if (name == "expired" || name == "lock")
      {
        const auto out = Temp(kind);
        Emit(name == "lock" ? Op::LockWeak : Op::Expired, at, out, receiver).kind_ = kind;
        return out;
      }
      Gap(at, "unknown weak observer operation");
      return Unknown(at);
    }
    if (IsOwner(owner_type))
    {
      if (name == "get")
      {
        return Use(receiver, at, true);
      }
      if (name == "release")
      {
        const auto out = Fresh();
        Emit(Op::Detach, at, out, receiver);
        return out;
      }
      if (name == "reset")
      {
        if (args.size() > 1)
        {
          Gap(at, "custom reset deleter");
          return 0;
        }
        auto &op = Emit(Op::Reset, at, receiver, first);
        op.kind_ = owner_type;
        op.family_ = Deleter(Strip(object)->getType());
        if (owner_type == Kind::Shared && first)
        {
          op.text_ = "adopt";
        }
        return 0;
      }
      if (name == "swap")
      {
        Swap(receiver, first, at);
        return 0;
      }
      if (name == "operator bool")
      {
        return receiver;
      }
    }
    if (owner_type == Kind::String || owner_type == Kind::Borrow)
    {
      if (owner_type == Kind::Borrow && name == "swap" && first)
      {
        Swap(receiver, first, at);
        return 0;
      }
      if (owner_type == Kind::Borrow &&
          (name == "substr" || name == "remove_prefix" || name == "remove_suffix"))
      {
        if (args.empty())
        {
          return Use(receiver, at, true);
        }
        const auto out = name == "substr" ? Fresh() : receiver;
        auto &op = Emit(Op::View, at, out, receiver, first);
        op.kind_ = owner_type;
        op.text_ = "cut";
        op.extent_ = second;
        if (name != "remove_suffix")
        {
          const auto *view = cast<ClassTemplateSpecializationDecl>(method->getParent());
          op.bytes_ = Bytes(view->getTemplateArgs()[0].getAsType());
        }
        return out;
      }
      if (name == "data" || name == "c_str" || kind == Kind::Borrow)
      {
        const auto out = Fresh();
        auto &op = Emit(Op::View, at, out, receiver);
        op.kind_ = owner_type;
        op.text_ = kind == Kind::Borrow && owner_type == Kind::String ? "whole" : "part";
        return out;
      }
      if (owner_type == Kind::Borrow && method && !method->isConst())
      {
        // It keeps looking at the same text, but not at the same part.
        auto &op = Emit(Op::View, at, receiver, receiver, first);
        op.kind_ = owner_type;
        op.text_ = "part";
      }
      if (name == "front" || name == "back" || name == "at")
      {
        return Use(receiver, at, p_bind);
      }
      if (name == "size" || name == "length")
      {
        const auto out = Fresh();
        auto &op = Emit(Op::Unknown, at, out, receiver);
        op.text_ = "length";
        op.kind_ = owner_type;
        return out;
      }
      if (name == "empty")
      {
        const auto length = Fresh();
        const auto out = Fresh();
        auto &size = Emit(Op::Unknown, at, length, receiver);
        size.text_ = "length";
        size.kind_ = owner_type;
        auto &op = Emit(Op::Test, at, out, length);
        op.text_ = "==";
        op.number_ = 0;
        return out;
      }
    }
    if (object->getType()->isPointerType() || owner_type == Kind::Plain)
    {
      auto &use = Emit(Op::Use, at, 0, receiver);
      if (method && !method->getParent()->isInvalidDecl())
      {
        use.maximum_ = Bytes(context_->getCanonicalTagType(method->getParent()));
      }
    }
    args.push_back(receiver);
  }
  if (method && method->isTrivial() && args.size() == 2 && isa<CXXOperatorCallExpr>(p_call) &&
      (method->isCopyAssignmentOperator() || method->isMoveAssignmentOperator()) &&
      !method->getParent()->isUnion())
  {
    const auto bytes = Bytes(context_->getCanonicalTagType(method->getParent()));
    Emit(Op::Use, at, 0, second);
    Emit(Op::Use, at, 0, first);
    auto &op = Emit(Op::CopyFields, at, first, second);
    op.bytes_ = bytes;
    op.text_ = "assign";
    return first;
  }
  const auto out = Fresh();
  if (p_call.getNumArgs() > 1 &&
      std::ranges::count_if(p_call.arguments(), [&](const Expr *p_arg)
                            { return p_arg->HasSideEffects(*context_); }) > 1)
  {
    Gap(at, "unspecified argument evaluation order");
  }
  // A value read through a pointer does not give the callee the pointer.
  // Keep references, variadics and pointer-to-integer casts on the opaque path.
  if (visible && !member && !callee->hasBody() && !callee->isVariadic() && !callee->isNoReturn() &&
      !args.empty() && callee->getReturnType()->isVoidType() &&
      std::ranges::all_of(callee->parameters(), [](const ParmVarDecl *p_arg)
                          { return p_arg->getType()->isArithmeticType(); }) &&
      std::ranges::all_of(p_call.arguments(), [](ExprPtr p_arg)
                          { return Strip(p_arg)->getType()->isArithmeticType(); }))
  {
    auto &op = Emit(Op::Call, at, out);
    op.number_ = Id(*callee);
    op.text_ = "external scalar call";
    op.args_ = std::move(args);
    return out;
  }
  if (visible && method)
  {
    const auto *definition = method->getDefinition();
    if (definition && !definition->isDependentContext() &&
        !context_->getSourceManager().isInSystemHeader(definition->getLocation()) &&
        !program_.contains(Id(*definition)))
    {
      pending_.push_back(definition);
    }
  }
  auto &op = Emit(visible ? Op::Call : Op::Opaque, at, out);
  op.number_ = visible ? Id(*callee) : 0;
  op.origin_ = callee ? Id(*callee) : 0;
  if (evidence && callee)
  {
    op.text_ = callee->getQualifiedNameAsString();
  }
  // An address of incomplete or void type is often only a key.
  for (unsigned i = offset; prototype && i < p_call.getNumArgs() && i < args.size(); ++i)
  {
    const auto type =
        i - offset < prototype->getNumParams() ? prototype->getParamType(i - offset) : QualType{};
    if (!type.isNull() && type->isPointerType() && Bytes(type->getPointeeType()))
    {
      op.pointees_.push_back(args[i]);
    }
  }
  std::move(arguments).Attach(op);
  return CallResult(out, p_call, p_bind);
}
// The construction is an access to the whole object, even without an initializer.
Slot Lower::Place(const CXXNewExpr &p_new, Slot p_count)
{
  const auto at = p_new.getExprLoc();
  if (!p_new.getOperatorNew()->isReservedGlobalPlacementOperator())
  {
    for (const auto *arg : p_new.placement_arguments())
    {
      Emit(Op::Escape, at, 0, ExprSlot(arg));
    }
    Gap(at, "placement construction", false);
    return Unknown(at);
  }
  const auto address = ExprSlot(p_new.getPlacementArg(0));
  const auto bytes = Bytes(p_new.getAllocatedType());
  if (bytes)
  {
    const auto size = p_count ? Scale(p_count, bytes, at) : Constant(at, bytes);
    Emit(Op::Use, at, 0, address).extent_ = size;
  }
  const auto out = Fresh();
  auto &op = Emit(Op::Construct, at, out, address);
  op.bytes_ = bytes;
  op.extent_ = p_count;
  return out;
}
Slot Lower::TextCall(const CallExpr &p_call, llvm::StringRef p_mode,
                     const std::vector<Slot> &p_args, int p_width)
{
  const auto at = p_call.getExprLoc();
  const bool duplicate = p_mode == "duplicate";
  const auto limit = p_args.size() > 2 ? p_args[2] : 0;
  const auto source = duplicate ? p_args[0] : p_args[1];
  const auto use = [&](Slot p_slot)
  {
    // With a zero limit nothing is accessed. The engine checks the exact extent.
    auto &op = Emit(Op::Use, at, 0, p_slot);
    op.bytes_ = limit ? 0 : p_width;
    op.extent_ = 0;
  };
  auto target = p_args[0];
  if (duplicate)
  {
    use(source);
    const auto length = Fresh();
    Emit(Op::Length, at, length, source).bytes_ = p_width;
    const auto count = Fresh();
    Emit(Op::Add, at, count, length).number_ = 1;
    target = Fresh();
    auto &op = Emit(Op::Allocate, at, target);
    op.family_ = Family::C;
    op.number_ = 1;
    op.bytes_ = p_width;
    op.extent_ = count;
  }
  else
  {
    use(target);
    use(source);
  }
  auto &op = Emit(Op::CopyText, at, 0, target, source);
  op.text_ = duplicate ? "copy" : p_mode.str();
  op.bytes_ = p_width;
  op.extent_ = limit;
  return target;
}
std::optional<Slot> Lower::FormatCall(const CallExpr &p_call, const FormatRule &p_rule,
                                      const std::vector<Slot> &p_args)
{
  const auto at = p_call.getExprLoc();
  const auto position = static_cast<size_t>(p_rule.format_);
  if (p_args.size() <= position)
  {
    return std::nullopt;
  }
  std::string text;
  const auto *literal = dyn_cast<StringLiteral>(Strip(p_call.getArg(p_rule.format_)));
  for (unsigned i = 0; literal && i < literal->getLength(); ++i)
  {
    const auto unit = literal->getCodeUnit(i);
    text.push_back(unit < 128 ? static_cast<char>(unit) : '?');
  }
  const auto wide_bytes = Bytes(context_->WideCharTy);
  if (p_rule.scan_)
  {
    if (p_rule.format_)
    {
      Emit(Op::Use, at, 0, p_args[0]);
    }
    const auto pieces = literal ? ParseScan(text) : std::nullopt;
    for (auto i = position + 1; i < p_args.size(); ++i)
    {
      const auto index = i - position - 1;
      const auto piece = pieces && index < pieces->size() ? (*pieces)[index] : ScanPiece{};
      auto &use = Emit(Op::Use, at, 0, p_args[i]);
      if (piece.kind_ == 's')
      {
        // The width leaves out the terminator.
        use.bytes_ = (piece.width_ + 1) * (piece.wide_ ? wide_bytes : 1);
      }
      else if (piece.kind_ == 'c')
      {
        use.bytes_ = piece.width_ * (piece.wide_ ? wide_bytes : 1);
      }
      else if (piece.kind_ == 'u')
      {
        use.text_ = "unbounded";
        use.bytes_ = piece.wide_ ? wide_bytes : 1;
      }
      Emit(Op::Clobber, at, 0, p_args[i]).text_ = piece.kind_ == 'd' ? "input" : "clobber";
    }
    return Unknown(at);
  }
  const auto format = literal && !text.contains('\0') ? ParseFormat(text) : std::nullopt;
  const auto width = static_cast<int>(literal ? literal->getCharByteWidth() : 1);
  std::vector<Slot> strings, numbers;
  bool exact = format && format->exact_;
  int minimum = format ? format->minimum_ : 0;
  for (size_t i = 0; format && i < format->pieces_.size(); ++i)
  {
    const auto index = position + 1 + i;
    if (index >= p_args.size())
    {
      return std::nullopt;
    }
    const auto [kind, wide] = format->pieces_[i];
    if (kind == 'n')
    {
      Emit(Op::Clobber, at, 0, p_args[index]);
    }
    if (kind != 's' && kind != 'r')
    {
      const auto from = p_call.getArg(index)->IgnoreImpCasts()->getType();
      if (kind != 'n' && kind != 'c' && from->isIntegralOrEnumerationType())
      {
        // The argument may have been promoted from a type with fewer digits.
        const auto number = Fresh();
        Convert(number, p_args[index], p_call.getArg(index)->getType(), at, from);
        numbers.push_back(number);
        exact &= (kind == 'u') == from->isUnsignedIntegerType();
      }
      else
      {
        exact = false;
      }
      continue;
    }
    const auto type = p_call.getArg(index)->getType();
    const auto unit = wide ? wide_bytes : 1;
    // C has no wide character type of its own, only an integer of the same size.
    if (!type->isPointerType() || !type->getPointeeType()->isIntegerType() ||
        Bytes(type->getPointeeType()) != unit)
    {
      exact = false;
      continue;
    }
    Emit(Op::Use, at, 0, p_args[index]).bytes_ = unit;
    if (kind == 's' && unit == width && p_rule.destination_ >= 0)
    {
      strings.push_back(p_args[index]);
      continue;
    }
    // Converting between character widths can change the count.
    exact = false;
    if (kind == 's')
    {
      Emit(Op::Length, at, 0, p_args[index]).bytes_ = unit;
    }
  }
  if (p_rule.destination_ < 0)
  {
    return Unknown(at);
  }
  const auto out = Fresh();
  auto &op = Emit(Op::Format, at, out, p_args[p_rule.destination_]);
  op.args_ = std::move(strings);
  op.numbers_ = std::move(numbers);
  op.length_ = minimum;
  op.number_ = exact;
  op.maximum_ = format ? format->maximum_ : -1;
  op.bytes_ = width;
  op.extent_ = p_rule.limit_ >= 0 ? p_args[p_rule.limit_] : 0;
  return out;
}
std::optional<Slot> Lower::LibraryCall(const CallExpr &p_call, const std::vector<Slot> &p_args)
{
  const auto *callee = p_call.getDirectCallee();
  const auto at = p_call.getExprLoc();
  if (!callee->getIdentifier() ||
      (!callee->getBuiltinID() &&
       !context_->getSourceManager().isInSystemHeader(callee->getCanonicalDecl()->getLocation())) ||
      p_args.size() != p_call.getNumArgs())
  {
    return std::nullopt;
  }
  if (const auto *format = FindFormatRule(LibraryName(*callee)))
  {
    return FormatCall(p_call, *format, p_args);
  }
  const auto result = [&](bool p_input)
  {
    const auto out = Unknown(at);
    auto &op = fn_->code_.back();
    op.origin_ = Id(*callee);
    if (p_input)
    {
      op.text_ = "input";
    }
    return out;
  };
  if (const auto name = LibraryName(*callee);
      p_args.size() == 1 && (name == "abs" || name == "labs" || name == "llabs"))
  {
    const auto zero = Fresh();
    Emit(Op::Constant, at, zero);
    const auto out = Fresh();
    auto &op = Emit(Op::Compound, at, out, p_args[0], zero);
    op.text_ = "abs";
    op.domain_ = Domain(p_call.getArg(0)->getType());
    return out;
  }
  const auto *rule = FindLibraryRule(LibraryName(*callee));
  if (!rule || rule->arguments_.size() < p_args.size())
  {
    // A C function that receives only numbers has no way to reach our objects.
    const bool scalar = callee->isExternC() && !callee->isVariadic() &&
                        std::ranges::all_of(callee->parameters(), [](const ParmVarDecl *p_arg)
                                            { return p_arg->getType()->isArithmeticType(); });
    return scalar ? std::optional(result(false)) : std::nullopt;
  }
  for (size_t i = 0; i < p_args.size(); ++i)
  {
    const auto &[effect, count, scale] = rule->arguments_[i];
    const auto type = p_call.getArg(i)->getType();
    if (effect == ArgumentEffect::None || !type->isPointerType())
    {
      continue;
    }
    const auto parameter = callee->getParamDecl(i)->getType();
    const auto width =
        parameter->isPointerType() && parameter->getPointeeType()->isAnyCharacterType()
            ? Bytes(parameter->getPointeeType())
            : 1;
    Slot bytes = 0;
    if (count >= 0)
    {
      bytes = Scale(p_args[count], width, at);
      if (scale >= 0)
      {
        const auto product = Fresh();
        Emit(Op::Multiply, at, product, bytes, p_args[scale]);
        bytes = product;
      }
    }
    if (effect == ArgumentEffect::End)
    {
      if (Literal(p_call.getArg(i)) != 0)
      {
        const auto end = Alias(p_args[0], "inside", false, at);
        auto &store = Emit(Op::Store, at, 0, p_args[i], end);
        store.kind_ = Kind::Raw;
        store.bytes_ = Bytes(context_->VoidPtrTy);
        store.text_ = "optional";
      }
      continue;
    }
    auto &use = Emit(Op::Use, at, 0, p_args[i]);
    use.extent_ = bytes;
    use.bytes_ = effect == ArgumentEffect::ReadString ? width : 0;
    if (effect == ArgumentEffect::WriteUnknown)
    {
      use.text_ = "unbounded";
      use.bytes_ = width;
    }
    if (effect == ArgumentEffect::ReadString)
    {
      Emit(Op::Length, at, 0, p_args[i]).bytes_ = width;
    }
    else if (effect != ArgumentEffect::Read)
    {
      Emit(Op::Clobber, at, 0, p_args[i]).extent_ = bytes;
    }
  }
  if (rule->result_ != LibraryResult::Unrelated)
  {
    return Alias(p_args[0], rule->result_ == LibraryResult::Same ? "same" : "inside", true, at);
  }
  if (LibraryName(*callee) == "strcmp")
  {
    if (const auto match = Match(*p_call.getArg(0), p_args[0], *p_call.getArg(1), p_args[1], at))
    {
      return *match;
    }
  }
  return result(rule->input_result_);
}
Slot Lower::Alias(Slot p_source, const char *p_place, bool p_nullable, SourceLocation p_at)
{
  const auto out = Fresh();
  auto &op = Emit(Op::Alias, p_at, out, p_source);
  op.text_ = p_place;
  op.number_ = p_nullable;
  return out;
}
void Lower::BuildFunction(const FunctionDecl &p_decl, bool p_root)
{
  // The PCM can spell the same path differently, making one body look ambiguous.
  if (p_decl.isFromASTFile() && p_decl.isInNamedModule())
  {
    return;
  }
  auto id = Id(p_decl);
  const auto at_name = At(p_decl.getLocation());
  if (const auto known = program_.find(id); known != program_.end())
  {
    // A header gives every file the same body, which needs one analysis.
    if (known->second.at_ == at_name || known->second.unit_ == linker_->units_)
    {
      return;
    }
    linker_->ambiguous_.insert(id);
    id = linker_->next_function_++;
    moved_[ids_[p_decl.getCanonicalDecl()]] = id;
    ids_[p_decl.getCanonicalDecl()] = id;
  }
  built_.push_back(id);
  fn_ = &program_[id];
  fn_->at_ = at_name;
  const auto &sources = context_->getSourceManager();
  fn_->unit_ = sources.isWrittenInMainFile(sources.getExpansionLoc(p_decl.getLocation()))
                   ? linker_->units_
                   : 0;
  fn_->name_ = p_decl.getQualifiedNameAsString();
  fn_->root_ = p_root &&
               (headers || context_->getSourceManager().isWrittenInMainFile(
                               context_->getSourceManager().getExpansionLoc(p_decl.getLocation())));
  const bool shared = !isa<CXXMethodDecl>(p_decl) && (p_decl.hasExternalFormalLinkage() ||
                                                      p_decl.getFormalLinkage() == Linkage::Module);
  if (fn_->root_ || shared)
  {
    const auto symbol = [this](const NamedDecl &p_name)
    {
      if (const auto *fn = dyn_cast<FunctionDecl>(&p_name))
      {
        return Id(*fn);
      }
      const auto &var = cast<VarDecl>(p_name);
      auto &global = globals_[var.getCanonicalDecl()];
      if (!global)
      {
        global = Link(var, linker_->globals_, linker_->next_global_);
      }
      return global;
    };
    auto trace = LowerThreads(*context_, p_decl, symbol, fn_->root_, evidence);
    if (trace.candidate_ || shared)
    {
      linker_->threads_.emplace(id, std::move(trace));
    }
  }
  closures_.clear();
  slots_.clear();
  addresses_.clear();
  global_.clear();
  references_.clear();
  self_ = 0;
  temps_.clear();
  locals_.clear();
  failed_ = false;
  const auto result = p_decl.getReturnType();
  fn_->boolean_result_ = result->isBooleanType();
  fn_->result_ = result->isReferenceType() ? Kind::Reference : Classify(result);
  result_ = Fresh();
  if (captures_.contains(&p_decl))
  {
    for (const auto &[capture, indirect] : captures_.at(&p_decl))
    {
      const auto slot = Fresh();
      slots_[capture] = slot;
      if (indirect)
      {
        references_.insert(slot);
      }
      // The captured value and the address of its storage have different lifetimes.
      fn_->parameters_.push_back({slot, Classify(capture->getType()), true});
      const auto address = Fresh();
      addresses_[slot] = address;
      fn_->parameters_.push_back({address, Kind::Raw, false});
    }
  }
  else if (const auto *method = dyn_cast<CXXMethodDecl>(&p_decl); method && !method->isStatic())
  {
    self_ = Fresh();
  }
  for (const auto *param : p_decl.parameters())
  {
    const auto type = param->getType();
    const auto kind = Classify(type);
    const auto slot = Fresh();
    slots_[param] = slot;
    fn_->parameters_.push_back({slot, kind, type->isReferenceType()});
    if (ConstScalarReference(type))
    {
      references_.insert(slot);
    }
    if (type->isReferenceType() && type.getNonReferenceType()->isRecordType() &&
        kind == Kind::Plain)
    {
      Emit(Op::Local, param->getLocation(), slot).family_ = Family::External;
    }
    if (!type->isReferenceType())
    {
      if (kind == Kind::String)
      {
        slots_[param] = Local(param->getLocation(), Family::Stack);
      }
      else
      {
        Address(slot, param->getLocation());
        if (kind == Kind::Plain && type->isRecordType())
        {
          auto &copy = Emit(Op::CopyFields, param->getLocation(), addresses_[slot], slot);
          copy.number_ = 1;
          copy.bytes_ = Bytes(type);
        }
      }
    }
    if (IsOwner(kind) && !type->isReferenceType())
    {
      locals_.push_back({slot, Op::Drop});
    }
  }
  if (self_)
  {
    fn_->has_receiver_ = true;
    fn_->parameters_.push_back({self_, Kind::Raw, false});
    Emit(Op::Local, p_decl.getLocation(), self_).family_ = Family::External;
  }
  Body(p_decl.getBody());
  if (evidence)
  {
    for (const auto &[decl, slot] : slots_)
    {
      if (slot && decl->getIdentifier())
      {
        auto &name = fn_->names_[slot];
        const auto label = decl->getNameAsString();
        if (name.empty() || label < name)
        {
          name = label;
        }
      }
    }
    linker_->evidence_.Observe(id, p_decl);
  }
  const auto at = p_decl.getEndLoc();
  if (failed_)
  {
    fn_->code_.clear();
    Gap(at, "lowering limit");
  }
  Finish(0, at);
  Emit(Op::Return, at);
}
void Lower::Scan(const DeclContext &p_context, int p_depth)
{
  if (p_depth > 64)
  {
    return;
  }
  for (const auto *decl : p_context.decls())
  {
    if (decl->isImplicit() || decl->getLocation().isInvalid() ||
        context_->getSourceManager().isInSystemHeader(decl->getLocation()))
    {
      continue;
    }
    if (const auto *fn = dyn_cast<FunctionDecl>(decl))
    {
      if (fn->doesThisDeclarationHaveABody() && fn->getBody() && !fn->isDependentContext())
      {
        BuildFunction(*fn);
      }
    }
    else if (const auto *templ = dyn_cast<FunctionTemplateDecl>(decl))
    {
      for (const auto *fn : templ->specializations())
      {
        if (fn->getBody() && !fn->isDependentContext())
        {
          BuildFunction(*fn);
        }
      }
    }
    else if (const auto *scope = dyn_cast<DeclContext>(decl);
             scope &&
             (scope->isNamespace() || scope->isRecord() || isa<LinkageSpecDecl, ExportDecl>(decl)))
    {
      Scan(*scope, p_depth + 1);
    }
  }
}
void Lower::Build()
{
  ++linker_->units_;
  Scan(*context_->getTranslationUnitDecl(), 0);
  for (size_t i = 0; i < pending_.size(); ++i)
  {
    BuildFunction(*pending_[i], false);
  }
  for (const auto id : built_)
  {
    for (auto &op : program_[id].code_)
    {
      if (const auto it = moved_.find(op.number_); op.op_ == Op::Call && it != moved_.end())
      {
        op.number_ = it->second;
      }
    }
  }
}
struct Results
{
  std::set<Finding> findings_;
  llvm::json::Array coverage_, races_;
  int skipped_{}, partial_{}, count_{};
  void Record(const Function &p_fn, const Report &p_report, Evidence &p_evidence, int p_id);
  void Merge();
  void Print(bool p_incomplete, Linker &p_linker);
};
std::string Format(const Location &p_at)
{
  return std::format("{}:{}:{}", p_at.file_, p_at.line_, p_at.column_);
}
void Results::Record(const Function &p_fn, const Report &p_report, Evidence &p_evidence, int p_id)
{
  ++count_;
  findings_.insert(p_report.findings_.begin(), p_report.findings_.end());
  for (const auto &event : p_report.events_)
  {
    llvm::errs() << p_fn.name_ << " " << event << "\n";
  }
  const auto status = p_report.skipped_        ? "skipped"
                      : p_report.gaps_.empty() ? "complete"
                                               : "partial";
  if (p_report.skipped_)
  {
    ++skipped_;
  }
  else if (!p_report.gaps_.empty())
  {
    ++partial_;
  }
  llvm::json::Array gaps;
  for (const auto &reason : p_report.gaps_)
  {
    gaps.push_back(reason);
    if (!json)
    {
      llvm::errs() << Format(p_fn.at_) << " " << p_fn.name_ << " " << status << " (" << reason
                   << ")\n";
    }
  }
  coverage_.push_back(llvm::json::Object{{"name", p_fn.name_},
                                         {"at", Format(p_fn.at_)},
                                         {"status", status},
                                         {"reasons", std::move(gaps)}});
  if (evidence)
  {
    p_evidence.Memory(*coverage_.back().getAsObject(), p_id, p_report);
  }
}
// A function is analyzed alone and again inside each caller, which can show one
// defect twice. The report that knows where the object came from says more.
void Results::Merge()
{
  const auto vague = [](const Finding &p_bug)
  { return !p_bug.notes_.empty() && p_bug.notes_.front().text_ == kUnknownOrigin; };
  for (auto kept = findings_.begin(); kept != findings_.end();)
  {
    const auto next = std::next(kept);
    if (next == findings_.end() || next->at_ != kept->at_ || next->rule_ != kept->rule_ ||
        kept->rule_ == kRaceRule)
    {
      kept = next;
    }
    else if (vague(*kept) && !vague(*next))
    {
      kept = findings_.erase(kept);
    }
    else
    {
      findings_.erase(next);
    }
  }
}
void Results::Print(bool p_incomplete, Linker &p_linker)
{
  llvm::json::Array findings;
  for (const auto &bug : findings_)
  {
    const auto id = std::format("CC{:03}", bug.rule_);
    if (!json)
    {
      llvm::outs() << Format(bug.at_) << " " << id << " " << bug.message_ << "\n";
    }
    llvm::json::Array notes;
    for (const auto &note : bug.notes_)
    {
      if (!json)
      {
        llvm::outs() << "  " << Format(note.at_) << " " << note.text_ << "\n";
      }
      notes.push_back(llvm::json::Object{{"at", Format(note.at_)}, {"message", note.text_}});
    }
    findings.push_back(llvm::json::Object{{"at", Format(bug.at_)},
                                          {"rule", id},
                                          {"message", bug.message_},
                                          {"notes", std::move(notes)}});
  }
  if (json)
  {
    llvm::json::Object report{{"parse_error", p_incomplete},
                              {"functions", std::move(coverage_)},
                              {"race_coverage", std::move(races_)},
                              {"findings", std::move(findings)}};
    if (p_linker.project_)
    {
      report["project"] = p_linker.project_->Describe(false);
    }
    if (!p_linker.missing_headers_.empty())
    {
      llvm::json::Array missing;
      for (const auto &[source, header] : p_linker.missing_headers_)
      {
        missing.push_back(llvm::json::Object{{"source", source}, {"header", header}});
      }
      report["missing_headers"] = std::move(missing);
    }
    if (evidence)
    {
      p_linker.evidence_.Finish(report, focus, headers);
    }
    llvm::outs() << llvm::json::Value(std::move(report)) << "\n";
  }
  else
  {
    llvm::outs() << std::format("{} findings, {} functions ({} partial, {} skipped)\n",
                                findings_.size(), count_, partial_, skipped_);
  }
}
class Consumer final : public ASTConsumer
{
public:
  explicit Consumer(Linker &p_linker) : linker_(&p_linker)
  {
  }
  void HandleTranslationUnit(ASTContext &p_context) override
  {
    if (!p_context.getDiagnostics().hasErrorOccurred())
    {
      Lower(p_context, *linker_).Build();
    }
  }

private:
  Linker *linker_;
};
class MissingIncludes final : public PPCallbacks
{
public:
  MissingIncludes(Linker &p_linker, llvm::StringRef p_source)
      : linker_(&p_linker), source_(p_source.str())
  {
  }
  bool FileNotFound(llvm::StringRef p_name) override
  {
    if (linker_->missing_headers_.emplace(source_, p_name.str()).second)
    {
      llvm::errs() << source_ << ": skipping missing header '" << p_name
                   << "'. Results are provisional. Check -I paths or -p.\n";
    }
    return true;
  }

private:
  Linker *linker_;
  std::string source_;
};
class Action final : public ASTFrontendAction
{
public:
  explicit Action(Linker &p_linker) : linker_(&p_linker)
  {
  }
  bool PrepareToExecuteAction(CompilerInstance &p_compiler) override
  {
    // A concurrent append can overwrite the terminator of a mapped input
    // while Clang is still lexing it. Request owned buffers for user files.
    p_compiler.setSourceManager(llvm::makeIntrusiveRefCnt<SourceManager>(
        p_compiler.getDiagnostics(), p_compiler.getFileManager(), /*UserFilesAreVolatile=*/true));
    return true;
  }
  void EndSourceFileAction() override
  {
    if (evidence)
    {
      linker_->evidence_.Inputs(getCompilerInstance());
    }
  }
  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &p_compiler,
                                                 llvm::StringRef p_source) override
  {
    // Keep .. components because the preceding directory may be a symlink.
    llvm::SmallString<256> source(p_source);
    p_compiler.getFileManager().makeAbsolutePath(source);
    p_compiler.getPreprocessor().addPPCallbacks(
        std::make_unique<MissingIncludes>(*linker_, source));
    return std::make_unique<Consumer>(*linker_);
  }

private:
  Linker *linker_;
};
class Factory final : public tooling::FrontendActionFactory
{
public:
  Linker linker_;
  std::unique_ptr<FrontendAction> create() override
  {
    return std::make_unique<Action>(linker_);
  }
};
void Check(Linker &p_linker, Results &p_results)
{
  // A missing macro or declaration in a callee can change callers in any input.
  const bool missing = !p_linker.missing_headers_.empty();
  const bool gaps = p_linker.project_ && p_linker.project_->Incomplete();
  const char *reason =
      missing ? "missing headers in analysis inputs" : "incomplete project configuration";
  const auto selected =
      focus.empty() ? std::set<int>{}
                    : p_linker.evidence_.Select(p_linker.program_, p_linker.threads_, focus);
  for (const auto &[id, fn] : p_linker.program_)
  {
    if (!fn.root_ || (!focus.empty() && !selected.contains(id)))
    {
      continue;
    }
    if (dump)
    {
      int pc = 0;
      for (const auto &op : fn.code_)
      {
        llvm::errs() << std::format("{} {} {} {} {} {} {} {}\n", fn.name_, pc++, op.at_.line_,
                                    op.text_, op.out_, op.a_, op.b_, op.number_);
      }
    }
    auto report = Analyze(p_linker.program_, id, trace, evidence);
    if (missing || gaps)
    {
      report.gaps_.insert(reason);
    }
    p_results.Record(fn, report, p_linker.evidence_, id);
    const auto thread = p_linker.threads_.find(id);
    if (thread == p_linker.threads_.end() || !thread->second.candidate_)
    {
      continue;
    }
    auto &t = thread->second;
    auto races = CheckRaces(t, p_linker.threads_, p_linker.ambiguous_);
    p_results.findings_.insert(races.begin(), races.end());
    const std::string gap = (missing || gaps) && t.gap_.empty() ? reason : t.gap_;
    p_results.races_.push_back(
        llvm::json::Object{{"name", fn.name_},
                           {"at", Format(fn.at_)},
                           {"workers", static_cast<int>(t.workers_.size() - 1)},
                           {"status", gap.empty() ? "checked" : "unsupported"},
                           {"reason", gap}});
    if (evidence)
    {
      p_linker.evidence_.Threads(*p_results.races_.back().getAsObject(), t);
    }
    if (!json && !gap.empty())
    {
      llvm::errs() << Format(fn.at_) << " " << fn.name_ << " race analysis unsupported (" << gap
                   << ")\n";
    }
  }
}
// Even a syntax-only driver invocation can write compilation database fragments
// and serialized diagnostics. Use Clang's option boundaries to preserve flag values.
void StripSideOutputs(std::vector<const char *> &p_args, size_t p_start)
{
  unsigned index{}, count{};
  const auto args = llvm::ArrayRef(p_args).drop_front(p_start);
  const auto parsed = getDriverOptTable().ParseArgs(args, index, count,
                                                    llvm::opt::Visibility(options::ClangOption));
  for (const auto *arg : parsed)
  {
    const auto id = arg->getOption().getID();
    const size_t pos = p_start + arg->getIndex();
    if (id == options::OPT_MJ || id == options::OPT_gen_cdb_fragment_path ||
        id == options::OPT__serialize_diags)
    {
      if (id != options::OPT_MJ || llvm::StringRef(p_args[pos]) == "-MJ")
      {
        p_args[pos + 1] = nullptr;
      }
      p_args[pos] = nullptr;
    }
  }
  std::erase(p_args, nullptr);
}
tooling::CommandLineArguments ParseArguments(const tooling::CommandLineArguments &p_args,
                                             llvm::StringRef)
{
  std::vector<const char *> args;
  for (const auto &arg : p_args)
  {
    args.push_back(arg.c_str());
  }
  StripSideOutputs(args, 1);
  return {args.begin(), args.end()};
}
// With zero positional inputs CommonOptionsParser leaves its adjuster empty.
ProjectOptions ProjectArguments(int p_count, const char **p_values)
{
  ProjectOptions result{projectPath, makefile, moduleName, {}, {}};
  for (int i = 1; i < p_count; ++i)
  {
    llvm::StringRef arg = p_values[i];
    if (arg == "--")
    {
      result.after_.insert(result.after_.end(), p_values + i + 1, p_values + p_count);
      break;
    }
    arg.consume_front("-");
    arg.consume_front("-");
    const auto [name, value] = arg.split('=');
    if (name == "extra-arg" || name == "extra-arg-before")
    {
      auto &dest = name == "extra-arg" ? result.after_ : result.before_;
      if (arg.contains('='))
      {
        dest.push_back(value.str());
      }
      else if (i + 1 < p_count)
      {
        dest.push_back(p_values[++i]);
      }
    }
  }
  return result;
}
} // namespace
int Run(int p_count, const char **p_values)
{
  // The fixed database runs the driver on flags after -- before ClangTool exists.
  const int originalCount = p_count;
  std::vector<const char *> args(p_values, p_values + p_count);
  const auto separator = std::ranges::find(args, llvm::StringRef("--"));
  if (separator != args.end())
  {
    StripSideOutputs(args, separator - args.begin() + 1);
    p_count = static_cast<int>(args.size());
  }
  args.push_back(nullptr);
  auto options =
      tooling::CommonOptionsParser::create(p_count, args.data(), category, cl::ZeroOrMore);
  if (!options)
  {
    llvm::errs() << llvm::toString(options.takeError());
    return 2;
  }
  Project project;
  const bool discover = projectPath.getNumOccurrences() || makefile.getNumOccurrences();
  auto paths = options->getSourcePathList();
  if (discover)
  {
    if (cl::getRegisteredOptions().lookup("p")->getNumOccurrences())
    {
      llvm::errs() << "Use --project <database-directory> without -p.\n";
      return 2;
    }
    if (!paths.empty() || (projectPath.getNumOccurrences() && projectPath.empty()) ||
        (makefile.getNumOccurrences() && makefile.empty()) ||
        (moduleName.getNumOccurrences() && moduleName.empty()))
    {
      llvm::errs() << "Supply a project or makefile and omit explicit source files.\n";
      return 2;
    }
    const bool found = project.Discover(ProjectArguments(originalCount, p_values));
    if (showConfig)
    {
      llvm::outs() << llvm::json::Value(project.Describe(true)) << "\n";
      return found && !project.Incomplete() ? 0 : 2;
    }
    if (!found)
    {
      return 2;
    }
    paths = project.getAllFiles();
  }
  else if (paths.empty() || showConfig || moduleName.getNumOccurrences())
  {
    llvm::errs() << "Supply source files or use --project or --makefile for project options.\n";
    return 2;
  }
  tooling::ClangTool tool(discover ? static_cast<tooling::CompilationDatabase &>(project)
                                   : options->getCompilations(),
                          paths);
  // Remove -MJ and its operand together before Clang's dependency flag filter.
  tool.clearArgumentsAdjusters();
  tool.appendArgumentsAdjuster(ParseArguments);
  tool.appendArgumentsAdjuster(tooling::getClangStripOutputAdjuster());
  tool.appendArgumentsAdjuster(tooling::getClangSyntaxOnlyAdjuster());
  tool.appendArgumentsAdjuster(tooling::getClangStripDependencyFileAdjuster());
  tool.appendArgumentsAdjuster(tooling::getStripPluginsAdjuster());
  tool.appendArgumentsAdjuster(tooling::getInsertArgumentAdjuster(
      "-fno-implicit-modules", tooling::ArgumentInsertPosition::END));
  tool.appendArgumentsAdjuster(
      tooling::getInsertArgumentAdjuster("-w", tooling::ArgumentInsertPosition::END));
  tool.appendArgumentsAdjuster(tooling::getInsertArgumentAdjuster(
      "-resource-dir=" CPPCATCH_RESOURCE_DIR, tooling::ArgumentInsertPosition::BEGIN));
  Factory factory;
  if (discover)
  {
    factory.linker_.project_ = &project;
  }
  if (focus.getNumOccurrences() && focus.empty())
  {
    llvm::errs() << "--focus requires a nonempty selector\n";
    return 2;
  }
  if (!focus.empty() && !evidence)
  {
    llvm::errs() << "--focus requires --evidence\n";
    return 2;
  }
  if (evidence)
  {
    json = true;
    tool.appendArgumentsAdjuster(
        [&factory](const tooling::CommandLineArguments &p_args, llvm::StringRef)
        {
          factory.linker_.evidence_.Arguments(p_args);
          return p_args;
        });
  }
  const bool incomplete = tool.run(&factory) != 0 || !factory.linker_.missing_headers_.empty();
  factory.linker_.Separate();
  factory.linker_.evidence_.IndexFiles();
  Results results;
  Check(factory.linker_, results);
  results.Merge();
  results.Print(incomplete, factory.linker_);
  const bool missing = !focus.empty() && !results.count_;
  if (missing)
  {
    llvm::errs() << "No matching analysis root for --focus=" << focus
                 << ". Check the qualified name or definition location, include the defining "
                    "source and use --headers for header definitions.\n";
  }
  if (incomplete || missing || project.Incomplete())
  {
    return 2;
  }
  return results.findings_.empty() ? 0 : 1;
}
} // namespace cppcatch
int main(int p_count, const char **p_values)
{
  return cppcatch::Run(p_count, p_values);
}
