#include "thread_lowering.hpp"
#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/ExprCXX.h>
#include <clang/Basic/SourceManager.h>
#include <utility>

namespace cppcatch
{
namespace
{
using namespace clang;
using ExprPtr = const Expr *;
using Object = std::pair<const VarDecl *, const FieldDecl *>;
constexpr size_t kMaxAccesses = 1024;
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
  std::map<const VarDecl *, const VarDecl *> aliases_;
  std::set<const VarDecl *> private_;
  std::map<const VarDecl *, Object> pointers_;
  std::set<const VarDecl *> local_mutexes_;
  const VarDecl *Actual(const VarDecl *p_var) const
  {
    return aliases_.contains(p_var) ? aliases_.at(p_var) : p_var;
  }
  std::map<const VarDecl *, int> threads_;
};
class Builder final
{
public:
  explicit Builder(const ASTContext &p_context) : context_(&p_context)
  {
  }
  ThreadTrace Run(const FunctionDecl &p_function);

private:
  const ASTContext *context_;
  ThreadTrace trace_;
  std::map<Object, int> objects_;
  std::map<const Type *, int> types_;
  int step_{};
  bool atomic_{};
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
    return loc.isValid() ? Location{loc.getFilename(), loc.getLine(), loc.getColumn()} : Location{};
  }
  Object Resolve(const Lane &p_lane, ExprPtr p_expr) const;
  int Id(Object p_object)
  {
    return objects_.try_emplace(p_object, static_cast<int>(objects_.size() + 1)).first->second;
  }
  int Mutex(const Lane &p_lane, Object p_key)
  {
    if (p_key.first && p_key.first->getType()->isReferenceType())
    {
      Gap("unresolved lock identity");
    }
    const int base = Id(p_key);
    // Two invocations of the same worker each construct their own locals.
    return p_lane.local_mutexes_.contains(p_key.first) ? -(base * 65 + p_lane.id_) : base;
  }
  void AccessAt(Lane &p_lane, ExprPtr p_expr, bool p_write);
  void Walk(Lane &p_lane, const Stmt *p_stmt, int p_depth);
  void Block(Lane &p_lane, const CompoundStmt &p_body, int p_depth);
  void Launch(Lane &p_parent, const VarDecl &p_handle, const CXXConstructExpr &p_ctor);
  void Method(Lane &p_lane, const CXXMemberCallExpr &p_call);
};
Object Builder::Resolve(const Lane &p_lane, ExprPtr p_expr) const
{
  if (const auto *deref = dyn_cast_or_null<UnaryOperator>(Unwrap(p_expr));
      deref && deref->getOpcode() == UO_Deref)
  {
    const auto *var = p_lane.Actual(Variable(deref->getSubExpr()));
    if (p_lane.pointers_.contains(var))
    {
      return p_lane.pointers_.at(var);
    }
    return {};
  }
  if (const auto *name = dyn_cast_or_null<DeclRefExpr>(Unwrap(p_expr)))
  {
    const auto *binding = dyn_cast<BindingDecl>(name->getDecl());
    if (binding && isa_and_nonnull<MemberExpr>(binding->getBinding()))
    {
      p_expr = binding->getBinding();
    }
  }
  const auto *field = dyn_cast_or_null<MemberExpr>(Unwrap(p_expr));
  const auto *member = field ? dyn_cast<FieldDecl>(field->getMemberDecl()) : nullptr;
  if (field && (!member || member->isBitField() || member->getParent()->isUnion() ||
                member->getType()->isReferenceType()))
  {
    return {};
  }
  if (field && isa<CXXThisExpr>(Unwrap(field->getBase())))
  {
    return {nullptr, member};
  }
  if (field && field->isArrow())
  {
    return {};
  }
  const auto *base = Variable(field ? field->getBase() : p_expr);
  if (!base)
  {
    return {};
  }
  const auto *original = base;
  base = p_lane.Actual(base);
  if ((base->getTLSKind() != VarDecl::TLS_None && original == base && p_lane.id_) ||
      p_lane.private_.contains(base))
  {
    return {};
  }
  return {base, member};
}
void Builder::AccessAt(Lane &p_lane, ExprPtr p_expr, bool p_write)
{
  if (trace_.accesses_.size() >= kMaxAccesses)
  {
    return Gap("access limit");
  }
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
  const auto *decl = object.second ? static_cast<const ValueDecl *>(object.second) : object.first;
  if (!decl)
  {
    const auto *name = dyn_cast<DeclRefExpr>(Unwrap(p_expr));
    const auto *var = Variable(p_expr);
    if ((name && isa<EnumConstantDecl>(name->getDecl())) ||
        (var &&
         (var->getTLSKind() != VarDecl::TLS_None || p_lane.private_.contains(p_lane.Actual(var)))))
    {
      return;
    }
    return Gap("unresolved memory access");
  }
  Access access{At(p_expr->getExprLoc()),
                decl->getNameAsString(),
                Id(object),
                p_lane.id_,
                ++step_,
                p_write,
                p_lane.locks_};
  const auto *base = object.first;
  access.reference_ = !base || (isa<ParmVarDecl>(base) && base->getType()->isReferenceType());
  if (access.reference_ || !base || base->hasGlobalStorage())
  {
    const auto *type = decl->getType().getNonReferenceType().getCanonicalType().getTypePtr();
    access.external_type_ =
        types_.try_emplace(type, static_cast<int>(types_.size() + 1)).first->second;
    access.field_ = object.second ? Id({nullptr, object.second}) : 0;
  }
  trace_.accesses_.push_back(std::move(access));
}
void Builder::Launch(Lane &p_parent, const VarDecl &p_handle, const CXXConstructExpr &p_ctor)
{
  if (p_parent.id_ || !p_ctor.getNumArgs() || trace_.workers_.size() >= 65)
  {
    return Gap("unsupported thread launch");
  }
  Lane child;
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
      if (!capture.capturesVariable() || !Variable(expr))
      {
        return Gap("unresolved capture");
      }
      const auto *var = dyn_cast<VarDecl>(capture.getCapturedVar());
      if (!var)
      {
        return Gap("unsupported capture");
      }
      const auto *source = p_parent.Actual(Variable(expr));
      if (p_parent.pointers_.contains(source))
      {
        const auto *key = capture.getCaptureKind() == LCK_ByRef ? source : var->getCanonicalDecl();
        child.pointers_[key] = p_parent.pointers_.at(source);
      }
      if (capture.getCaptureKind() == LCK_ByRef)
      {
        child.aliases_[var->getCanonicalDecl()] = p_parent.Actual(Variable(expr));
      }
      else
      {
        AccessAt(p_parent, expr, false);
        child.private_.insert(var->getCanonicalDecl());
      }
    }
  }
  else if (const auto *ref = dyn_cast<DeclRefExpr>(callable))
  {
    fn = dyn_cast<FunctionDecl>(ref->getDecl());
  }
  if (!fn || !fn->getDefinition() || !fn->getBody() ||
      fn->getNumParams() + 1 != p_ctor.getNumArgs())
  {
    return Gap("unresolved worker");
  }
  fn = fn->getDefinition();
  for (unsigned i = 0; i < fn->getNumParams(); ++i)
  {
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
        const auto *address = dyn_cast<UnaryOperator>(arg);
        const auto *var = p_parent.Actual(Variable(arg));
        if (address && address->getOpcode() == UO_AddrOf)
        {
          child.pointers_[param] = Resolve(p_parent, address->getSubExpr());
        }
        else if (p_parent.pointers_.contains(var))
        {
          child.pointers_[param] = p_parent.pointers_.at(var);
          Walk(p_parent, p_ctor.getArg(i + 1), 0);
        }
        else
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
      child.private_.insert(param);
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
  Walk(child, fn->getBody(), 0);
  if (!child.locks_.empty())
  {
    Gap("unbalanced worker lock");
  }
}
void Builder::Method(Lane &p_lane, const CXXMemberCallExpr &p_call)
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
    trace_.workers_[p_lane.threads_.at(handle)].join_ = ++step_;
    p_lane.threads_.erase(handle);
    return;
  }
  if (type == "atomic")
  {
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
    if (isa<ReturnStmt>(stmt) && (stmt != p_body.body_back() || p_depth > 0))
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
      else if (var->getType().isDestructedType() != QualType::DK_none)
      {
        return Gap("unmodeled thread destructor");
      }
      else if (var->getType()->isReferenceType())
      {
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
            p_lane.private_.insert(var);
          }
          continue;
        }
        if (!Variable(init))
        {
          return Gap("unresolved alias");
        }
        const auto *target = Variable(init);
        if (p_lane.id_ && target->getTLSKind() != VarDecl::TLS_None)
        {
          p_lane.private_.insert(var);
          continue;
        }
        p_lane.aliases_[var] = p_lane.Actual(target);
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
          p_lane.private_.insert(var);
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
    trace_.workers_[p_lane.threads_.at(*handle)].join_ = ++step_;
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
      const auto *unary = dyn_cast<UnaryOperator>(source);
      if (isa<DeclRefExpr, MemberExpr>(source) || (unary && unary->getOpcode() == UO_Deref))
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
  if (isa<DeclRefExpr, MemberExpr>(expr))
  {
    return;
  }
  if (const auto *binary = dyn_cast<BinaryOperator>(expr))
  {
    if (binary->isLogicalOp())
    {
      return Gap("thread control flow");
    }
    Walk(p_lane, binary->getRHS(), p_depth + 1);
    if (binary->isAssignmentOp())
    {
      return AccessAt(p_lane, binary->getLHS(), true);
    }
    return Walk(p_lane, binary->getLHS(), p_depth + 1);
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
    return Method(p_lane, *method);
  }
  if (const auto *op = dyn_cast<CXXOperatorCallExpr>(expr);
      op && op->getNumArgs() && StandardType(Unwrap(op->getArg(0))->getType()) == "atomic")
  {
    atomic_ = true;
    for (unsigned i = 1; i < op->getNumArgs(); ++i)
    {
      Walk(p_lane, op->getArg(i), p_depth + 1);
    }
    return;
  }
  if (isa<IntegerLiteral, CXXBoolLiteralExpr, FloatingLiteral, CharacterLiteral,
          CXXNullPtrLiteralExpr, ImplicitValueInitExpr, StringLiteral>(expr))
  {
    return;
  }
  if (isa<InitListExpr>(expr))
  {
    for (const auto *child : expr->children())
    {
      Walk(p_lane, child, p_depth + 1);
    }
    return;
  }
  if (const auto *ctor = dyn_cast<CXXConstructExpr>(expr);
      ctor && ctor->getConstructor()->isTrivial() && !ctor->getNumArgs())
  {
    return;
  }
  Gap("unsupported thread effect");
}
ThreadTrace Builder::Run(const FunctionDecl &p_function)
{
  if (!HasLaunch(p_function.getBody()))
  {
    return {};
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
  if (atomic_ && !trace_.accesses_.empty())
  {
    Gap("mixed atomic synchronization");
  }
  return std::move(trace_);
}
} // namespace
ThreadTrace LowerThreads(const clang::ASTContext &p_context, const clang::FunctionDecl &p_function)
{
  return Builder(p_context).Run(p_function);
}
} // namespace cppcatch
