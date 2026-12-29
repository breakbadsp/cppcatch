#include "thread_lowering.hpp"
#include "evidence.hpp"
#include <clang/AST/ASTContext.h>
#include <clang/AST/CXXInheritance.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/ExprCXX.h>
#include <clang/Basic/SourceManager.h>
#include <format>
#include <optional>
#include <utility>

namespace cppcatch
{
namespace
{
using namespace clang;
using ExprPtr = const Expr *;
struct Object
{
  const VarDecl *base_{};
  const FieldDecl *field_{};
  std::optional<uint64_t> index_{};
  bool copy_{}; // A by-copy capture shares its declaration with the original.
  std::vector<const FieldDecl *> parents_{};
  auto operator<=>(const Object &) const = default;
};
constexpr int kMaxSteps = 16000;

std::string_view StandardType(QualType p_type)
{
  if (p_type.isNull())
  {
    return {};
  }
  const auto *record = p_type.getNonReferenceType()->getAsCXXRecordDecl();
  if (!record || !record->isInStdNamespace() || !record->getIdentifier())
  {
    return {};
  }
  return record->getName();
}
ExprPtr Unwrap(ExprPtr p_expr)
{
  for (int i = 0; p_expr && i < 32; ++i)
  {
    p_expr = p_expr->IgnoreParenImpCasts();
    if (const auto *material = dyn_cast<MaterializeTemporaryExpr>(p_expr))
    {
      p_expr = material->getSubExpr();
    }
    else if (const auto *cleanup = dyn_cast<ExprWithCleanups>(p_expr))
    {
      p_expr = cleanup->getSubExpr();
    }
    else if (const auto *bind = dyn_cast<CXXBindTemporaryExpr>(p_expr))
    {
      p_expr = bind->getSubExpr();
    }
    else
    {
      break;
    }
  }
  return p_expr;
}
const VarDecl *Variable(ExprPtr p_expr)
{
  const auto *ref = dyn_cast_or_null<DeclRefExpr>(Unwrap(p_expr));
  const auto *var = ref ? dyn_cast<VarDecl>(ref->getDecl()) : nullptr;
  return var ? var->getCanonicalDecl() : nullptr;
}
const CXXRecordDecl *ClassOf(QualType p_type)
{
  const auto type = p_type.getNonReferenceType();
  return type->isPointerType() ? type->getPointeeCXXRecordDecl() : type->getAsCXXRecordDecl();
}
// A base that occurs twice holds separate copies of its fields, which one key cannot tell apart.
bool HasSingleBase(const ASTContext &p_context, const CXXRecordDecl *p_object,
                   const CXXRecordDecl *p_base)
{
  if (!p_object || !p_base || !p_object->hasDefinition())
  {
    return false;
  }
  if (p_object->getCanonicalDecl() == p_base->getCanonicalDecl())
  {
    return true;
  }
  CXXBasePaths paths;
  return p_object->isDerivedFrom(p_base, paths) &&
         !paths.isAmbiguous(p_context.getCanonicalTagType(p_base));
}
bool HasLaunch(const Stmt *p_stmt, int p_depth = 0)
{
  if (!p_stmt || isa<LambdaExpr>(p_stmt) || p_depth >= 160)
  {
    return false;
  }
  if (const auto *ctor = dyn_cast<CXXConstructExpr>(p_stmt))
  {
    const auto type = StandardType(ctor->getType());
    if (type == "thread" || type == "jthread")
    {
      return true;
    }
  }
  if (const auto *call = dyn_cast<CallExpr>(p_stmt))
  {
    const auto *fn = call->getDirectCallee();
    if (fn && fn->getIdentifier() &&
        (fn->getName() == "pthread_create" || (fn->isInStdNamespace() && fn->getName() == "async")))
    {
      return true;
    }
  }
  for (const auto *child : p_stmt->children())
  {
    if (HasLaunch(child, p_depth + 1))
    {
      return true;
    }
  }
  return false;
}
struct Lane
{
  int id_{};
  std::set<int> locks_;
  std::map<const VarDecl *, Object> aliases_;
  Object receiver_{};
  // A default member initializer names the object being built, not receiver_.
  bool constructing_{};
  SourceLocation call_; // Outermost call or construction that reached this code.
  const Stmt *helper_body_{};
  std::set<Object> private_;
  std::map<const VarDecl *, Object> pointers_;
  std::set<const VarDecl *> local_mutexes_;
  Object Actual(const VarDecl *p_var) const
  {
    return aliases_.contains(p_var) ? aliases_.at(p_var) : Object{p_var};
  }
  bool IsPrivate(const VarDecl *p_var) const
  {
    const auto key = Actual(p_var);
    return private_.contains({.base_ = key.base_, .copy_ = key.copy_});
  }
  std::map<const VarDecl *, int> threads_;
};
class Builder final
{
public:
  Builder(const ASTContext &p_context, const ThreadSymbol &p_symbol, bool p_evidence)
      : context_(&p_context), symbol_(&p_symbol), evidence_(p_evidence)
  {
  }
  ThreadTrace Run(const FunctionDecl &p_function, bool p_root);

private:
  const ASTContext *context_;
  ThreadTrace trace_;
  const ThreadSymbol *symbol_;
  bool evidence_;
  std::map<std::pair<Object, int>, int> objects_;
  void Summarize(const FunctionDecl &p_function);
  void Defer(const Lane &p_lane, const FunctionDecl &p_fn);
  Access Describe(const Object &p_object);
  // Stable factory results in the launching scope each name a distinct allocation.
  std::map<const VarDecl *, QualType> managed_;
  struct Sequence
  {
    QualType element_;
    uint64_t size_;
  };
  std::map<const VarDecl *, Sequence> sequences_;
  // A map's structure and the mapped values are separate memory locations.
  struct MapEntry
  {
    size_t index_;
    std::set<int> visitors_;
  };
  std::map<const VarDecl *, std::map<std::string, MapEntry>> maps_;
  bool SequenceLocal(const VarDecl &p_var, ExprPtr p_init);
  Object Subscript(const Lane &p_lane, const CXXOperatorCallExpr &p_op);
  bool Owner(Lane &p_lane, const VarDecl &p_var, ExprPtr p_init);
  Object SharedCopy(const Lane &p_lane, ExprPtr p_init) const;
  Object Managed(const Lane &p_lane, ExprPtr p_handle) const;
  Object ReturnedField(const Lane &p_lane, const FunctionDecl *p_fn, ExprPtr p_object,
                       bool p_pointer) const;
  int step_{};
  // Traversal cannot establish an insertion before a size read in a sibling
  // operand unless the language orders their evaluations.
  int map_steps_{};
  void CheckOrder(int p_begin, int p_middle)
  {
    if (p_begin != p_middle && p_middle != map_steps_)
    {
      Gap("unordered map evaluation");
    }
  }
  bool atomic_{};
  // A local flag is constant only if no traced access can change its value.
  std::set<int> writes_;
  std::map<const VarDecl *, int> counters_;
  void Branch(Lane &p_lane, const IfStmt &p_branch, int p_depth);
  void Loop(Lane &p_lane, const ForStmt &p_loop, int p_depth);
  void Range(Lane &p_lane, const CXXForRangeStmt &p_loop, int p_depth);
  std::set<const FunctionDecl *> active_;
  void Gap(const char *p_reason)
  {
    if (trace_.gap_.empty())
    {
      trace_.gap_ = p_reason;
    }
  }
  Location At(SourceLocation p_at) const
  {
    const auto loc = context_->getSourceManager().getPresumedLoc(p_at);
    if (!loc.isValid())
    {
      return {};
    }
    return {evidence_ ? Evidence::Absolute(context_->getSourceManager(), loc.getFilename())
                      : loc.getFilename(),
            loc.getLine(), loc.getColumn()};
  }
  Object Resolve(const Lane &p_lane, ExprPtr p_expr);
  Object Member(const Lane &p_lane, const MemberExpr &p_expr, unsigned p_depth = 0) const;
  static Object Named(const Lane &p_lane, const VarDecl *p_var);
  Object Pointee(const Lane &p_lane, ExprPtr p_pointer) const;
  Object Element(const Lane &p_lane, const ArraySubscriptExpr &p_expr);
  void Record(const Lane &p_lane, Object p_object, SourceLocation p_at, bool p_write);
  void Construct(Lane &p_lane, const CXXConstructExpr &p_ctor, int p_depth);
  void Helper(Lane &p_lane, const CallExpr &p_call, int p_depth);
  bool BindReceiver(const Lane &p_lane, Lane &p_frame, const CXXMemberCallExpr &p_call);
  bool BindPointer(Lane &p_lane, Lane &p_frame, const ParmVarDecl &p_param, ExprPtr p_arg,
                   int p_depth);
  void BindArgument(Lane &p_lane, Lane &p_frame, const ParmVarDecl &p_param, ExprPtr p_arg,
                    int p_depth);
  int Id(const Object &p_object, int p_worker = 0)
  {
    // Globals keep one identity across traces. Only local mutexes need a worker key.
    if (p_object.base_ && p_object.base_->hasGlobalStorage() && !p_object.field_ &&
        !p_object.index_ && !p_object.copy_)
    {
      return -(*symbol_)(*p_object.base_);
    }
    return objects_
        .try_emplace(std::pair{p_object, p_worker}, static_cast<int>(objects_.size() + 1))
        .first->second;
  }
  int Mutex(const Lane &p_lane, const Object &p_key)
  {
    const int id = Id(p_key, p_lane.local_mutexes_.contains(p_key.base_) ? p_lane.id_ : 0);
    if (p_key.base_ && p_key.base_->getType()->isReferenceType() &&
        !trace_.parameters_.contains(id))
    {
      Gap("unresolved lock identity");
    }
    if (evidence_ && p_key.base_)
    {
      trace_.lock_names_.try_emplace(id, p_key.field_ ? p_key.field_->getNameAsString()
                                                      : p_key.base_->getNameAsString());
    }
    return id;
  }
  void AccessAt(Lane &p_lane, ExprPtr p_expr, bool p_write);
  void Walk(Lane &p_lane, const Stmt *p_stmt, int p_depth);
  void Block(Lane &p_lane, const CompoundStmt &p_body, int p_depth);
  void Launch(Lane &p_parent, const VarDecl &p_handle, const CXXConstructExpr &p_ctor);
  void Method(Lane &p_lane, const CXXMemberCallExpr &p_call, int p_depth);
};
Object Builder::Managed(const Lane &p_lane, ExprPtr p_handle) const
{
  const auto *var = Variable(p_handle);
  if (!var || (StandardType(var->getType()) != "shared_ptr" &&
               StandardType(var->getType()) != "unique_ptr"))
  {
    return {};
  }
  const auto key = p_lane.Actual(var);
  return managed_.contains(key.base_) && !key.field_ && !key.index_ ? key : Object{};
}
Object Builder::SharedCopy(const Lane &p_lane, ExprPtr p_init) const
{
  const auto *ctor = dyn_cast_or_null<CXXConstructExpr>(Unwrap(p_init));
  if (!ctor || !ctor->getConstructor()->isCopyConstructor() || ctor->getNumArgs() != 1 ||
      StandardType(ctor->getType()) != "shared_ptr")
  {
    return {};
  }
  return Managed(p_lane, ctor->getArg(0));
}
bool Builder::Owner(Lane &p_lane, const VarDecl &p_var, ExprPtr p_init)
{
  if (p_var.hasGlobalStorage() || p_var.getType()->isReferenceType())
  {
    return false;
  }
  if (const auto copy = SharedCopy(p_lane, p_init); copy != Object{})
  {
    p_lane.aliases_[&p_var] = copy;
    return true;
  }
  const auto *call = dyn_cast_or_null<CallExpr>(p_init);
  const auto *fn = call ? call->getDirectCallee() : nullptr;
  if (!fn || !fn->isInStdNamespace() || !fn->getIdentifier() ||
      (fn->getName() != "make_unique" && fn->getName() != "make_shared"))
  {
    return false;
  }
  const auto *spec =
      dyn_cast_or_null<ClassTemplateSpecializationDecl>(p_var.getType()->getAsCXXRecordDecl());
  if (!spec || !spec->getTemplateArgs().size() ||
      spec->getTemplateArgs()[0].getKind() != TemplateArgument::Type)
  {
    return false;
  }
  const auto type = spec->getTemplateArgs()[0].getAsType();
  if (type->isArithmeticType())
  {
    if (call->getNumArgs() > 1 ||
        (call->getNumArgs() &&
         !isa<IntegerLiteral, FloatingLiteral, CXXBoolLiteralExpr>(Unwrap(call->getArg(0)))))
    {
      return false;
    }
  }
  else
  {
    const auto *record = type->getAsCXXRecordDecl();
    if (!record || !record->hasDefinition() || !record->isAggregate() || record->isUnion() ||
        record->getNumBases() || !record->hasTrivialDestructor() || call->getNumArgs())
    {
      return false;
    }
    for (const auto *field : record->fields())
    {
      const auto *init = field->getInClassInitializer();
      if (!field->getType()->isArithmeticType() || field->isBitField() ||
          (init && !init->isCXX11ConstantExpr(*context_)))
      {
        return false;
      }
    }
  }
  managed_[&p_var] = type;
  return true;
}
// Only a direct return of this object's field has no other effects to trace.
Object Builder::ReturnedField(const Lane &p_lane, const FunctionDecl *p_fn, ExprPtr p_object,
                              bool p_pointer) const
{
  const auto *method = dyn_cast_or_null<CXXMethodDecl>(p_fn);
  const auto key = p_lane.Actual(Variable(p_object));
  if (!method || method->isStatic() || method->isVirtual() || method->getNumParams() ||
      !managed_.contains(key.base_) || key.field_ || key.index_ ||
      method->getReturnType()->isPointerType() != p_pointer ||
      (!p_pointer && !method->getReturnType()->isLValueReferenceType()))
  {
    return {};
  }
  const auto *body = dyn_cast_or_null<CompoundStmt>(method->getBody());
  const auto *ret = body && body->size() == 1 ? dyn_cast<ReturnStmt>(body->body_front()) : nullptr;
  const auto *value = ret && ret->getRetValue() ? ret->getRetValue()->IgnoreParens() : nullptr;
  if (p_pointer)
  {
    const auto *address = dyn_cast_or_null<UnaryOperator>(value);
    if (!address || address->getOpcode() != UO_AddrOf)
    {
      return {};
    }
    value = address->getSubExpr()->IgnoreParens();
  }
  const auto *member = dyn_cast_or_null<MemberExpr>(value);
  const auto *field = member ? dyn_cast<FieldDecl>(member->getMemberDecl()) : nullptr;
  const auto *record = managed_.at(key.base_)->getAsCXXRecordDecl();
  if (!record || !field || !isa<CXXThisExpr>(member->getBase()->IgnoreParens()) ||
      field->getParent() != record->getDefinition())
  {
    return {};
  }
  return {key.base_, field};
}
bool StandardMethod(const FunctionDecl *p_function)
{
  const auto *method = dyn_cast_or_null<CXXMethodDecl>(p_function);
  return method && method->getParent()->isInStdNamespace();
}
Object Builder::Pointee(const Lane &p_lane, ExprPtr p_pointer) const
{
  const auto *expr = Unwrap(p_pointer);
  if (const auto *op = dyn_cast_or_null<CXXOperatorCallExpr>(expr);
      op && op->getOperator() == OO_Arrow && op->getNumArgs() == 1 &&
      StandardMethod(op->getDirectCallee()))
  {
    return Managed(p_lane, op->getArg(0));
  }
  if (const auto *call = dyn_cast_or_null<CXXMemberCallExpr>(expr))
  {
    const auto *fn = call->getMethodDecl();
    if (StandardMethod(fn) && fn->getIdentifier() && fn->getName() == "get" && !call->getNumArgs())
    {
      return Managed(p_lane, call->getImplicitObjectArgument());
    }
    if (!call->getNumArgs())
    {
      return ReturnedField(p_lane, fn, call->getImplicitObjectArgument(), true);
    }
  }
  const auto key = p_lane.Actual(Variable(p_pointer));
  if (key.field_ || key.index_ || !p_lane.pointers_.contains(key.base_))
  {
    return {};
  }
  return p_lane.pointers_.at(key.base_);
}
Object Builder::Element(const Lane &p_lane, const ArraySubscriptExpr &p_expr)
{
  const auto *base = Unwrap(p_expr.getBase());
  const auto *array = context_->getAsConstantArrayType(base->getType());
  const auto *subscript = p_expr.getIdx();
  const auto index =
      subscript->isValueDependent() ? std::nullopt : subscript->getIntegerConstantExpr(*context_);
  const auto counter = counters_.find(Variable(subscript));
  if (array && array->getElementType()->isScalarType() && counter != counters_.end() &&
      array->getSize().ugt(counter->second) && isa<DeclRefExpr, MemberExpr>(base))
  {
    auto key = Resolve(p_lane, base);
    if (key != Object{} && !key.index_)
    {
      key.index_ = counter->second;
      return key;
    }
  }
  if (!array || !array->getElementType()->isScalarType() || !index || index->isNegative() ||
      index->getActiveBits() > 64 || array->getSize().ule(index->getZExtValue()) ||
      !isa<DeclRefExpr, MemberExpr>(base))
  {
    Gap("unresolved array element");
    return {};
  }
  auto key = Resolve(p_lane, base);
  if (key == Object{} || key.index_)
  {
    Gap("unresolved array element");
    return {};
  }
  key.index_ = index->getZExtValue();
  return key;
}
// Only outer-scope, pre-launch storage is stable for the entire trace.
// Any mutating container method remains an unsupported effect.
bool Builder::SequenceLocal(const VarDecl &p_var, ExprPtr p_init)
{
  const auto *spec =
      dyn_cast_or_null<ClassTemplateSpecializationDecl>(p_var.getType()->getAsCXXRecordDecl());
  if (!spec || spec->getTemplateArgs().size() != 2 || !p_var.hasLocalStorage())
  {
    return false;
  }
  const auto &args = spec->getTemplateArgs();
  const bool array = StandardType(p_var.getType()) == "array";
  if (args[0].getKind() != TemplateArgument::Type ||
      args[1].getKind() != (array ? TemplateArgument::Integral : TemplateArgument::Type))
  {
    return false;
  }
  const auto element = args[0].getAsType();
  if (!element->isArithmeticType())
  {
    return false;
  }
  if (array)
  {
    const auto &count = args[1].getAsIntegral();
    if (count.getActiveBits() > 64)
    {
      return false;
    }
    sequences_[&p_var] = {element, count.getZExtValue()};
    return true;
  }
  const auto *allocator = args[1].getAsType()->getAsCXXRecordDecl();
  const auto *ctor = dyn_cast_or_null<CXXConstructExpr>(p_init);
  if (element->isBooleanType() || !allocator || !allocator->isInStdNamespace() ||
      !allocator->getIdentifier() || allocator->getName() != "allocator" || !ctor ||
      !ctor->getNumArgs() || !ctor->getConstructor()->getParamDecl(0)->getType()->isIntegerType())
  {
    return false;
  }
  const auto *count = dyn_cast<IntegerLiteral>(Unwrap(ctor->getArg(0)));
  if (!count || count->getValue().getActiveBits() > 31)
  {
    return false;
  }
  for (unsigned i = 1; i < ctor->getNumArgs(); ++i)
  {
    if (!isa<CXXDefaultArgExpr>(ctor->getArg(i)) &&
        !isa<IntegerLiteral, FloatingLiteral>(Unwrap(ctor->getArg(i))))
    {
      return false;
    }
  }
  sequences_[&p_var] = {element, count->getValue().getZExtValue()};
  return true;
}
bool StringMap(const VarDecl &p_var, const CXXConstructExpr *p_ctor)
{
  if (!p_ctor || p_ctor->getNumArgs() || !p_var.hasLocalStorage())
  {
    return false;
  }
  const auto *map =
      dyn_cast_or_null<ClassTemplateSpecializationDecl>(p_var.getType()->getAsCXXRecordDecl());
  if (!map || map->getTemplateArgs().size() != 4)
  {
    return false;
  }
  const auto &args = map->getTemplateArgs();
  const auto *key =
      dyn_cast_or_null<ClassTemplateSpecializationDecl>(args[0].getAsType()->getAsCXXRecordDecl());
  if (!key || StandardType(args[0].getAsType()) != "basic_string" ||
      key->getTemplateArgs().size() != 3 || !args[1].getAsType()->isArithmeticType() ||
      StandardType(args[2].getAsType()) != "less" ||
      StandardType(args[3].getAsType()) != "allocator")
  {
    return false;
  }
  const auto &text = key->getTemplateArgs();
  return text[0].getAsType()->isCharType() && StandardType(text[1].getAsType()) == "char_traits" &&
         StandardType(text[2].getAsType()) == "allocator";
}
Object Builder::Subscript(const Lane &p_lane, const CXXOperatorCallExpr &p_op)
{
  auto key = Named(p_lane, Variable(p_op.getArg(0)));
  const auto seq = sequences_.find(key.base_);
  const auto *index = p_op.getArg(1);
  if (auto map = maps_.find(key.base_); map != maps_.end() && !key.field_ && !key.index_)
  {
    const auto *ctor = dyn_cast<CXXConstructExpr>(Unwrap(index));
    const auto *text = ctor && ctor->getNumArgs() == 2 && isa<CXXDefaultArgExpr>(ctor->getArg(1))
                           ? dyn_cast<StringLiteral>(Unwrap(ctor->getArg(0)))
                           : nullptr;
    if (!text || text->getCharByteWidth() != 1 || text->getLength() > 256 ||
        text->getBytes().contains('\0'))
    {
      Gap("unknown map key");
      return {};
    }
    auto &keys = map->second;
    auto &entry = keys.try_emplace(text->getBytes().str(), MapEntry{keys.size(), {}}).first->second;
    // Traversal order across overlapping workers does not determine the
    // inserter. Each worker can insert until a prior lookup is ordered first.
    const bool known = std::ranges::any_of(
        entry.visitors_, [&](int p_worker)
        { return !p_worker || p_worker == p_lane.id_ || trace_.workers_[p_worker].join_; });
    entry.visitors_.insert(p_lane.id_);
    Record(p_lane, key, p_op.getExprLoc(), !known);
    if (!known && trace_.gap_.empty())
    {
      trace_.accesses_.back().insertion_ = entry.index_;
    }
    key.index_ = entry.index_;
    return key;
  }
  if (seq == sequences_.end() || key.field_ || key.index_ || index->isValueDependent())
  {
    return {};
  }
  if (const auto it = counters_.find(Variable(index)); it != counters_.end())
  {
    key.index_ = it->second;
  }
  else if (const auto *literal = dyn_cast<IntegerLiteral>(Unwrap(index));
           literal && literal->getValue().getActiveBits() <= 64)
  {
    key.index_ = literal->getValue().getZExtValue();
  }
  if (!key.index_ || *key.index_ >= seq->second.size_)
  {
    Gap("unresolved array element");
    return {};
  }
  return key;
}
// Only a constant-initialized static followed by a direct reference return
// can be resolved without executing the accessor and its effects.
Object StaticScalar(const CallExpr &p_call)
{
  const auto *fn = p_call.getDirectCallee();
  if (!fn || isa<CXXMethodDecl>(fn) || p_call.getNumArgs() ||
      !isa<DeclRefExpr>(Unwrap(p_call.getCallee())) ||
      !fn->getReturnType()->isLValueReferenceType())
  {
    return {};
  }
  const auto *body = dyn_cast_or_null<CompoundStmt>(fn->getBody());
  if (!body || body->size() != 2)
  {
    return {};
  }
  const auto *decl = dyn_cast<DeclStmt>(body->body_front());
  const auto *ret = dyn_cast<ReturnStmt>(body->body_back());
  const auto *var =
      decl && decl->isSingleDecl() ? dyn_cast<VarDecl>(decl->getSingleDecl()) : nullptr;
  if (!var || !var->isStaticLocal() || var->getTLSKind() != VarDecl::TLS_None ||
      !var->getType()->isArithmeticType() || !var->hasConstantInitialization() || !ret ||
      Variable(ret->getRetValue()) != var)
  {
    return {};
  }
  return {var};
}
Object Builder::Resolve(const Lane &p_lane, ExprPtr p_expr)
{
  const auto *expr = Unwrap(p_expr);
  if (const auto *name = dyn_cast_or_null<DeclRefExpr>(expr))
  {
    if (const auto *binding = dyn_cast<BindingDecl>(name->getDecl()))
    {
      expr = binding->getBinding();
    }
  }
  if (const auto *op = dyn_cast_or_null<CXXOperatorCallExpr>(expr);
      op && op->getOperator() == OO_Star && op->getNumArgs() == 1)
  {
    return StandardMethod(op->getDirectCallee())
               ? Managed(p_lane, op->getArg(0))
               : ReturnedField(p_lane, op->getDirectCallee(), op->getArg(0), false);
  }
  if (const auto *op = dyn_cast_or_null<CXXOperatorCallExpr>(expr);
      op && op->getOperator() == OO_Subscript && op->getNumArgs() == 2 &&
      StandardMethod(op->getDirectCallee()))
  {
    return Subscript(p_lane, *op);
  }
  if (const auto *element = dyn_cast_or_null<ArraySubscriptExpr>(expr))
  {
    return Element(p_lane, *element);
  }
  if (const auto *deref = dyn_cast_or_null<UnaryOperator>(expr);
      deref && deref->getOpcode() == UO_Deref)
  {
    return Pointee(p_lane, deref->getSubExpr());
  }
  if (const auto *member = dyn_cast_or_null<MemberExpr>(expr))
  {
    return Member(p_lane, *member);
  }
  if (const auto *call = dyn_cast_or_null<CallExpr>(expr))
  {
    return StaticScalar(*call);
  }
  return Named(p_lane, Variable(expr));
}
Object Builder::Named(const Lane &p_lane, const VarDecl *p_var)
{
  const auto key = p_lane.Actual(p_var);
  // Clang omits the capture of a reference with a constant initializer. Such a
  // name without a known target is some other object, never a new one.
  const bool unbound = p_var && p_var->getType()->isReferenceType() && !isa<ParmVarDecl>(p_var) &&
                       !p_var->hasGlobalStorage() && !p_lane.aliases_.contains(p_var);
  const bool per_thread =
      p_var && p_var->getTLSKind() != VarDecl::TLS_None && p_var == key.base_ && p_lane.id_;
  return !p_var || unbound || per_thread || p_lane.IsPrivate(p_var) ? Object{} : key;
}
Object Builder::Member(const Lane &p_lane, const MemberExpr &p_expr, unsigned p_depth) const
{
  constexpr unsigned kMaxFields = 16;
  if (p_depth >= kMaxFields)
  {
    return {};
  }
  const auto *field = dyn_cast<FieldDecl>(p_expr.getMemberDecl());
  if (!field || field->isBitField() || field->getParent()->isUnion() ||
      field->getType()->isReferenceType())
  {
    return {};
  }
  const auto *object = Unwrap(p_expr.getBase());
  Object key;
  if (isa<CXXThisExpr>(object))
  {
    if (p_lane.constructing_)
    {
      return {};
    }
    key = p_lane.receiver_;
  }
  else
  {
    const auto *member = dyn_cast<MemberExpr>(object);
    key = p_expr.isArrow() ? Pointee(p_lane, object)
          : member         ? Member(p_lane, *member, p_depth + 1)
                           : Named(p_lane, Variable(object));
    if (key == Object{})
    {
      return {};
    }
  }
  if (key.index_ || key.parents_.size() >= kMaxFields)
  {
    return {};
  }
  const auto type = key.field_                     ? key.field_->getType()
                    : managed_.contains(key.base_) ? managed_.at(key.base_)
                    : key.base_                    ? key.base_->getType()
                                                   : object->getType();
  if (!HasSingleBase(*context_, ClassOf(type), dyn_cast<CXXRecordDecl>(field->getParent())))
  {
    return {};
  }
  if (key.field_)
  {
    key.parents_.push_back(key.field_);
  }
  key.field_ = field;
  return key;
}
void Builder::AccessAt(Lane &p_lane, ExprPtr p_expr, bool p_write)
{
  if (StandardType(p_expr->getType()) == "atomic")
  {
    atomic_ = true;
    return;
  }
  if (!p_expr->getType()->isScalarType())
  {
    return Gap("non-scalar access");
  }
  if (p_write && p_expr->getType()->isPointerType())
  {
    return Gap("pointer reassignment");
  }
  const auto object = Resolve(p_lane, p_expr);
  if (object == Object{})
  {
    const auto *name = dyn_cast<DeclRefExpr>(Unwrap(p_expr));
    const auto *var = Variable(p_expr);
    if ((name && isa<EnumConstantDecl>(name->getDecl())) ||
        (var && ((var->getTLSKind() != VarDecl::TLS_None && !var->getType()->isReferenceType()) ||
                 p_lane.IsPrivate(var))))
    {
      return;
    }
    return Gap("unresolved memory access");
  }
  Record(p_lane, object, p_expr->getExprLoc(), p_write);
}
void Builder::Record(const Lane &p_lane, Object p_object, SourceLocation p_at, bool p_write)
{
  if (trace_.accesses_.size() >= kMaxAccesses)
  {
    return Gap("access limit");
  }
  if (!p_object.index_ && maps_.contains(p_object.base_))
  {
    ++map_steps_;
  }
  auto access = Describe(p_object);
  access.at_ = At(p_at);
  access.worker_ = p_lane.id_;
  access.step_ = ++step_;
  access.write_ = p_write;
  access.locks_ = p_lane.locks_;
  if (p_write)
  {
    writes_.insert(access.object_);
    if (trace_.flags_.contains(access.object_))
    {
      return Gap("thread control flow");
    }
  }
  if (p_lane.call_.isValid())
  {
    access.call_ = At(p_lane.call_);
  }
  trace_.accesses_.push_back(std::move(access));
}
Access Builder::Describe(const Object &p_object)
{
  const auto *base = p_object.base_;
  const auto *decl = p_object.field_ ? static_cast<const ValueDecl *>(p_object.field_) : base;
  Access access{};
  access.object_ = Id(p_object);
  access.name_ = decl->getNameAsString();
  for (auto it = p_object.parents_.rbegin(); it != p_object.parents_.rend(); ++it)
  {
    access.name_ = (*it)->getNameAsString() + "." + access.name_;
  }
  auto type = decl->getType().getNonReferenceType();
  if (p_object.index_)
  {
    if (maps_.contains(base))
    {
      access.name_ += std::format(" mapped value #{}", *p_object.index_);
      return access;
    }
    access.name_ += std::format("[{}]", *p_object.index_);
    access.index_ = p_object.index_;
    if (const auto *array = context_->getAsConstantArrayType(type))
    {
      type = array->getElementType();
    }
    else if (const auto it = sequences_.find(base); it != sequences_.end())
    {
      type = it->second.element_;
    }
    else
    {
      Gap("unresolved array element");
      return {};
    }
  }
  access.reference_ = !base || (base->getType()->isReferenceType() &&
                                (isa<ParmVarDecl>(base) || base->hasGlobalStorage()));
  if (access.reference_ || base->hasGlobalStorage())
  {
    access.external_type_ = type.getCanonicalType().getUnqualifiedType().getAsString();
    access.field_ = p_object.field_ ? Id({nullptr, p_object.field_}) : 0;
  }
  return access;
}
void Builder::Launch(Lane &p_parent, const VarDecl &p_handle, const CXXConstructExpr &p_ctor)
{
  if (p_parent.id_ || p_parent.call_.isValid() || !p_ctor.getNumArgs() ||
      trace_.workers_.size() >= 65)
  {
    return Gap("unsupported thread launch");
  }
  Lane child;
  child.aliases_ = p_parent.aliases_;
  const auto *callable = Unwrap(p_ctor.getArg(0));
  if (const auto *named = Variable(callable); named && named->hasInit())
  {
    callable = Unwrap(named->getInit());
    if (const auto *lambda = dyn_cast<LambdaExpr>(callable))
    {
      for (const auto &capture : lambda->captures())
      {
        if (capture.getCaptureKind() != LCK_ByRef)
        {
          return Gap("named closure copy");
        }
      }
    }
  }
  const FunctionDecl *fn = nullptr;
  if (const auto *lambda = dyn_cast<LambdaExpr>(callable))
  {
    if (lambda->isGenericLambda())
    {
      return Gap("generic worker");
    }
    fn = lambda->getCallOperator();
    auto init = lambda->capture_init_begin();
    for (const auto &capture : lambda->captures())
    {
      const auto *expr = *init++;
      if (capture.getCaptureKind() == LCK_This)
      {
        continue;
      }
      if (capture.capturesVariable() && capture.getCaptureKind() == LCK_ByCopy)
      {
        const auto copy = SharedCopy(p_parent, expr);
        const auto *var = dyn_cast<VarDecl>(capture.getCapturedVar());
        if (var && copy != Object{})
        {
          child.aliases_[var->getCanonicalDecl()] = copy;
          continue;
        }
      }
      if (!capture.capturesVariable() || !Variable(expr))
      {
        return Gap("unresolved capture");
      }
      const auto *var = dyn_cast<VarDecl>(capture.getCapturedVar());
      if (!var)
      {
        return Gap("unsupported capture");
      }
      const auto *name = var->getCanonicalDecl();
      const auto source = p_parent.Actual(Variable(expr));
      const bool copied = capture.getCaptureKind() != LCK_ByRef;
      if (copied)
      {
        AccessAt(p_parent, expr, false);
      }
      // Naming a reference with a constant initializer always reaches its target,
      // so the body never uses the copy.
      const bool uses_copy = copied && !(var->getType()->isReferenceType() &&
                                         var->isUsableInConstantExpressions(*context_));
      if (p_parent.pointers_.contains(source.base_))
      {
        child.pointers_[uses_copy ? name : source.base_] = p_parent.pointers_.at(source.base_);
      }
      child.aliases_[name] = uses_copy ? Object{.base_ = name, .copy_ = true} : source;
      if (uses_copy)
      {
        child.private_.insert(child.aliases_.at(name));
      }
    }
  }
  else if (const auto *ref = dyn_cast<DeclRefExpr>(callable))
  {
    fn = dyn_cast<FunctionDecl>(ref->getDecl());
  }
  // Focus must retain the launcher even if argument binding stops the trace.
  if (evidence_ && fn)
  {
    trace_.callees_.insert((*symbol_)(*fn));
  }
  if (!fn || fn->getNumParams() + 1 != p_ctor.getNumArgs())
  {
    return Gap("unresolved worker");
  }
  if (const auto *definition = fn->getDefinition())
  {
    fn = definition;
  }
  const int begin = map_steps_;
  for (unsigned i = 0; i < fn->getNumParams(); ++i)
  {
    const int before = map_steps_;
    const auto *param = fn->getParamDecl(i);
    const auto *arg = Unwrap(p_ctor.getArg(i + 1));
    if (!param->getType()->isReferenceType())
    {
      if (param->getType()->isRecordType())
      {
        return Gap("worker record copy");
      }
      if (param->getType()->isPointerType())
      {
        if (!BindPointer(p_parent, child, *param, p_ctor.getArg(i + 1), 0))
        {
          return Gap("unresolved worker pointer");
        }
      }
      else
      {
        if (arg->isGLValue() && arg->getType()->isScalarType())
        {
          AccessAt(p_parent, arg, false);
        }
        else
        {
          Walk(p_parent, p_ctor.getArg(i + 1), 0);
        }
      }
      child.private_.insert({param});
      if (!p_ctor.isListInitialization())
      {
        CheckOrder(begin, before);
      }
      continue;
    }
    const auto *call = dyn_cast<CallExpr>(arg);
    const auto *callee = call ? call->getDirectCallee() : nullptr;
    if (!callee || !callee->isInStdNamespace() || !callee->getIdentifier() ||
        (callee->getName() != "ref" && callee->getName() != "cref") || call->getNumArgs() != 1 ||
        !Variable(call->getArg(0)))
    {
      return Gap("unresolved worker reference");
    }
    child.aliases_[param] = p_parent.Actual(Variable(call->getArg(0)));
  }
  child.id_ = static_cast<int>(trace_.workers_.size());
  p_parent.threads_[&p_handle] = child.id_;
  trace_.workers_.push_back({At(p_handle.getLocation()), ++step_, 0});
  if (!fn->getBody())
  {
    child.call_ = p_handle.getLocation();
    return Defer(child, *fn);
  }
  Walk(child, fn->getBody(), 0);
  if (!child.locks_.empty())
  {
    Gap("unbalanced worker lock");
  }
}
bool Builder::BindReceiver(const Lane &p_lane, Lane &p_frame, const CXXMemberCallExpr &p_call)
{
  const auto *method = p_call.getMethodDecl();
  const auto *object = p_call.getImplicitObjectArgument();
  if (!method || method->isVirtual() || method->getParent()->getNumBases())
  {
    return false;
  }
  if (!HasSingleBase(*context_, ClassOf(Unwrap(object)->getType()), method->getParent()))
  {
    return false;
  }
  if (isa<CXXThisExpr>(Unwrap(object)))
  {
    p_frame.receiver_ = p_lane.receiver_;
    return !p_lane.constructing_;
  }
  const auto key =
      object->getType()->isPointerType() ? Pointee(p_lane, object) : Resolve(p_lane, object);
  p_frame.receiver_ = key;
  return key != Object{} && !key.index_;
}
bool Builder::BindPointer(Lane &p_lane, Lane &p_frame, const ParmVarDecl &p_param, ExprPtr p_arg,
                          int p_depth)
{
  const auto *arg = Unwrap(p_arg);
  if (const auto *address = dyn_cast<UnaryOperator>(arg);
      address && address->getOpcode() == UO_AddrOf)
  {
    p_frame.pointers_[&p_param] = Resolve(p_lane, address->getSubExpr());
  }
  else
  {
    const auto target = Pointee(p_lane, arg);
    if (target == Object{})
    {
      return false;
    }
    p_frame.pointers_[&p_param] = target;
    Walk(p_lane, p_arg, p_depth + 1);
  }
  p_frame.private_.insert({&p_param});
  return p_frame.pointers_.at(&p_param) != Object{};
}
void Builder::BindArgument(Lane &p_lane, Lane &p_frame, const ParmVarDecl &p_param, ExprPtr p_arg,
                           int p_depth)
{
  const auto type = p_param.getType();
  if (type->isPointerType())
  {
    if (!BindPointer(p_lane, p_frame, p_param, p_arg, p_depth))
    {
      Gap("unresolved helper argument");
    }
    return;
  }
  const auto *value = p_arg->IgnoreParens();
  if (const auto *cleanup = dyn_cast<ExprWithCleanups>(value))
  {
    value = cleanup->getSubExpr()->IgnoreParens();
  }
  // A converted or temporary argument is evaluated here. The helper sees only the copy.
  const bool temporary = isa<MaterializeTemporaryExpr>(value);
  if (type.getNonReferenceType()->isPointerType() ||
      (type->isReferenceType() && !p_arg->isLValue()) ||
      ((temporary || !type->isReferenceType()) && !type.getNonReferenceType()->isScalarType()))
  {
    return Gap("unresolved helper argument");
  }
  if (temporary || !type->isReferenceType())
  {
    Walk(p_lane, value, p_depth + 1);
    p_frame.private_.insert({&p_param});
    return;
  }
  const auto *source = Variable(value);
  if (source && p_lane.IsPrivate(source))
  {
    p_frame.private_.insert({&p_param});
    return;
  }
  const auto key = Resolve(p_lane, value);
  if (key == Object{})
  {
    return Gap("unresolved helper argument");
  }
  p_frame.aliases_[&p_param] = key;
}
void Builder::Helper(Lane &p_lane, const CallExpr &p_call, int p_depth)
{
  const auto *callee = p_call.getDirectCallee();
  const auto *fn = callee && callee->getDefinition() ? callee->getDefinition() : callee;
  if (evidence_ && fn && !fn->isInStdNamespace())
  {
    trace_.callees_.insert((*symbol_)(*fn));
  }
  if (!fn || fn->isVariadic() || fn->isInStdNamespace() || isa<CXXOperatorCallExpr>(p_call) ||
      fn->getNumParams() != p_call.getNumArgs())
  {
    return Gap("unsupported thread effect");
  }
  const auto result = fn->getReturnType();
  if (!result->isVoidType() && (!result->isScalarType() || result->isPointerType()))
  {
    return Gap("unsupported helper result");
  }
  Lane frame;
  frame.id_ = p_lane.id_;
  frame.call_ = p_lane.call_.isValid() ? p_lane.call_ : p_call.getExprLoc();
  frame.locks_ = p_lane.locks_;
  frame.local_mutexes_ = p_lane.local_mutexes_;
  frame.helper_body_ = fn->getBody();
  if (const auto *method = dyn_cast<CXXMemberCallExpr>(&p_call))
  {
    if (!BindReceiver(p_lane, frame, *method))
    {
      return Gap("unresolved helper receiver");
    }
  }
  else if (!isa<DeclRefExpr>(Unwrap(p_call.getCallee())) || isa<CXXMethodDecl>(fn))
  {
    return Gap("unsupported thread effect");
  }
  const int begin = map_steps_;
  for (unsigned i = 0; i < fn->getNumParams(); ++i)
  {
    const int before = map_steps_;
    BindArgument(p_lane, frame, *fn->getParamDecl(i), p_call.getArg(i), p_depth);
    CheckOrder(begin, before);
    if (!trace_.gap_.empty())
    {
      return;
    }
  }
  if (!fn->getBody())
  {
    return Defer(frame, *fn);
  }
  if (!active_.insert(fn).second)
  {
    return Gap("recursive thread helper");
  }
  Walk(frame, fn->getBody(), p_depth + 1);
  active_.erase(fn);
  if (frame.locks_ != p_lane.locks_)
  {
    Gap("unbalanced helper lock");
  }
}
void Builder::Construct(Lane &p_lane, const CXXConstructExpr &p_ctor, int p_depth)
{
  const auto *ctor = p_ctor.getConstructor();
  if (StandardType(p_ctor.getType()) == "atomic" && p_ctor.getNumArgs() == 1 &&
      p_ctor.getArg(0)->getType()->isArithmeticType())
  {
    return Walk(p_lane, p_ctor.getArg(0), p_depth + 1);
  }
  if (!p_ctor.getNumArgs() && (ctor->isTrivial() || StandardType(p_ctor.getType()) == "mutex"))
  {
    return;
  }
  const auto *record = ctor->getParent();
  if (!ctor->isImplicit() || record->isUnion() || record->getNumBases())
  {
    return Gap("unsupported thread effect");
  }
  if (ctor->isDefaultConstructor() && !p_ctor.getNumArgs())
  {
    if (!ctor->hasBody())
    {
      return Gap("unsupported thread effect");
    }
    const auto outer =
        std::exchange(p_lane.call_, p_lane.call_.isValid() ? p_lane.call_ : p_ctor.getExprLoc());
    for (const auto *init : ctor->inits())
    {
      Walk(p_lane, init->getInit(), p_depth + 1);
    }
    p_lane.call_ = outer;
    return;
  }
  if (!ctor->isTrivial() || !ctor->isCopyConstructor() || p_ctor.getNumArgs() != 1 ||
      !Variable(p_ctor.getArg(0)))
  {
    return Gap("unsupported thread effect");
  }
  const auto source = Resolve(p_lane, p_ctor.getArg(0));
  if (!source.base_ || source.field_ || source.index_ ||
      !HasSingleBase(*context_, ClassOf(source.base_->getType()), record))
  {
    return Gap("unresolved aggregate copy");
  }
  for (const auto *field : record->fields())
  {
    if (!field->getType()->isScalarType() || field->isBitField())
    {
      return Gap("unsupported aggregate field");
    }
    Record(p_lane, {source.base_, field}, p_ctor.getArg(0)->getExprLoc(), false);
    if (!trace_.gap_.empty())
    {
      return;
    }
  }
}
void Builder::Method(Lane &p_lane, const CXXMemberCallExpr &p_call, int p_depth)
{
  const auto *fn = p_call.getMethodDecl();
  const auto *object = p_call.getImplicitObjectArgument();
  if (!object || !fn || !fn->getIdentifier())
  {
    return Gap("unknown synchronization");
  }
  const auto name = fn->getName();
  const auto type = StandardType(Unwrap(object)->getType());
  if ((type == "thread" || type == "jthread") && name == "join")
  {
    const auto *handle = Variable(object);
    if (!p_lane.threads_.contains(handle))
    {
      return Gap("unknown join");
    }
    auto &worker = trace_.workers_[p_lane.threads_.at(handle)];
    worker.join_ = ++step_;
    worker.join_at_ = At(p_call.getExprLoc());
    p_lane.threads_.erase(handle);
    return;
  }
  if (type == "map" && (name == "size" || name == "empty") && !p_call.getNumArgs())
  {
    const auto key = Named(p_lane, Variable(object));
    if (maps_.contains(key.base_) && !key.field_ && !key.index_)
    {
      return Record(p_lane, key, p_call.getExprLoc(), false);
    }
  }
  if (type == "atomic")
  {
    // Both the receiver and operand can read ordinary shared data even
    // when the atomic operation itself needs no synchronization model.
    Walk(p_lane, object, p_depth + 1);
    if ((name == "fetch_add" || name == "fetch_sub") && p_call.getNumArgs() == 2 &&
        StandardMethod(fn) && !object->HasSideEffects(*context_))
    {
      const auto *order = dyn_cast<DeclRefExpr>(Unwrap(p_call.getArg(1)));
      const auto *decl = order ? order->getDecl() : nullptr;
      if (decl && decl->isInStdNamespace() && decl->getIdentifier() &&
          decl->getName() == "memory_order_relaxed")
      {
        return Walk(p_lane, p_call.getArg(0), p_depth + 1);
      }
    }
    atomic_ = true;
    for (const auto *arg : p_call.arguments())
    {
      if (!isa<CXXDefaultArgExpr>(arg))
      {
        Walk(p_lane, arg, 0);
      }
    }
    return;
  }
  if (type.empty())
  {
    return Helper(p_lane, p_call, p_depth);
  }
  const auto key = Resolve(p_lane, object);
  if (type != "mutex" || key == Object{})
  {
    return Gap("unknown synchronization");
  }
  const auto id = Mutex(p_lane, key);
  if (name == "lock" && p_lane.locks_.insert(id).second)
  {
    return;
  }
  if (name == "unlock" && p_lane.locks_.erase(id))
  {
    return;
  }
  Gap("unresolved lock");
}
void Builder::Block(Lane &p_lane, const CompoundStmt &p_body, int p_depth)
{
  std::vector<int> guards;
  std::vector<const VarDecl *> handles;
  for (const auto *stmt : p_body.body())
  {
    if (!trace_.gap_.empty())
    {
      return;
    }
    if (isa<ReturnStmt>(stmt) &&
        (stmt != p_body.body_back() || (p_depth > 0 && &p_body != p_lane.helper_body_)))
    {
      return Gap("thread control flow");
    }
    const auto *decls = dyn_cast<DeclStmt>(stmt);
    if (!decls)
    {
      Walk(p_lane, stmt, p_depth + 1);
      continue;
    }
    for (const auto *decl : decls->decls())
    {
      const auto *var = dyn_cast<VarDecl>(decl);
      if (!var)
      {
        continue;
      }
      if (var->isStaticLocal() && var->hasInit() && !var->hasConstantInitialization())
      {
        return Gap("dynamic static initialization");
      }
      const auto type = StandardType(var->getType());
      const auto *init = Unwrap(var->getInit());
      const auto *ctor = dyn_cast_or_null<CXXConstructExpr>(init);
      if (type == "thread" || type == "jthread")
      {
        if (!ctor)
        {
          return Gap("unknown thread handle");
        }
        Launch(p_lane, *var, *ctor);
        handles.push_back(var);
      }
      else if (type == "lock_guard" || type == "scoped_lock" || type == "unique_lock")
      {
        if (!ctor || !ctor->getNumArgs())
        {
          return Gap("unresolved guard");
        }
        for (const auto *arg : ctor->arguments())
        {
          const auto key = Resolve(p_lane, arg);
          if (StandardType(arg->getType()) != "mutex" || key == Object{} ||
              !p_lane.locks_.insert(Mutex(p_lane, key)).second)
          {
            return Gap("unresolved guard");
          }
          guards.push_back(Mutex(p_lane, key));
        }
      }
      else if ((type == "unique_ptr" || type == "shared_ptr") && !var->getType()->isReferenceType())
      {
        // Earlier destruction, reassignment and unknown constructors can change
        // identity or synchronize with another thread.
        if (p_depth || p_lane.id_ || p_lane.call_.isValid() || trace_.workers_.size() != 1 ||
            !Owner(p_lane, *var, init))
        {
          return Gap("unresolved smart pointer");
        }
      }
      else if (type == "map" && !var->getType()->isReferenceType())
      {
        if (p_depth || p_lane.id_ || p_lane.call_.isValid() || trace_.workers_.size() != 1 ||
            !StringMap(*var, ctor))
        {
          return Gap("unsupported thread container");
        }
        maps_.try_emplace(var);
      }
      else if ((type == "vector" || type == "array") && !var->getType()->isReferenceType())
      {
        if (p_depth || p_lane.id_ || p_lane.call_.isValid() || trace_.workers_.size() != 1 ||
            !SequenceLocal(*var, init))
        {
          return Gap("unsupported thread container");
        }
        if (type == "array")
        {
          Walk(p_lane, var->getInit(), p_depth + 1);
        }
      }
      else if (var->getType().isDestructedType() != QualType::DK_none)
      {
        return Gap("unmodeled thread destructor");
      }
      else if (var->getType()->isReferenceType())
      {
        if (!var->hasInit())
        {
          continue; // A local extern declaration names an unknown global object.
        }
        const auto *original = var->getInit()->IgnoreParens();
        if (const auto *cleanup = dyn_cast<ExprWithCleanups>(original))
        {
          original = cleanup->getSubExpr()->IgnoreParens();
        }
        if (isa<MaterializeTemporaryExpr>(original))
        {
          Walk(p_lane, original, p_depth + 1);
          if (p_lane.id_ && !var->hasGlobalStorage())
          {
            p_lane.private_.insert({var});
          }
          p_lane.aliases_[var] = {var}; // The reference is the only name of its temporary.
          continue;
        }
        const auto *target = Variable(init);
        if (target && p_lane.id_ && target->getTLSKind() != VarDecl::TLS_None &&
            !target->getType()->isReferenceType())
        {
          p_lane.private_.insert({var});
          continue;
        }
        // A reference to a worker's own variable stays private to that worker.
        const auto key =
            target && p_lane.IsPrivate(target) ? p_lane.Actual(target) : Resolve(p_lane, init);
        if (key == Object{})
        {
          return Gap("unresolved alias");
        }
        p_lane.aliases_[var] = key;
      }
      else if (var->getType()->isPointerType() && isa_and_nonnull<CXXMemberCallExpr>(init) &&
               Pointee(p_lane, init) != Object{})
      {
        p_lane.pointers_[var] = Pointee(p_lane, init);
      }
      else if (var->getType()->isPointerType() && isa_and_nonnull<UnaryOperator>(init) &&
               cast<UnaryOperator>(init)->getOpcode() == UO_AddrOf)
      {
        const auto key = Resolve(p_lane, cast<UnaryOperator>(init)->getSubExpr());
        if (key == Object{})
        {
          return Gap("unresolved pointee");
        }
        p_lane.pointers_[var] = key;
      }
      else if (type == "mutex")
      {
        if (p_lane.id_ && !var->hasGlobalStorage())
        {
          p_lane.local_mutexes_.insert(var);
        }
      }
      else if (type == "atomic" && ctor)
      {
        for (const auto *arg : ctor->arguments())
        {
          Walk(p_lane, arg, p_depth + 1);
        }
      }
      else if (const auto *lambda = dyn_cast_or_null<LambdaExpr>(init))
      {
        for (const auto *capture : lambda->capture_inits())
        {
          Walk(p_lane, capture, p_depth + 1);
        }
      }
      else
      {
        if (p_lane.id_ && !var->hasGlobalStorage())
        {
          p_lane.private_.insert({var});
        }
        Walk(p_lane, var->getInit(), p_depth + 1);
      }
    }
  }
  for (auto handle = handles.rbegin(); handle != handles.rend(); ++handle)
  {
    if (!p_lane.threads_.contains(*handle))
    {
      continue;
    }
    if (StandardType((*handle)->getType()) != "jthread")
    {
      return Gap("unjoined thread");
    }
    auto &worker = trace_.workers_[p_lane.threads_.at(*handle)];
    worker.join_ = ++step_;
    worker.join_at_ = At(p_body.getRBracLoc());
    p_lane.threads_.erase(*handle);
  }
  for (auto id : guards)
  {
    if (!p_lane.locks_.erase(id))
    {
      return Gap("unbalanced guard");
    }
  }
}
// Only fold literal bounds and flags. A constexpr call can produce a
// different value at runtime, even in an apparently constant expression.
auto LiteralValue(ExprPtr p_expr, const ASTContext &p_context)
{
  return isa_and_nonnull<IntegerLiteral, CXXBoolLiteralExpr>(Unwrap(p_expr)) &&
                 !p_expr->isValueDependent()
             ? p_expr->getIntegerConstantExpr(p_context)
             : std::nullopt;
}
// Conditional arithmetic can touch scalar data, but must leave the trace's
// control flow, locks and aliases unchanged regardless of which arm runs.
bool ScalarArm(const Stmt *p_stmt, int p_depth)
{
  if (!p_stmt)
  {
    return true;
  }
  if (p_depth > 32 || !isa<CompoundStmt, NullStmt, BinaryOperator, UnaryOperator, ParenExpr,
                           ImplicitCastExpr, DeclRefExpr, IntegerLiteral>(p_stmt))
  {
    return false;
  }
  if (const auto *expr = dyn_cast<Expr>(p_stmt); expr && !expr->getType()->isIntegerType())
  {
    return false;
  }
  for (const auto *child : p_stmt->children())
  {
    if (!ScalarArm(child, p_depth + 1))
    {
      return false;
    }
  }
  return true;
}
void Builder::Branch(Lane &p_lane, const IfStmt &p_branch, int p_depth)
{
  const auto *condition = p_branch.getCond();
  if (!condition || p_branch.getInit() || p_branch.getConditionVariable() ||
      condition->isValueDependent() || condition->HasSideEffects(*context_))
  {
    return Gap("thread control flow");
  }
  auto value = LiteralValue(condition, *context_);
  if (const auto *test = dyn_cast<BinaryOperator>(Unwrap(condition));
      test && test->isComparisonOp() && isa<DeclRefExpr, IntegerLiteral>(Unwrap(test->getLHS())) &&
      isa<DeclRefExpr, IntegerLiteral>(Unwrap(test->getRHS())))
  {
    // The comparison reads its operands even when the outcome is unknown.
    Walk(p_lane, condition, p_depth + 1);
    value = condition->getIntegerConstantExpr(*context_);
    if (!value)
    {
      if (!ScalarArm(p_branch.getThen(), 0) || !ScalarArm(p_branch.getElse(), 0))
      {
        return Gap("thread control flow");
      }
      const auto first = trace_.accesses_.size();
      Walk(p_lane, p_branch.getThen(), p_depth + 1);
      Walk(p_lane, p_branch.getElse(), p_depth + 1);
      for (auto i = first; i < trace_.accesses_.size(); ++i)
      {
        trace_.accesses_[i].conditional_ = true;
      }
      return;
    }
  }
  if (!value)
  {
    const auto *var = Variable(condition);
    if (!var || !var->hasLocalStorage() || !var->getType()->isBooleanType() ||
        var->getType().isVolatileQualified() || !var->hasInit() ||
        p_lane.Actual(var) != Object{var} || p_lane.IsPrivate(var))
    {
      return Gap("thread control flow");
    }
    const int id = Id({var});
    if (writes_.contains(id))
    {
      return Gap("thread control flow");
    }
    trace_.flags_.insert(id);
    value = LiteralValue(var->getInit(), *context_);
    if (!value)
    {
      return Gap("thread control flow");
    }
    Walk(p_lane, condition, p_depth + 1);
  }
  const auto *chosen = value->isZero() ? p_branch.getElse() : p_branch.getThen();
  if (isa_and_nonnull<ReturnStmt>(chosen))
  {
    return Gap("thread control flow");
  }
  Walk(p_lane, chosen, p_depth + 1);
}
constexpr int kIterations = 64;
// The induction variable may be read, but its address must never escape
// or its value change outside the increment.
bool SimpleLoopBody(const Stmt *p_stmt, const VarDecl *p_counter, int p_depth)
{
  if (!p_stmt)
  {
    return true;
  }
  if (p_depth >= 128 || isa<ReturnStmt, LambdaExpr>(p_stmt))
  {
    return false;
  }
  if (const auto *ref = dyn_cast<DeclRefExpr>(p_stmt))
  {
    return ref->getDecl() != p_counter;
  }
  if (const auto *cast = dyn_cast<ImplicitCastExpr>(p_stmt);
      p_counter && cast && cast->getCastKind() == CK_LValueToRValue &&
      Variable(cast->getSubExpr()) == p_counter)
  {
    return true;
  }
  for (const auto *child : p_stmt->children())
  {
    if (!SimpleLoopBody(child, p_counter, p_depth + 1))
    {
      return false;
    }
  }
  return true;
}
void Builder::Loop(Lane &p_lane, const ForStmt &p_loop, int p_depth)
{
  const auto *init = dyn_cast_or_null<DeclStmt>(p_loop.getInit());
  const auto *var =
      init && init->isSingleDecl() ? dyn_cast<VarDecl>(init->getSingleDecl()) : nullptr;
  const auto *test = dyn_cast_or_null<BinaryOperator>(Unwrap(p_loop.getCond()));
  const auto *step = dyn_cast_or_null<UnaryOperator>(Unwrap(p_loop.getInc()));
  if (!var || !var->hasLocalStorage() || !var->hasInit() || var->getType().isVolatileQualified() ||
      (!var->getType()->isSpecificBuiltinType(BuiltinType::Int) &&
       !context_->hasSameUnqualifiedType(var->getType(), context_->getSizeType())) ||
      !test || test->getOpcode() != BO_LT || Variable(test->getLHS()) != var ||
      !context_->hasSameUnqualifiedType(test->getLHS()->getType(), var->getType()) || !step ||
      !step->isIncrementOp() || Variable(step->getSubExpr()) != var ||
      !SimpleLoopBody(p_loop.getBody(), var, 0))
  {
    return Gap("thread control flow");
  }
  const auto first = LiteralValue(var->getInit(), *context_);
  const auto *rhs = test->getRHS();
  std::optional<uint64_t> limit;
  if (const auto bound = LiteralValue(rhs, *context_); bound && !bound->isNegative())
  {
    limit = bound->getZExtValue();
  }
  else if (const auto *call = dyn_cast<CXXMemberCallExpr>(Unwrap(rhs));
           call && StandardMethod(call->getMethodDecl()) &&
           call->getMethodDecl()->getIdentifier() && call->getMethodDecl()->getName() == "size" &&
           !call->getNumArgs())
  {
    const auto key = Named(p_lane, Variable(call->getImplicitObjectArgument()));
    if (const auto seq = sequences_.find(key.base_); seq != sequences_.end())
    {
      limit = seq->second.size_;
    }
  }
  if (!first || !limit || first->isNegative() || first->getActiveBits() > 31 ||
      *limit > INT32_MAX || *limit > first->getZExtValue() + kIterations)
  {
    return Gap("thread control flow");
  }
  p_lane.private_.insert({var});
  for (auto i = first->getZExtValue(); i < *limit && trace_.gap_.empty(); ++i)
  {
    counters_[var] = static_cast<int>(i);
    Walk(p_lane, p_loop.getBody(), p_depth + 1);
  }
  counters_.erase(var);
  p_lane.private_.erase({var});
}
void Builder::Range(Lane &p_lane, const CXXForRangeStmt &p_loop, int p_depth)
{
  auto key = Named(p_lane, Variable(p_loop.getRangeInit()));
  const auto seq = sequences_.find(key.base_);
  const auto *item = p_loop.getLoopVariable();
  if (p_loop.getInit() || !item || HasLaunch(p_loop.getBody()) || seq == sequences_.end() ||
      seq->second.size_ > kIterations ||
      !context_->hasSameUnqualifiedType(item->getType().getNonReferenceType(),
                                        seq->second.element_) ||
      !SimpleLoopBody(p_loop.getBody(), nullptr, 0))
  {
    return Gap("thread control flow");
  }
  for (uint64_t i = 0; i < seq->second.size_ && trace_.gap_.empty(); ++i)
  {
    key.index_ = i;
    if (item->getType()->isReferenceType())
    {
      p_lane.aliases_[item] = key;
    }
    else
    {
      Record(p_lane, key, item->getLocation(), false);
      p_lane.private_.insert({item});
    }
    Walk(p_lane, p_loop.getBody(), p_depth + 1);
  }
  p_lane.aliases_.erase(item);
  p_lane.private_.erase({item});
}
void Builder::Walk(Lane &p_lane, const Stmt *p_stmt, int p_depth)
{
  if (!p_stmt || !trace_.gap_.empty())
  {
    return;
  }
  if (++step_ > kMaxSteps || p_depth > 128)
  {
    return Gap("thread trace limit");
  }
  if (const auto *branch = dyn_cast<IfStmt>(p_stmt))
  {
    return Branch(p_lane, *branch, p_depth);
  }
  if (const auto *range = dyn_cast<CXXForRangeStmt>(p_stmt))
  {
    return Range(p_lane, *range, p_depth);
  }
  if (const auto *loop = dyn_cast<ForStmt>(p_stmt))
  {
    return Loop(p_lane, *loop, p_depth);
  }
  if (const auto *block = dyn_cast<CompoundStmt>(p_stmt))
  {
    return Block(p_lane, *block, p_depth);
  }
  if (const auto *ret = dyn_cast<ReturnStmt>(p_stmt))
  {
    return Walk(p_lane, ret->getRetValue(), p_depth + 1);
  }
  const auto *expr = dyn_cast<Expr>(p_stmt);
  if (!expr)
  {
    if (!isa<NullStmt>(p_stmt))
    {
      Gap("thread control flow");
    }
    return;
  }
  // Binding or discarding an lvalue need not read the stored value.
  expr = expr->IgnoreParens();
  if (const auto *cast = dyn_cast<CastExpr>(expr))
  {
    const auto *source = cast->getSubExpr()->IgnoreParens();
    if (cast->getCastKind() == CK_LValueToRValue)
    {
      while (const auto *same = dyn_cast<CastExpr>(source))
      {
        if (same->getCastKind() != CK_NoOp)
        {
          return Gap("unresolved memory access");
        }
        source = same->getSubExpr()->IgnoreParens();
      }
      const auto *unary = dyn_cast<UnaryOperator>(source);
      const auto *binary = dyn_cast<BinaryOperator>(source);
      // The write inside an assignment or increment already covers this read.
      if (!(unary && unary->isIncrementDecrementOp()) && !(binary && binary->isAssignmentOp()))
      {
        return AccessAt(p_lane, source, false);
      }
    }
    return Walk(p_lane, source, p_depth + 1);
  }
  if (const auto *material = dyn_cast<MaterializeTemporaryExpr>(expr))
  {
    return Walk(p_lane, material->getSubExpr(), p_depth + 1);
  }
  if (const auto *cleanup = dyn_cast<ExprWithCleanups>(expr))
  {
    return Walk(p_lane, cleanup->getSubExpr(), p_depth + 1);
  }
  if (const auto *element = dyn_cast<ArraySubscriptExpr>(expr))
  {
    Walk(p_lane, element->getBase(), p_depth + 1);
    return Walk(p_lane, element->getIdx(), p_depth + 1);
  }
  if (const auto *member = dyn_cast<MemberExpr>(expr))
  {
    return Walk(p_lane, member->getBase(), p_depth + 1);
  }
  if (isa<DeclRefExpr, CXXThisExpr>(expr))
  {
    return;
  }
  if (const auto *binary = dyn_cast<BinaryOperator>(expr))
  {
    if (binary->isLogicalOp())
    {
      return Gap("thread control flow");
    }
    const bool sequenced = context_->getLangOpts().CPlusPlus17;
    if (binary->getOpcode() == BO_Comma || (sequenced && binary->isShiftOp()))
    {
      Walk(p_lane, binary->getLHS(), p_depth + 1);
      return Walk(p_lane, binary->getRHS(), p_depth + 1);
    }
    const int begin = map_steps_;
    Walk(p_lane, binary->getRHS(), p_depth + 1);
    const int middle = map_steps_;
    if (binary->isAssignmentOp())
    {
      AccessAt(p_lane, binary->getLHS(), true);
      if (sequenced)
      {
        return;
      }
    }
    else
    {
      Walk(p_lane, binary->getLHS(), p_depth + 1);
    }
    return CheckOrder(begin, middle);
  }
  if (const auto *unary = dyn_cast<UnaryOperator>(expr))
  {
    if (unary->isIncrementDecrementOp())
    {
      return AccessAt(p_lane, unary->getSubExpr(), true);
    }
    if (unary->getOpcode() == UO_Deref)
    {
      return Walk(p_lane, unary->getSubExpr(), p_depth + 1);
    }
    if (unary->getOpcode() == UO_AddrOf)
    {
      return Gap("indirect thread access");
    }
    return Walk(p_lane, unary->getSubExpr(), p_depth + 1);
  }
  if (const auto *method = dyn_cast<CXXMemberCallExpr>(expr))
  {
    return Method(p_lane, *method, p_depth);
  }
  if (const auto *op = dyn_cast<CXXOperatorCallExpr>(expr);
      op && op->getNumArgs() && StandardType(Unwrap(op->getArg(0))->getType()) == "atomic")
  {
    atomic_ = true;
    for (unsigned i = 0; i < op->getNumArgs(); ++i)
    {
      Walk(p_lane, op->getArg(i), p_depth + 1);
    }
    return;
  }
  if (const auto *call = dyn_cast<CallExpr>(expr))
  {
    return Helper(p_lane, *call, p_depth);
  }
  if (const auto *init = dyn_cast<CXXDefaultInitExpr>(expr))
  {
    const bool outer = std::exchange(p_lane.constructing_, true);
    const auto call =
        std::exchange(p_lane.call_, p_lane.call_.isValid() ? p_lane.call_ : init->getExprLoc());
    Walk(p_lane, init->getExpr(), p_depth + 1);
    p_lane.constructing_ = outer;
    p_lane.call_ = call;
    return;
  }
  if (isa<IntegerLiteral, CXXBoolLiteralExpr, FloatingLiteral, CharacterLiteral,
          CXXNullPtrLiteralExpr, ImplicitValueInitExpr, StringLiteral>(expr))
  {
    return;
  }
  if (const auto *list = dyn_cast<InitListExpr>(expr))
  {
    if (list->hasArrayFiller())
    {
      Walk(p_lane, list->getArrayFiller(), p_depth + 1);
    }
    for (const auto *child : expr->children())
    {
      Walk(p_lane, child, p_depth + 1);
    }
    return;
  }
  if (const auto *ctor = dyn_cast<CXXConstructExpr>(expr))
  {
    return Construct(p_lane, *ctor, p_depth);
  }
  Gap("unsupported thread effect");
}
bool CanSummarize(const FunctionDecl &p_fn)
{
  if ((!p_fn.hasExternalFormalLinkage() && p_fn.getFormalLinkage() != Linkage::Module) ||
      isa<CXXMethodDecl>(p_fn) || p_fn.isVariadic() || p_fn.isInStdNamespace() ||
      p_fn.getNumParams() > 32)
  {
    return false;
  }
  for (const auto *param : p_fn.parameters())
  {
    const auto type = param->getType();
    const auto value = type->isPointerType() ? type->getPointeeType() : type.getNonReferenceType();
    if ((!value->isScalarType() || value->isPointerType()) &&
        !(type->isReferenceType() && StandardType(value) == "mutex"))
    {
      return false;
    }
  }
  return true;
}
void Builder::Defer(const Lane &p_lane, const FunctionDecl &p_fn)
{
  if (!CanSummarize(p_fn))
  {
    return Gap("unsupported thread effect");
  }
  if (trace_.calls_.size() >= kMaxAccesses)
  {
    return Gap("thread call limit");
  }
  ThreadCall call{(*symbol_)(p_fn), At(p_lane.call_), p_lane.id_, ++step_, p_lane.locks_, {}};
  for (const auto *param : p_fn.parameters())
  {
    if (const auto it = p_lane.pointers_.find(param); it != p_lane.pointers_.end())
    {
      call.arguments_.push_back(Describe(it->second));
    }
    else if (const auto it = p_lane.aliases_.find(param); it != p_lane.aliases_.end())
    {
      auto arg = Describe(it->second);
      if (StandardType(param->getType()) == "mutex")
      {
        arg.object_ = Mutex(p_lane, it->second);
      }
      call.arguments_.push_back(std::move(arg));
    }
    else
    {
      call.arguments_.emplace_back();
    }
  }
  trace_.calls_.push_back(std::move(call));
}
void Builder::Summarize(const FunctionDecl &p_function)
{
  if (!CanSummarize(p_function))
  {
    return Gap("unsupported thread effect");
  }
  Lane frame;
  frame.id_ = 1;
  for (unsigned i = 0; i < p_function.getNumParams(); ++i)
  {
    const auto *param = p_function.getParamDecl(i);
    const auto type = param->getType();
    if (!type->isReferenceType())
    {
      frame.private_.insert({param});
    }
    if (type->isPointerType())
    {
      // The pointer copy is private. References bound to *param still alias the caller.
      const Object target{.base_ = param, .copy_ = true};
      frame.pointers_[param] = target;
      trace_.parameters_.emplace(Id(target), i);
    }
    else if (type->isReferenceType())
    {
      trace_.parameters_.emplace(Id({param}), i);
    }
  }
  Walk(frame, p_function.getBody(), 0);
  if (!frame.locks_.empty() || atomic_)
  {
    Gap("unsupported helper synchronization");
  }
}
ThreadTrace Builder::Run(const FunctionDecl &p_function, bool p_root)
{
  if (!p_root || !HasLaunch(p_function.getBody()))
  {
    Summarize(p_function);
    return std::move(trace_);
  }
  trace_.candidate_ = true;
  Lane parent;
  Walk(parent, p_function.getBody(), 0);
  if (!parent.locks_.empty())
  {
    Gap("unbalanced parent lock");
  }
  if (trace_.workers_.size() == 1)
  {
    Gap("unresolved launch");
  }
  if (atomic_ && (!trace_.accesses_.empty() || !trace_.calls_.empty()))
  {
    Gap("mixed atomic synchronization");
  }
  return std::move(trace_);
}
} // namespace
ThreadTrace LowerThreads(const clang::ASTContext &p_context, const clang::FunctionDecl &p_function,
                         const ThreadSymbol &p_symbol, bool p_root, bool p_evidence)
{
  return Builder(p_context, p_symbol, p_evidence).Run(p_function, p_root);
}
} // namespace cppcatch
