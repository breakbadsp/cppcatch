#pragma once
#include "races.hpp"

namespace clang
{
class ASTContext;
class FunctionDecl;
} // namespace clang
namespace cppcatch
{
ThreadTrace LowerThreads(const clang::ASTContext &p_context, const clang::FunctionDecl &p_function);
}
