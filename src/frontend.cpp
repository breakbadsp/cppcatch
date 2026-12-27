#include "ir.hpp"
#include "thread_lowering.hpp"
#include <algorithm>
#include <clang/AST/ASTConsumer.h>
#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/ExprCXX.h>
#include <clang/AST/StmtCXX.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendActions.h>
#include <clang/Tooling/CommonOptionsParser.h>
#include <clang/Tooling/Tooling.h>
#include <format>
#include <limits>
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
    if (name == "unique_ptr")
    {
      return Kind::Unique;
    }
    if (name == "shared_ptr")
    {
      return Kind::Shared;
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
ExprPtr Strip(ExprPtr p_expr, bool p_keep_integer_cast = false)
{
  for (int i = 0; p_expr && i < 64; ++i)
  {
    p_expr = p_expr->IgnoreParens();
    if (const auto *cast = dyn_cast<CastExpr>(p_expr))
    {
      if (cast->getCastKind() == CK_PointerToIntegral ||
          (p_keep_integer_cast &&
           (cast->getCastKind() == CK_IntegralCast || cast->getCastKind() == CK_IntegralToBoolean)))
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
class Lower final
{
public:
  explicit Lower(ASTContext &p_context) : context_(&p_context)
  {
  }
  Program Build();
  std::map<int, ThreadTrace> threads_;

private:
  ASTContext *context_;
  Program program_;
  std::map<const FunctionDecl *, int> ids_;
  std::map<const ValueDecl *, Slot> slots_;
  std::map<const Decl *, int> globals_;
  std::map<Slot, Slot> addresses_;
  Slot self_{};
  std::map<Slot, std::vector<Slot>> closures_;
  std::map<const FunctionDecl *, std::vector<CaptureParam>> captures_;
  std::vector<const FunctionDecl *> pending_;
  bool InitializeWrapper(Slot p_base, const CXXConstructExpr &p_ctor);
  void Capture(const LambdaExpr &p_expr, Slot p_slot, bool p_temporary);
  Slot Invoke(const CXXOperatorCallExpr &p_call, bool p_bind);
  Slot CallResult(Slot p_out, const CallExpr &p_call, bool p_bind);
  std::map<const Decl *, int> field_ids_;
  void InitializeRecord(Slot p_base, const CXXRecordDecl &p_type, const InitListExpr &p_init,
                        int p_depth = 0);
  Slot Field(Slot p_base, const ValueDecl &p_field, SourceLocation p_at);
  void Address(Slot p_slot, SourceLocation p_at, bool p_temporary = false);
  void Swap(Slot p_first, Slot p_second, SourceLocation p_at);
  std::set<Slot> global_, references_;
  std::vector<Cleanup> locals_, temps_;
  std::vector<Loop> loops_;
  std::vector<std::pair<size_t, std::vector<int>>> handlers_;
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
  void Convert(Slot p_out, Slot p_in, QualType p_type, SourceLocation p_at);
  [[nodiscard]] std::optional<int> Literal(ExprPtr p_expr) const;
  Slot ExprSlot(ExprPtr p_expr, bool p_bind = false, bool p_write = false);
  Slot PointerSlot(ExprPtr p_expr);
  void Argument(CallArguments &p_args, ExprPtr p_arg, const FunctionProtoType *p_prototype,
                unsigned p_index);
  Slot LowerCall(const CallExpr &p_call, bool p_bind);
  Slot Construct(const CXXConstructExpr &p_ctor);
  Slot Binary(const BinaryOperator &p_expr);
  int Bytes(QualType p_type) const;
  Slot Local(SourceLocation p_at, Family p_family, bool p_temp = false, int p_bytes = 0,
             int p_length = -1);
  Slot Temp(Kind p_kind);
  void Assign(Slot p_to, Slot p_from, ExprPtr p_expr, Kind p_kind, SourceLocation p_at);
  Slot Unknown(SourceLocation p_at);
  Slot Use(Slot p_slot, SourceLocation p_at, bool p_bind, int p_bytes = 0, Slot p_index = 0);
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
  return {source.getFilename(), source.getLine(), source.getColumn()};
}
int Lower::Id(const FunctionDecl &p_decl)
{
  return ids_.try_emplace(p_decl.getCanonicalDecl(), static_cast<int>(ids_.size() + 1))
      .first->second;
}
Instruction &Lower::Emit(Op p_op, SourceLocation p_at, Slot p_out, Slot p_a, Slot p_b)
{
  static constexpr std::string_view kNames[] = {
      "unknown",  "constant",   "null",          "allocate",       "realloc",     "local",
      "copy",     "move",       "borrow",        "offset",         "use",         "release",
      "destroy",  "drop",       "reset",         "detach",         "swap",        "escape",
      "opaque",   "call",       "branch",        "jump",           "return",      "test",
      "add",      "end-object", "gap",           "field",          "copy-fields", "bind",
      "store",    "load",       "field-address", "indirect-owner", "terminate",   "stack-allocate",
      "multiply", "convert",    "compound",      "clobber",        "complement",  "length"};
  static_assert(std::size(kNames) == std::to_underlying(Op::Length) + 1);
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
Slot Lower::Local(SourceLocation p_at, Family p_family, bool p_temp, int p_bytes, int p_length)
{
  const Slot slot = Fresh();
  auto &op = Emit(Op::Local, p_at, slot);
  op.family_ = p_family;
  op.bytes_ = p_bytes;
  op.length_ = p_length;
  if (p_family == Family::Stack)
  {
    (p_temp ? temps_ : locals_).push_back({slot, Op::Destroy});
  }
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
Slot Lower::Use(Slot p_slot, SourceLocation p_at, bool p_bind, int p_bytes, Slot p_index)
{
  if (!p_bind)
  {
    Emit(Op::Use, p_at, 0, p_slot, p_index).bytes_ = p_bytes;
  }
  const Slot out = Fresh();
  Emit(Op::Borrow, p_at, out, p_slot);
  return out;
}
void Lower::Assign(Slot p_to, Slot p_from, ExprPtr p_expr, Kind p_kind, SourceLocation p_at)
{
  const bool move = IsOwner(p_kind) && p_expr &&
                    (p_expr->isXValue() || p_expr->isPRValue() || p_kind == Kind::Unique);
  Emit(move ? Op::Move : Op::Copy, p_at, p_to, p_from).kind_ = p_kind;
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
void Lower::Address(Slot p_slot, SourceLocation p_at, bool p_temporary)
{
  const auto address = Local(p_at, Family::Stack, p_temporary);
  addresses_[p_slot] = address;
  Emit(Op::Bind, p_at, 0, address, p_slot);
}
Slot Lower::Field(Slot p_base, const ValueDecl &p_field, SourceLocation p_at)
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
    for (const auto *member : field->getParent()->fields())
    {
      field_ids_.try_emplace(member->getCanonicalDecl(), static_cast<int>(field_ids_.size() + 1));
    }
  }
  const auto id = field_ids_.find(field->getCanonicalDecl());
  if (id == field_ids_.end())
  {
    Gap(p_at, "unresolved field");
    return slot;
  }
  Emit(Op::Field, p_at, slot, p_base).number_ = id->second;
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
    if (child)
    {
      const auto dest = Field(p_base, *field, at);
      Assign(dest, ExprSlot(child), child, Classify(field->getType()), at);
    }
  }
}
bool Lower::InitializeWrapper(Slot p_base, const CXXConstructExpr &p_ctor)
{
  const auto *ctor = p_ctor.getConstructor();
  const auto *record = ctor->getParent();
  const auto *body = dyn_cast_or_null<CompoundStmt>(ctor->getBody());
  if (!body || !body->body_empty() || record->isUnion() || record->getNumBases() ||
      ctor->getNumParams() != 1 || p_ctor.getNumArgs() != 1 ||
      !ctor->getParamDecl(0)->getType()->isPointerType() || ctor->getNumCtorInitializers() != 1 ||
      std::distance(record->field_begin(), record->field_end()) != 1)
  {
    return false;
  }
  const auto *init = *ctor->init_begin();
  const auto *field = init->getMember();
  if (!field || !field->getType()->isPointerType())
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
  if (!p_bind && (IsOwner(kind) || kind == Kind::Raw || kind == Kind::Borrow))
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
    Argument(args, arg, prototype, i - 1);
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
    const auto source = kind == Kind::Raw && !type.getNonReferenceType().isConstQualified()
                            ? PointerSlot(init)
                            : ExprSlot(init, kind == Kind::Plain);
    if (IsOwner(kind) || kind == Kind::Raw || kind == Kind::String || kind == Kind::Borrow)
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
  else if (kind == Kind::String || type->isArrayType())
  {
    if (init && kind == Kind::String)
    {
      const auto source = ExprSlot(init);
      Emit(Op::Use, at, 0, source);
    }
    int length = -1;
    if (type->isArrayType() && init && !global)
    {
      const auto element = context_->getBaseElementType(type);
      if (const auto *list = dyn_cast<InitListExpr>(Strip(init));
          list && list->getNumInits() && (element->isPointerType() || element->isRecordType()))
      {
        Gap(at, "array element initialization", false);
      }
      if (const auto *literal = dyn_cast<StringLiteral>(Strip(init));
          literal && literal->getLength() <= 65536)
      {
        length = 0;
        while (static_cast<unsigned>(length) < literal->getLength() && literal->getCodeUnit(length))
        {
          ++length;
        }
      }
    }
    slots_[&p_decl] = Local(at, global ? Family::Static : Family::Stack, false,
                            type->isArrayType() ? Bytes(type) : 0, length);
  }
  else
  {
    if (!global && IsOwner(kind))
    {
      locals_.push_back({slot, Op::Drop});
    }
    if (!global)
    {
      Address(slot, at);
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
    if (attempt->getNumHandlers() != 1 || attempt->getHandler(0)->getExceptionDecl())
    {
      Gap(at, "typed exception handler");
      return;
    }
    handlers_.emplace_back(start, std::vector<int>{});
    Body(attempt->getTryBlock());
    const int done = Jump(Op::Jump, at);
    for (int pc : handlers_.back().second)
    {
      Patch(pc);
    }
    handlers_.pop_back();
    Scoped(attempt->getHandler(0)->getHandlerBlock());
    Patch(done);
  }
  else if (const auto *thrown = dyn_cast<CXXThrowExpr>(p_stmt))
  {
    if (handlers_.empty())
    {
      Gap(at, "unhandled throw");
      return;
    }
    if (thrown->getSubExpr())
    {
      ExprSlot(thrown->getSubExpr());
    }
    Flush(at);
    Clean(locals_, handlers_.back().first, at);
    handlers_.back().second.push_back(Jump(Op::Jump, at));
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
std::optional<int> Lower::Literal(ExprPtr p_expr) const
{
  const auto *inner = Strip(p_expr);
  if (isa<CXXNullPtrLiteralExpr, GNUNullExpr>(inner) ||
      (p_expr->getType()->isPointerType() && isa<IntegerLiteral>(inner) &&
       cast<IntegerLiteral>(inner)->getValue().isZero()))
  {
    return 0;
  }
  if (!isa<IntegerLiteral>(inner) || !p_expr->getType()->isIntegerType())
  {
    return std::nullopt;
  }
  // Ask for the typed literal, including conversions, before choosing an immediate.
  const auto value = p_expr->getIntegerConstantExpr(*context_);
  if (!value || !value->isRepresentableByInt64() || value->getExtValue() < -INT_MAX ||
      value->getExtValue() > INT_MAX)
  {
    return std::nullopt;
  }
  return static_cast<int>(value->getExtValue());
}
void Lower::Convert(Slot p_out, Slot p_in, QualType p_type, SourceLocation p_at)
{
  auto &op = Emit(Op::Convert, p_at, p_out, p_in);
  op.number_ = static_cast<int>(context_->getIntWidth(p_type));
  op.text_ = p_type->isBooleanType()                      ? "bool"
             : p_type->isSignedIntegerOrEnumerationType() ? "signed"
                                                          : "unsigned";
}
Slot Lower::Binary(const BinaryOperator &p_expr)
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
    const auto left = ExprSlot(lhs, false, true);
    if (!isa<DeclRefExpr, MemberExpr>(Strip(lhs)) || references_.contains(left))
    {
      Emit(Op::Clobber, at, 0, left);
      Gap(at, "indirect compound assignment", false);
      return Unknown(at);
    }
    auto &op = Emit(Op::Compound, at, left, left, right);
    op.text_ = p_expr.getOpcodeStr().str();
    if (lhs->getType()->isPointerType())
    {
      op.bytes_ = Bytes(lhs->getType()->getPointeeType());
      op.kind_ = Kind::Raw;
    }
    else if (lhs->getType()->isIntegerType())
    {
      Convert(left, left, lhs->getType(), at);
    }
    return left;
  }
  if (opcode == BO_Assign)
  {
    const auto right = ExprSlot(rhs);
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
    }
    else
    {
      Emit(Op::Store, at, 0, left, right).kind_ = Classify(lhs->getType());
      return right;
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
  if (const auto value = Literal(lhs); value && p_expr.isComparisonOp())
  {
    const auto input = ExprSlot(rhs);
    const auto out = Fresh();
    auto &op = Emit(Op::Test, at, out, input);
    op.number_ = *value;
    op.text_ = BinaryOperator::getOpcodeStr(BinaryOperator::reverseComparisonOp(opcode)).str();
    return out;
  }
  if (opcode == BO_Mul && p_expr.getType()->isIntegerType() &&
      context_->getIntWidth(p_expr.getType()) >= 32)
  {
    const auto first = ExprSlot(lhs);
    const auto second = ExprSlot(rhs);
    const auto out = Fresh();
    Emit(Op::Multiply, at, out, first, second);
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
    if (!pointer && p_expr.getType()->isUnsignedIntegerType())
    {
      Convert(out, out, p_expr.getType(), at);
    }
    return out;
  }
  const auto right = ExprSlot(rhs);
  if (p_expr.isComparisonOp() && lhs->getType()->isIntegerType() && rhs->getType()->isIntegerType())
  {
    const auto out = Fresh();
    Emit(Op::Test, at, out, left, right).text_ = p_expr.getOpcodeStr().str();
    return out;
  }
  if (p_expr.getType()->isPointerType())
  {
    Gap(at, "symbolic offset", false);
    Emit(Op::Escape, at, 0, left);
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
        bits >= context_->getIntWidth(from) &&
        (type->isSignedIntegerOrEnumerationType() == from->isSignedIntegerOrEnumerationType() ||
         (bits > context_->getIntWidth(from) && type->isSignedIntegerOrEnumerationType())))
    {
      return input;
    }
    const auto out = Fresh();
    Convert(out, input, type, at);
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
        slots_[decl] = Local(at, Family::Static, false, Bytes(decl->getType()));
      }
      else if (const auto *var = dyn_cast<VarDecl>(decl); var && var->hasGlobalStorage())
      {
        fn_->globals_[slot] =
            globals_.try_emplace(var->getCanonicalDecl(), static_cast<int>(globals_.size() + 1))
                .first->second;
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
        (IsOwner(kind) || kind == Kind::Raw || kind == Kind::Borrow))
    {
      const auto address = Fresh();
      Emit(Op::FieldAddress, at, address, 0, slot);
      return address;
    }
    if (!p_bind && references_.contains(slot))
    {
      Emit(Op::Use, at, 0, slot);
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
    if (alloc->getNumPlacementArgs())
    {
      if (alloc->getNumPlacementArgs() != 1 ||
          !alloc->getPlacementArg(0)->getType().getAsString().contains("nothrow_t"))
      {
        Gap(at, "placement construction");
        return 0;
      }
      nullable = true;
    }
    const auto *init = alloc->getInitializer();
    const auto *record = alloc->getAllocatedType()->getAsCXXRecordDecl();
    const auto *list = dyn_cast_or_null<InitListExpr>(init);
    const auto out = Fresh();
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
    const int done = nullable && init ? Jump(Op::Branch, at, out) : -1;
    if (list && alloc->isArray() && list->getNumInits() &&
        (record || alloc->getAllocatedType()->isPointerType()))
    {
      Gap(at, "array element initialization", false);
    }
    if (list && record && !alloc->isArray())
    {
      InitializeRecord(out, *record, *list);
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
      ExprSlot(unary->getSubExpr());
      return Unknown(at);
    }
    const auto value = ExprSlot(unary->getSubExpr(), false, unary->isIncrementDecrementOp());
    if (opcode == UO_Deref)
    {
      if (!p_bind && IsOwner(Classify(unary->getType())))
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
      if (unary->getType()->isIntegerType())
      {
        Convert(value, value, unary->getType(), at);
      }
      return result;
    }
    return value;
  }
  if (const auto *op = dyn_cast<BinaryOperator>(expr))
  {
    return Binary(*op);
  }
  if (const auto *index = dyn_cast<ArraySubscriptExpr>(expr))
  {
    auto base = ExprSlot(index->getBase());
    const auto position = ExprSlot(index->getIdx());
    if (!p_bind && (index->getType()->isRecordType() || index->getType()->isPointerType()))
    {
      const auto width = Bytes(index->getType());
      Emit(Op::Use, at, 0, base, position).bytes_ = width;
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
    return Use(base, at, p_bind || index->getType()->isArrayType(), Bytes(index->getType()),
               position);
  }
  if (const auto *field = dyn_cast<MemberExpr>(expr))
  {
    const auto base = ExprSlot(field->getBase(), false, p_write || p_bind);
    if (field->isArrow() || !p_bind)
    {
      Emit(Op::Use, at, 0, base);
    }
    const auto member = Field(base, *field->getMemberDecl(), at);
    if (p_bind)
    {
      const auto address = Fresh();
      Emit(Op::FieldAddress, at, address, base, member);
      return address;
    }
    return member;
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
    return LowerCall(*call, p_bind);
  }
  if (const auto *ctor = dyn_cast<CXXConstructExpr>(expr))
  {
    return Construct(*ctor);
  }
  if (const auto *cond = dyn_cast<ConditionalOperator>(expr))
  {
    const auto kind = Classify(expr->getType());
    const auto out = Temp(kind);
    const auto no = Jump(Op::Branch, at, ExprSlot(cond->getCond()));
    Assign(out, ExprSlot(cond->getTrueExpr()), cond->getTrueExpr(), kind, at);
    const auto done = Jump(Op::Jump, at);
    Patch(no);
    Assign(out, ExprSlot(cond->getFalseExpr()), cond->getFalseExpr(), kind, at);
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
  if (isa<StringLiteral>(expr))
  {
    return Local(at, Family::Static);
  }
  if (isa<CXXThisExpr>(expr))
  {
    return self_;
  }
  if (const auto *list = dyn_cast<InitListExpr>(expr))
  {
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
    return Local(at, Family::Stack, true);
  }
  if (kind == Kind::Borrow)
  {
    return Use(source, at, true);
  }
  if (IsOwner(kind))
  {
    const auto out = Temp(kind);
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
void Lower::Argument(CallArguments &p_args, ExprPtr p_arg, const FunctionProtoType *p_prototype,
                     unsigned p_index)
{
  const auto type = p_prototype && p_index < p_prototype->getNumParams()
                        ? p_prototype->getParamType(p_index)
                        : QualType{};
  const bool writable =
      !type.isNull() && type->isReferenceType() && !type.getNonReferenceType().isConstQualified();
  if (writable && type.getNonReferenceType()->isPointerType())
  {
    p_args.slots_.push_back(PointerSlot(p_arg));
    p_args.mutable_pointers_.push_back(p_args.slots_.back());
    return;
  }
  p_args.slots_.push_back(ExprSlot(p_arg));
  if (writable && type.getNonReferenceType()->isArithmeticType())
  {
    p_args.mutable_scalars_.push_back(p_args.slots_.back());
  }
}
Slot Lower::LowerCall(const CallExpr &p_call, bool p_bind)
{
  const auto at = p_call.getExprLoc();
  const auto *callee = p_call.getDirectCallee();
  if (const auto *op = dyn_cast<CXXOperatorCallExpr>(&p_call);
      op && op->getOperator() == OO_Call && op->getNumArgs() && callee &&
      isa<CXXMethodDecl>(callee) && cast<CXXMethodDecl>(callee)->getParent()->isLambda())
  {
    return Invoke(*op, p_bind);
  }
  const auto name = callee ? callee->getNameAsString() : std::string{};
  const bool standard = callee && callee->isInStdNamespace();
  const auto kind = Classify(p_call.getType());
  const auto *member = dyn_cast<CXXMemberCallExpr>(&p_call);
  const auto *object = member ? member->getImplicitObjectArgument() : nullptr;
  const auto receiver = object ? ExprSlot(object) : 0;
  const auto owner_type = object ? Classify(Strip(object)->getType()) : Kind::Plain;
  const auto *method = dyn_cast_or_null<CXXMethodDecl>(callee);
  const bool record_receiver =
      owner_type == Kind::Plain ||
      (owner_type == Kind::Raw &&
       Classify(Strip(object)->getType()->getPointeeType()) == Kind::Plain);
  const bool visible = callee && !standard &&
                       ((!member && (!method || method->isStatic())) ||
                        (method && member && !method->isVariadic() && !method->isVirtual() &&
                         !method->isStatic() && method->hasBody() && record_receiver));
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
    Argument(arguments, arg, prototype, i - offset);
  }
  const auto first = args.empty() ? 0 : args.front();
  const auto second = args.size() > 1 ? args[1] : 0;
  if (callee && callee->getBuiltinID() && name == "__builtin_alloca")
  {
    const auto out = Fresh();
    auto &op = Emit(Op::StackAllocate, at, out);
    op.family_ = Family::Stack;
    op.bytes_ = 1;
    op.extent_ = first;
    return out;
  }
  if (callee && (standard || callee->isExternC()))
  {
    if (callee->isNoReturn() &&
        (name == "exit" || name == "_Exit" || name == "abort" || name == "quick_exit"))
    {
      Emit(Op::Terminate, at);
      return 0;
    }
    if ((name == "strlen" || name == "wcslen") && args.size() == 1 &&
        p_call.getType()->isIntegerType())
    {
      const auto out = Fresh();
      Emit(Op::Length, at, out, first);
      Emit(Op::Use, at, 0, first);
      return out;
    }
    if ((name == "strdup" || name == "wcsdup") && args.size() == 1 &&
        p_call.getType()->isPointerType())
    {
      Emit(Op::Use, at, 0, first);
      const auto out = Fresh();
      auto &op = Emit(Op::Allocate, at, out);
      op.family_ = Family::C;
      op.number_ = 1;
      return out;
    }
    if ((name == "strcpy" || name == "wcscpy") && args.size() == 2 &&
        p_call.getType()->isPointerType())
    {
      Emit(Op::Use, at, 0, first);
      Emit(Op::Use, at, 0, second);
      Emit(Op::Clobber, at, 0, first);
      return first;
    }
    if ((name == "memcpy" || name == "memmove" || name == "memset") && args.size() == 3)
    {
      Emit(Op::Use, at, 0, first).extent_ = args[2];
      if (name != "memset")
      {
        Emit(Op::Use, at, 0, second).extent_ = args[2];
      }
      auto &write = Emit(Op::Clobber, at, 0, first);
      write.extent_ = args[2];
      const auto dest = Strip(p_call.getArg(0))->getType();
      const auto src = Strip(p_call.getArg(1))->getType();
      if (name != "memset" && dest->isPointerType() && dest->getPointeeType()->isPointerType() &&
          context_->hasSameUnqualifiedType(dest, src))
      {
        write.b_ = second;
        write.bytes_ = Bytes(dest->getPointeeType());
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
      return out;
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
    if (IsOwner(lhs) || lhs == Kind::Borrow || lhs == Kind::String)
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
      Emit(Op::EndObject, at, 0, receiver);
      return 0;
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
      if (name == "data" || name == "c_str" || kind == Kind::Borrow)
      {
        return Use(receiver, at, true);
      }
      if (name == "front" || name == "back" || name == "at")
      {
        return Use(receiver, at, p_bind);
      }
      if (name == "size" || name == "empty" || name == "length")
      {
        return Unknown(at);
      }
    }
    if (object->getType()->isPointerType() || owner_type == Kind::Plain)
    {
      Emit(Op::Use, at, 0, receiver);
    }
    args.push_back(receiver);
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
    Gap(at, "external scalar call", false);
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
  std::move(arguments).Attach(op);
  return CallResult(out, p_call, p_bind);
}
void Lower::BuildFunction(const FunctionDecl &p_decl, bool p_root)
{
  const auto id = Id(p_decl);
  if (program_.contains(id))
  {
    return;
  }
  fn_ = &program_[id];
  fn_->at_ = At(p_decl.getLocation());
  fn_->name_ = p_decl.getQualifiedNameAsString();
  fn_->root_ = p_root &&
               (headers || context_->getSourceManager().isWrittenInMainFile(
                               context_->getSourceManager().getExpansionLoc(p_decl.getLocation())));
  if (fn_->root_)
  {
    auto thread_trace = LowerThreads(*context_, p_decl);
    if (thread_trace.candidate_)
    {
      threads_.emplace(id, std::move(thread_trace));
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
    fn_->parameters_.push_back({self_, Kind::Raw, false});
    Emit(Op::Local, p_decl.getLocation(), self_).family_ = Family::External;
  }
  Body(p_decl.getBody());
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
             scope && (scope->isNamespace() || scope->isRecord() || isa<LinkageSpecDecl>(decl)))
    {
      Scan(*scope, p_depth + 1);
    }
  }
}
Program Lower::Build()
{
  Scan(*context_->getTranslationUnitDecl(), 0);
  for (size_t i = 0; i < pending_.size(); ++i)
  {
    BuildFunction(*pending_[i], false);
  }
  return std::move(program_);
}
struct Results
{
  std::set<Finding> findings_;
  llvm::json::Array coverage_, races_;
  int skipped_{}, partial_{}, count_{};
  void Record(const Function &p_fn, const Report &p_report);
  void Print(int p_status);
};
std::string Format(const Location &p_at)
{
  return std::format("{}:{}:{}", p_at.file_, p_at.line_, p_at.column_);
}
void Results::Record(const Function &p_fn, const Report &p_report)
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
}
void Results::Print(int p_status)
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
    llvm::outs() << llvm::json::Value(llvm::json::Object{{"parse_error", p_status != 0},
                                                         {"functions", std::move(coverage_)},
                                                         {"race_coverage", std::move(races_)},
                                                         {"findings", std::move(findings)}})
                 << "\n";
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
  explicit Consumer(Results &p_results) : results_(&p_results)
  {
  }
  void HandleTranslationUnit(ASTContext &p_context) override
  {
    if (p_context.getDiagnostics().hasErrorOccurred())
    {
      return;
    }
    Lower lower(p_context);
    const auto program = lower.Build();
    for (const auto &[id, fn] : program)
    {
      if (!fn.root_)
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
      results_->Record(fn, Analyze(program, id, trace));
      if (lower.threads_.contains(id))
      {
        auto &t = lower.threads_.at(id);
        auto races = CheckRaces(t);
        results_->findings_.insert(races.begin(), races.end());
        results_->races_.push_back(
            llvm::json::Object{{"name", fn.name_},
                               {"at", Format(fn.at_)},
                               {"workers", static_cast<int>(t.workers_.size() - 1)},
                               {"status", t.gap_.empty() ? "checked" : "unsupported"},
                               {"reason", t.gap_}});
        if (!json && !t.gap_.empty())
        {
          llvm::errs() << Format(fn.at_) << " " << fn.name_ << " race analysis unsupported ("
                       << t.gap_ << ")\n";
        }
      }
    }
  }

private:
  Results *results_;
};
class Action final : public ASTFrontendAction
{
public:
  explicit Action(Results &p_results) : results_(&p_results)
  {
  }
  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &, llvm::StringRef) override
  {
    return std::make_unique<Consumer>(*results_);
  }

private:
  Results *results_;
};
class Factory final : public tooling::FrontendActionFactory
{
public:
  Results results_;
  std::unique_ptr<FrontendAction> create() override
  {
    return std::make_unique<Action>(results_);
  }
};
} // namespace
int Run(int p_count, const char **p_values)
{
  auto options = tooling::CommonOptionsParser::create(p_count, p_values, category);
  if (!options)
  {
    llvm::errs() << llvm::toString(options.takeError());
    return 2;
  }
  tooling::ClangTool tool(options->getCompilations(), options->getSourcePathList());
  tool.appendArgumentsAdjuster(
      tooling::getInsertArgumentAdjuster("-w", tooling::ArgumentInsertPosition::END));
  tool.appendArgumentsAdjuster(tooling::getInsertArgumentAdjuster(
      "-resource-dir=" CPPCATCH_RESOURCE_DIR, tooling::ArgumentInsertPosition::BEGIN));
  Factory factory;
  const int status = tool.run(&factory);
  factory.results_.Print(status);
  if (status)
  {
    return 2;
  }
  return factory.results_.findings_.empty() ? 0 : 1;
}
} // namespace cppcatch
int main(int p_count, const char **p_values)
{
  return cppcatch::Run(p_count, p_values);
}
