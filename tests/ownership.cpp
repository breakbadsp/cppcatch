#include "ir.hpp"
#include <array>
#include <cstdio>
#include <format>
#include <utility>

namespace
{
using namespace cppcatch;
constexpr unsigned kSequences = 6 * 6 * 6 * 6 * 6;
bool Check(unsigned p_path, bool p_lock)
{
  Program program;
  auto &fn = program[1];
  fn.slots_ = p_lock ? 6 : 4;
  auto emit = [&](Op p_op, Slot p_to, Slot p_from) -> Instruction &
  {
    auto &op = fn.code_.emplace_back();
    op.op_ = p_op;
    op.out_ = p_to;
    op.a_ = p_from;
    return op;
  };
  auto &initial = emit(Op::Allocate, 1, 0);
  initial.kind_ = Kind::Shared;
  initial.family_ = Family::Managed;
  emit(Op::Borrow, 4, 1);
  if (p_lock)
  {
    emit(Op::Copy, 5, 1).kind_ = Kind::Weak;
  }
  std::array<bool, 4> holds{false, true, false, false};
  for (int i = 0; i < 5; ++i)
  {
    const auto digit = p_path % 6;
    p_path /= 6;
    const Slot dest = 1 + digit % 2;
    const Slot src = 3 - dest;
    switch (digit / 2)
    {
    case 0:
      emit(Op::Reset, dest, 0).kind_ = Kind::Shared;
      holds[dest] = false;
      break;
    case 1:
      emit(Op::Copy, dest, src).kind_ = Kind::Shared;
      holds[dest] = holds[src];
      break;
    case 2:
      emit(Op::Move, dest, src).kind_ = Kind::Shared;
      holds[dest] = std::exchange(holds[src], false);
      break;
    }
  }
  if (p_lock)
  {
    // Drop both original slots. Only a successful promotion can keep the borrow live.
    emit(Op::LockWeak, 6, 5).kind_ = Kind::Shared;
    emit(Op::Drop, 0, 2);
    emit(Op::Drop, 0, 1);
  }
  emit(Op::Use, 0, 4);
  if (p_lock)
  {
    emit(Op::Drop, 0, 6);
  }
  emit(Op::Drop, 0, 2);
  emit(Op::Drop, 0, 1);
  emit(Op::Return, 0, 0);
  const auto report = Analyze(program, 1);
  const bool live = holds[1] || holds[2];
  return report.gaps_.empty() &&
         (live ? report.findings_.empty()
               : report.findings_.size() == 1 && report.findings_.front().rule_ == 1);
}
} // namespace
int main()
{
  for (unsigned path = 0; path < kSequences; ++path)
  {
    if (!Check(path, false) || !Check(path, true))
    {
      std::fputs(
          std::format("ownership disagreement in sequence {} (base six, least significant first)\n",
                      path)
              .c_str(),
          stderr);
      return 1;
    }
  }
}
