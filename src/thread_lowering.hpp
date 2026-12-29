#pragma once
#include "races.hpp"
#include <functional>

namespace clang
{
class ASTContext;
class FunctionDecl;
class NamedDecl;
} // namespace clang
namespace cppcatch
{
using ThreadSymbol = std::function<int(const clang::NamedDecl &)>;
ThreadTrace LowerThreads(const clang::ASTContext &p_context, const clang::FunctionDecl &p_function,
                         const ThreadSymbol &p_symbol, bool p_root, bool p_evidence);
} // namespace cppcatch
