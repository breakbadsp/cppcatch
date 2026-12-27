#include "ir.hpp"
#include <algorithm>
#include <cstdint>
#include <deque>
#include <format>
#include <optional>
#include <utility>

namespace cppcatch
{
namespace
{
constexpr int kSteps = 30000;
constexpr int kStates = 128;
constexpr int kVisits = 128;
constexpr int kDepth = 4;
enum class PathAction
{
  Stop = 0,
  Continue
};
struct Value
{
  int target_{};
  int group_{};
  std::optional<std::int64_t> integer_{};
  std::int64_t offset_{};
  bool failed_{};
  bool owns_{};
  bool shared_{};
  int predicate_{};
  bool inverted_{};
  Family deleter_{};
  Slot member_{};
  int case_source_{};
  bool unknown_element_{};
  bool unknown_length_{};
};
struct Storage
{
  Family family_{};
  bool freed_{}, ended_{}, external_{}, unknown_{}, transferred_{};
  std::vector<Note> history_;
  std::map<std::pair<std::int64_t, int>, int> fields_{};
  int length_{-1};
  bool heap_destructor_{};
  int binding_{};
  std::optional<std::int64_t> bytes_{};
};
struct Frame
{
  int function_{};
  int pc_{};
  int destination_{};
  int base_{};
  std::vector<int> slots_;
  std::map<int, int> visits_;
  std::vector<int> stack_blocks_{};
};
struct State
{
  std::vector<Frame> frames_;
  std::vector<Value> slots_{{}};
  std::vector<Storage> memory_{{}};
  std::map<int, bool> conditions_;
  std::map<int, int> globals_;
  std::set<int> exposed_;
  std::set<int> unresolved_pointers_;
  std::map<std::pair<int, int>, int> cases_;
  std::vector<Note> guards_;
  int next_group_{1};
  int next_predicate_{1};
  bool stop_{};
  bool unnamed_enum_{};
  bool uncertain_bounds_{};
};
// An unresolved pointer reference can designate any exposed pointer slot or
// another unresolved reference. A write invalidates those alternatives in both
// directions, but leaves independent copies of the pointer value intact.
void InvalidateAliases(State &p_state, int p_written)
{
  const auto &unresolved = p_state.unresolved_pointers_;
  if (unresolved.empty())
  {
    return;
  }
  const auto forget = [&](int p_slot)
  {
    if (p_slot != p_written && !p_state.slots_[p_slot].owns_)
    {
      p_state.slots_[p_slot] = Value{.predicate_ = p_state.next_predicate_++};
    }
  };
  if (unresolved.contains(p_written))
  {
    std::ranges::for_each(p_state.exposed_, forget);
  }
  else if (!p_state.exposed_.contains(p_written))
  {
    return;
  }
  std::ranges::for_each(unresolved, forget);
}
Slot Binding(const Storage &p_block, const Value &p_address)
{
  if (p_address.member_)
  {
    return p_address.member_;
  }
  if (const auto it = p_block.fields_.find({p_address.offset_, 0}); it != p_block.fields_.end())
  {
    return it->second;
  }
  return p_address.offset_ ? 0 : p_block.binding_;
}
bool Owner(Kind p_kind)
{
  return p_kind == Kind::Shared || p_kind == Kind::Unique;
}
Value Borrow(Value p_value)
{
  p_value.owns_ = false;
  return p_value;
}
void Remember(Storage &p_storage, const Location &p_location, const std::string &p_text)
{
  if (p_storage.history_.size() >= 10)
  {
    p_storage.history_.erase(p_storage.history_.begin() + 1);
  }
  p_storage.history_.push_back({p_location, p_text});
}
class Engine final
{
public:
  Engine(const Program &p_program, bool p_trace) : program_(&p_program), trace_(p_trace)
  {
  }
  Report Run(int p_entry);

private:
  const Program *program_;
  bool trace_;
  std::deque<State> queue_;
  Report report_;
  int paths_{};
  int cleanup_depth_{};
  void EndFields(State &p_state, int p_id, const Location &p_at);
  void Gap(const std::string &p_reason)
  {
    report_.gaps_.insert(p_reason);
  }
  void Queue(State p_state);
  void Enter(State &p_state, int p_id, int p_destination, const std::vector<int> &p_args);
  void Execute(State &p_state, const Instruction &p_op);
  void Exit(State &p_state, const Instruction &p_op, Value p_result);
  void ReportBug(State &p_state, const Location &p_at, int p_rule, const std::string &p_text,
                 int p_target, PathAction p_action = PathAction::Stop);
  void Allocate(State &p_state, const Instruction &p_op, int p_out, Value p_old);
  void Free(State &p_state, Value p_value, Family p_family, const Location &p_at);
  void Drop(State &p_state, int p_slot, const Location &p_at);
  void SetOwner(State &p_state, int p_slot, Value p_value, const Instruction &p_op);
  void Escape(State &p_state, Value p_value, bool p_opaque);
  void InvalidateExposed(State &p_state);
  void EscapeFields(State &p_state);
  void Branch(State &p_state, const Instruction &p_op, int p_source);
};

void Engine::ReportBug(State &p_state, const Location &p_at, int p_rule, const std::string &p_text,
                       int p_target, PathAction p_action)
{
  auto notes = p_state.memory_[p_target].history_;
  notes.insert(notes.end(), p_state.guards_.begin(), p_state.guards_.end());
  report_.findings_.push_back({p_at, p_rule, p_text, std::move(notes)});
  if (p_action == PathAction::Stop)
  {
    p_state.stop_ = true;
  }
}
void Engine::Queue(State p_state)
{
  if (++paths_ > kStates || queue_.size() >= 16)
  {
    Gap("path limit");
    report_.skipped_ = true;
    return;
  }
  queue_.push_back(std::move(p_state));
}
void Engine::Enter(State &p_state, int p_id, int p_destination, const std::vector<int> &p_args)
{
  const auto &fn = program_->at(p_id);
  const auto base = static_cast<int>(p_state.slots_.size());
  Frame frame{p_id, 0, p_destination, base, {}, {}};
  frame.slots_.push_back(0);
  for (int i = 0; i < fn.slots_; ++i)
  {
    frame.slots_.push_back(static_cast<int>(p_state.slots_.size()));
    p_state.slots_.push_back({});
  }
  for (const auto &[slot, id] : fn.globals_)
  {
    const auto [it, created] =
        p_state.globals_.try_emplace(id, static_cast<int>(p_state.slots_.size()));
    if (created)
    {
      p_state.slots_.push_back(Value{.predicate_ = p_state.next_predicate_++});
      p_state.exposed_.insert(it->second);
    }
    frame.slots_[slot] = it->second;
  }
  for (size_t i = 0; i < fn.parameters_.size(); ++i)
  {
    const auto &param = fn.parameters_[i];
    const int slot = frame.slots_[param.slot_];
    if (i >= p_args.size())
    {
      p_state.slots_[slot].predicate_ = p_state.next_predicate_++;
      continue;
    }
    if (param.by_reference_)
    {
      frame.slots_[param.slot_] = p_args[i];
      continue;
    }
    auto &source = p_state.slots_[p_args[i]];
    p_state.slots_[slot] = source;
    if (param.kind_ == Kind::Unique)
    {
      source = {};
    }
  }
  p_state.frames_.push_back(std::move(frame));
}
void Engine::Free(State &p_state, Value p_value, Family p_family, const Location &p_at)
{
  if (!p_value.target_)
  {
    return;
  }
  auto &block = p_state.memory_[p_value.target_];
  if (block.family_ == Family::External ||
      (block.unknown_ && block.family_ != Family::Stack && block.family_ != Family::Static))
  {
    return;
  }
  if (block.freed_)
  {
    ReportBug(p_state, p_at, 3, "allocation released twice", p_value.target_);
    return;
  }
  if (block.family_ == Family::Stack || block.family_ == Family::Static || p_value.offset_ != 0 ||
      p_value.member_)
  {
    ReportBug(p_state, p_at, 4, "release of a non-heap or interior address", p_value.target_);
    return;
  }
  if (block.family_ == Family::Managed && !p_value.owns_)
  {
    ReportBug(p_state, p_at, 8, "manual delete of a shared managed object", p_value.target_);
    return;
  }
  if (block.family_ != p_family)
  {
    ReportBug(p_state, p_at, 5, "allocation and release families differ", p_value.target_);
    return;
  }
  if (!p_value.owns_ &&
      std::ranges::any_of(p_state.slots_, [&](const Value &p_other)
                          { return p_other.owns_ && p_other.target_ == p_value.target_; }))
  {
    ReportBug(p_state, p_at, 8, "manual release while a smart owner remains", p_value.target_);
    return;
  }
  if (block.heap_destructor_)
  {
    Gap("heap destructor");
  }
  block.freed_ = true;
  block.ended_ = true;
  EndFields(p_state, p_value.target_, p_at);
  Remember(block, p_at, p_value.owns_ ? "last owner released the object" : "storage released here");
}
void Engine::EndFields(State &p_state, int p_id, const Location &p_at)
{
  if (cleanup_depth_ >= 64)
  {
    Gap("field cleanup depth");
    report_.skipped_ = true;
    return;
  }
  ++cleanup_depth_;
  auto &fields = p_state.memory_[p_id].fields_;
  for (auto item = fields.rbegin(); item != fields.rend() && !p_state.stop_; ++item)
  {
    Drop(p_state, item->second, p_at);
  }
  --cleanup_depth_;
}
void Engine::Drop(State &p_state, int p_slot, const Location &p_at)
{
  const auto old = p_state.slots_[p_slot];
  p_state.slots_[p_slot] = {};
  if (!old.target_ || !old.owns_)
  {
    return;
  }
  auto &block = p_state.memory_[old.target_];
  if (block.external_ || std::ranges::any_of(p_state.slots_, [&](const Value &p_v)
                                             { return p_v.owns_ && p_v.group_ == old.group_; }))
  {
    Remember(block, p_at, "owner released, another holder may remain");
    return;
  }
  Free(p_state, old, block.family_, p_at);
}
void Engine::SetOwner(State &p_state, int p_slot, Value p_value, const Instruction &p_op)
{
  const auto old = p_state.slots_[p_slot];
  if (p_op.op_ == Op::Reset && !p_op.a_)
  {
    p_value = Value{.integer_ = 0};
  }
  if (p_op.op_ == Op::Reset && p_op.kind_ == Kind::Unique)
  {
    p_value.deleter_ = old.deleter_ != Family::None ? old.deleter_ : p_op.family_;
    if (p_value.target_ && p_value.deleter_ == Family::None)
    {
      Gap("custom deleter");
      report_.skipped_ = true;
      return;
    }
  }
  else if (!p_value.owns_ && p_op.family_ != Family::None)
  {
    p_value.deleter_ = p_op.family_;
  }
  if (p_op.kind_ == Kind::Unique && !p_value.target_ && p_value.deleter_ == Family::None)
  {
    p_value.deleter_ = old.deleter_;
  }
  if (p_value.target_)
  {
    auto &block = p_state.memory_[p_value.target_];
    if (!p_value.owns_)
    {
      if (block.freed_)
      {
        ReportBug(p_state, p_op.at_, 1, "adoption after release", p_value.target_);
        return;
      }
      if (!block.unknown_ &&
          std::ranges::any_of(p_state.slots_, [&](const Value &p_v)
                              { return p_v.owns_ && p_v.target_ == p_value.target_; }))
      {
        ReportBug(p_state, p_op.at_, 8, "independent owners for one allocation", p_value.target_);
        return;
      }
      if (block.family_ == Family::Stack || block.family_ == Family::Static || p_value.offset_ ||
          p_value.member_)
      {
        ReportBug(p_state, p_op.at_, 4, "owner would release an invalid address", p_value.target_);
        return;
      }
      if (p_value.deleter_ != Family::None && p_value.deleter_ != block.family_ && !block.unknown_)
      {
        ReportBug(p_state, p_op.at_, 5, "smart pointer deleter does not match allocation",
                  p_value.target_);
        return;
      }
      p_value.group_ = p_state.next_group_++;
    }
    p_value.owns_ = true;
    p_value.shared_ = p_op.kind_ == Kind::Shared;
    Remember(block, p_op.at_, p_op.op_ == Op::Move ? "ownership moved" : "ownership acquired");
  }
  p_state.slots_[p_slot] = p_value;
  if (old.owns_)
  {
    p_state.slots_.push_back(old);
    Drop(p_state, static_cast<int>(p_state.slots_.size() - 1), p_op.at_);
    p_state.slots_.pop_back();
  }
}
void Engine::Allocate(State &p_state, const Instruction &p_op, int p_out, Value p_old)
{
  if (p_op.number_ || p_op.op_ == Op::Resize)
  {
    State failure = p_state;
    if (p_op.op_ == Op::Resize)
    {
      const auto size = p_state.slots_[p_state.frames_.back().slots_[p_op.b_]].integer_;
      if (!size || !*size)
      {
        Gap(size ? "zero size realloc" : "unknown realloc size");
        report_.skipped_ = true;
        return;
      }
      Free(p_state, p_old, Family::C, p_op.at_);
      if (p_state.stop_)
      {
        return;
      }
    }
    failure.slots_[p_out] = Value{.integer_ = 0, .failed_ = true};
    failure.guards_.push_back({p_op.at_, "allocation returned null"});
    Queue(std::move(failure));
  }

  const auto id = static_cast<int>(p_state.memory_.size());
  p_state.memory_.push_back(Storage{
      p_op.family_, false, false, false, false, false, {{p_op.at_, "storage acquired here"}}});
  p_state.memory_.back().length_ = p_op.length_;
  p_state.memory_.back().heap_destructor_ = p_op.heap_destructor_;
  if (p_op.bytes_ > 0)
  {
    const auto count = p_op.extent_
                           ? p_state.slots_[p_state.frames_.back().slots_[p_op.extent_]].integer_
                           : std::optional<std::int64_t>(1);
    if (count && *count >= 0 && *count <= INT32_MAX)
    {
      p_state.memory_.back().bytes_ = *count * p_op.bytes_;
    }
  }
  Value value{.target_ = id};
  if (Owner(p_op.kind_))
  {
    SetOwner(p_state, p_out, value, p_op);
  }
  else
  {
    p_state.slots_[p_out] = value;
  }
}
void Engine::Escape(State &p_state, Value p_value, bool p_opaque)
{
  // Each exposed slot is cleared before following its old value, including
  // back-edges through records and pointers to pointers.
  std::vector<Value> pending{p_value};
  std::set<int> visited;
  auto forget = [&](int binding)
  {
    p_state.exposed_.insert(binding);
    auto &slot = p_state.slots_[binding];
    if (slot.target_)
    {
      pending.push_back(slot);
    }
    slot = Value{.predicate_ = p_state.next_predicate_++, .deleter_ = slot.deleter_};
  };
  while (!pending.empty())
  {
    const auto value = pending.back();
    pending.pop_back();
    if (!value.target_)
    {
      continue;
    }
    auto &block = p_state.memory_[value.target_];
    block.transferred_ = true;
    block.external_ |= value.shared_ && value.owns_;
    if (!p_opaque || block.ended_)
    {
      continue;
    }
    if (value.member_)
    {
      forget(value.member_);
      continue;
    }
    if (!visited.insert(value.target_).second)
    {
      continue;
    }
    block.unknown_ = true;
    if (block.binding_)
    {
      forget(block.binding_);
    }
    for (const auto &[key, slot] : block.fields_)
    {
      forget(slot);
    }
  }
}
void Engine::InvalidateExposed(State &p_state)
{
  if (p_state.exposed_.empty())
  {
    return;
  }
  const auto forget = [&](int p_slot)
  {
    Escape(p_state, p_state.slots_[p_slot], true);
    p_state.slots_[p_slot] = Value{.predicate_ = p_state.next_predicate_++};
  };
  std::ranges::for_each(p_state.unresolved_pointers_, forget);
  std::ranges::for_each(p_state.exposed_, forget);
}
void Engine::EscapeFields(State &p_state)
{
  // Resolve reachability at exit, after helper writes and local cleanups. Each
  // live allocation joins the worklist at most once, even for cyclic records.
  std::vector<size_t> reachable;
  for (size_t i = 1; i < p_state.memory_.size(); ++i)
  {
    auto &block = p_state.memory_[i];
    if (block.family_ == Family::External || block.family_ == Family::Static || block.transferred_)
    {
      block.transferred_ = true;
      reachable.push_back(i);
    }
  }
  for (size_t i = 0; i < reachable.size(); ++i)
  {
    const auto &block = p_state.memory_[reachable[i]];
    if (block.ended_)
    {
      continue;
    }
    for (const auto &[id, field] : block.fields_)
    {
      const auto value = p_state.slots_[field];
      if (value.target_ && !p_state.memory_[value.target_].transferred_)
      {
        Escape(p_state, value, false);
        reachable.push_back(value.target_);
      }
    }
  }
}
void Engine::Exit(State &p_state, const Instruction &p_op, Value p_result)
{
  const auto &frame = p_state.frames_.back();
  const auto &fn = program_->at(frame.function_);
  const auto dest = frame.destination_;
  const auto base = frame.base_;
  if (p_state.frames_.size() == 1)
  {
    for (const auto &param : fn.parameters_)
    {
      if (param.by_reference_ && (Owner(param.kind_) || param.kind_ == Kind::Raw))
      {
        Escape(p_state, p_state.slots_[frame.slots_[param.slot_]], false);
      }
    }
  }
  for (const auto id : frame.stack_blocks_)
  {
    auto &block = p_state.memory_[id];
    block.ended_ = true;
    Remember(block, p_op.at_, "stack allocation expired here");
  }
  p_state.frames_.pop_back();
  // Field slots may belong to a caller object even when first accessed in a helper.
  auto &unresolved = p_state.unresolved_pointers_;
  unresolved.erase(unresolved.lower_bound(base), unresolved.lower_bound(base + fn.slots_));
  std::fill_n(p_state.slots_.begin() + base, fn.slots_, Value{});
  if (p_result.target_ &&
      (fn.result_ == Kind::Borrow || fn.result_ == Kind::Raw || fn.result_ == Kind::Reference))
  {
    auto &block = p_state.memory_[p_result.target_];
    if (block.ended_ && !block.unknown_)
    {
      // On targets that copy invalid pointer values, the caller can still release or use
      // this exact allocation. A dangling reference or view has no such raw return contract.
      const bool propagate = fn.result_ == Kind::Raw && block.freed_ && !p_state.frames_.empty();
      ReportBug(p_state, p_op.at_, 2, "returned borrow outlives its target", p_result.target_,
                propagate ? PathAction::Continue : PathAction::Stop);
      if (!propagate)
      {
        return;
      }
      Remember(block, p_op.at_, "released address returned here");
    }
  }
  if (fn.result_ == Kind::Plain && p_result.target_)
  {
    p_result = {};
  }
  if (!p_state.frames_.empty())
  {
    if (fn.result_ == Kind::String)
    {
      p_result = Value{.target_ = static_cast<int>(p_state.memory_.size())};
      p_state.memory_.push_back(Storage{
          Family::Stack, false, false, false, false, false, {{p_op.at_, "owning string result"}}});
    }
    p_state.slots_[dest] = p_result;
    return;
  }
  Escape(p_state, p_result, false);
  EscapeFields(p_state);
  for (size_t i = 1; i < p_state.memory_.size(); ++i)
  {
    const auto &block = p_state.memory_[i];
    if (block.family_ == Family::External || block.family_ == Family::Stack ||
        block.family_ == Family::Static || block.freed_ || block.external_ || block.transferred_ ||
        block.unknown_)
    {
      continue;
    }
    if (!p_state.unnamed_enum_)
    {
      ReportBug(p_state, p_op.at_, 6, "allocation lost on exit", static_cast<int>(i),
                PathAction::Continue);
    }
  }
}
void Engine::Branch(State &p_state, const Instruction &p_op, int p_source)
{
  auto &value = p_state.slots_[p_source];
  auto &frame = p_state.frames_.back();
  p_state.uncertain_bounds_ |= value.unknown_length_;
  if (value.target_ || value.integer_)
  {
    if (!value.target_ && !*value.integer_)
    {
      frame.pc_ = p_op.number_;
    }
    return;
  }
  if (!value.predicate_)
  {
    value.predicate_ = p_state.next_predicate_++;
  }
  const int key = value.predicate_;
  if (p_state.conditions_.contains(key))
  {
    if (p_state.conditions_[key] == value.inverted_)
    {
      frame.pc_ = p_op.number_;
    }
    return;
  }
  State other = p_state;
  other.frames_.back().pc_ = p_op.number_;
  other.conditions_[key] = value.inverted_;
  if (value.case_source_ && value.inverted_)
  {
    other.conditions_[value.case_source_] = true;
  }
  other.guards_.push_back({p_op.at_, "condition is false"});
  Queue(std::move(other));
  p_state.conditions_[key] = !value.inverted_;
  if (value.case_source_ && !value.inverted_)
  {
    p_state.conditions_[value.case_source_] = true;
  }
  p_state.guards_.push_back({p_op.at_, "condition is true"});
}
void Engine::Execute(State &p_state, const Instruction &p_op)
{
  auto &frame = p_state.frames_.back();
  const int out = frame.slots_[p_op.out_], source = frame.slots_[p_op.a_],
            right = frame.slots_[p_op.b_];
  const Value a = p_state.slots_[source];
  auto &slots = p_state.slots_;
  if (trace_)
  {
    report_.events_.push_back(
        std::format("{}:{} {} {}", p_op.at_.line_, p_op.at_.column_, p_op.text_,
                    a.target_ ? p_state.memory_[a.target_].history_.front().at_.line_ : 0));
  }
  switch (p_op.op_)
  {
  case Op::Bind:
    if (a.target_)
    {
      p_state.memory_[a.target_].binding_ = right;
    }
    break;
  case Op::FieldAddress:
    slots[out] = Borrow(a);
    slots[out].member_ = right;
    break;
  case Op::IndirectOwner:
  case Op::Load:
  {
    const auto &block = p_state.memory_[a.target_];
    const auto binding = Binding(block, a);
    const bool raw = p_op.op_ == Op::IndirectOwner && p_op.kind_ == Kind::Raw;
    const auto scratch = frame.base_ + p_op.out_ - 1;
    // An opaque call may have replaced the stored value without changing which
    // slot the address denotes. Escape has already invalidated that value.
    if (binding && (raw || !block.unknown_))
    {
      if (p_op.op_ == Op::IndirectOwner)
      {
        p_state.unresolved_pointers_.erase(scratch);
        frame.slots_[p_op.out_] = binding;
      }
      else
      {
        slots[out] = Borrow(slots[binding]);
      }
    }
    else
    {
      Gap("indirect load");
      if (p_op.op_ == Op::Load)
      {
        slots[out] = {};
      }
      else if (p_op.kind_ == Kind::Raw)
      {
        // A previous loop iteration may have resolved this reference to a real slot.
        // Use its original scratch slot for the unknown binding, leaving unrelated locals intact.
        p_state.unresolved_pointers_.insert(scratch);
        frame.slots_[p_op.out_] = scratch;
        slots[scratch] = Value{.predicate_ = p_state.next_predicate_++};
      }
      else
      {
        report_.skipped_ = true;
      }
    }
    break;
  }
  case Op::Clobber:
  {
    if (p_op.extent_ && slots[frame.slots_[p_op.extent_]].integer_ == 0)
    {
      break;
    }
    auto &block = p_state.memory_[a.target_];
    block.length_ = -1;
    const auto binding = Binding(block, a);
    if (right && binding && p_op.bytes_ &&
        slots[frame.slots_[p_op.extent_]].integer_ == p_op.bytes_)
    {
      const auto &source_block = p_state.memory_[slots[right].target_];
      const auto from = Binding(source_block, slots[right]);
      if (from && !source_block.unknown_ && !slots[binding].owns_)
      {
        slots[binding] = Borrow(slots[from]);
        InvalidateAliases(p_state, binding);
        break;
      }
    }
    // Record keys identify the enclosing object, not exact field byte ranges.
    if (!a.member_ && !block.fields_.empty())
    {
      Gap("bulk field write");
      for (const auto &[key, slot] : block.fields_)
      {
        if (!slots[slot].owns_)
        {
          slots[slot] = {};
          InvalidateAliases(p_state, slot);
        }
      }
    }
    if (binding && !slots[binding].owns_)
    {
      slots[binding] = {};
      InvalidateAliases(p_state, binding);
    }
    break;
  }
  case Op::Store:
  {
    auto &block = p_state.memory_[a.target_];
    block.length_ = -1;
    auto binding = Binding(block, a);
    if (!binding && p_op.kind_ == Kind::Raw && a.target_ && !block.unknown_ &&
        (block.family_ == Family::Array || block.family_ == Family::C))
    {
      binding = static_cast<int>(slots.size());
      block.fields_[{a.offset_, 0}] = binding;
      slots.push_back({});
    }
    if (binding)
    {
      slots[binding] = Borrow(slots[right]);
      if (p_op.kind_ == Kind::Raw)
      {
        InvalidateAliases(p_state, binding);
      }
    }
    else if (p_op.kind_ == Kind::Raw || p_op.kind_ == Kind::Borrow)
    {
      Escape(p_state, slots[right], false);
      Gap("indirect store");
    }
    break;
  }
  case Op::Field:
  {
    if (a.unknown_element_)
    {
      const auto scratch = frame.base_ + p_op.out_ - 1;
      frame.slots_[p_op.out_] = scratch;
      slots[scratch] = {};
      break;
    }
    if (!a.target_)
    {
      Gap("unknown field base");
      report_.skipped_ = true;
      break;
    }
    auto &fields = p_state.memory_[a.target_].fields_;
    auto [it, created] =
        fields.try_emplace(std::pair{a.offset_, p_op.number_}, static_cast<int>(slots.size()));
    if (created)
    {
      slots.push_back(Value{});
    }
    frame.slots_[p_op.out_] = it->second;
    break;
  }
  case Op::CopyFields:
  {
    if (p_op.number_ && p_state.frames_.size() == 1 && !a.target_)
    {
      break;
    }
    if (!a.target_ || !slots[out].target_)
    {
      Gap("unknown record copy");
      report_.skipped_ = true;
      break;
    }
    auto &fields = p_state.memory_[slots[out].target_].fields_;
    for (const auto &[field, slot] : p_state.memory_[a.target_].fields_)
    {
      std::int64_t relative{}, offset{};
      if (__builtin_sub_overflow(field.first, a.offset_, &relative) || relative < 0 ||
          relative >= p_op.bytes_ || __builtin_add_overflow(slots[out].offset_, relative, &offset))
      {
        continue;
      }
      fields[{offset, field.second}] = static_cast<int>(slots.size());
      slots.push_back(slots[slot]);
    }
    break;
  }
  case Op::Unknown:
    slots[out] = Value{.predicate_ = p_state.next_predicate_++};
    break;
  case Op::Constant:
  case Op::Null:
    slots[out] = Value{.integer_ = p_op.number_};
    break;
  case Op::Terminate:
    p_state.stop_ = true;
    break;
  case Op::StackAllocate:
    Allocate(p_state, p_op, out, a);
    frame.stack_blocks_.push_back(slots[out].target_);
    break;
  case Op::Convert:
  {
    const auto bits = p_op.number_;
    if (!a.integer_)
    {
      // In-place unsigned arithmetic translated the case predicates in Add.
      const bool arithmetic = source == out && bits >= 32 && p_op.text_ == "unsigned";
      slots[out] = (arithmetic || p_op.text_ == "bool") ? a : Value{};
      slots[out].unknown_length_ = a.unknown_length_;
    }
    else if (p_op.text_ == "bool")
    {
      slots[out] = Value{.integer_ = *a.integer_ != 0};
    }
    else if (bits > 0 && bits < 63)
    {
      const auto modulus = std::int64_t{1} << bits;
      auto result = *a.integer_ & (modulus - 1);
      if (p_op.text_ == "signed" && result >= modulus / 2)
      {
        result -= modulus;
      }
      slots[out] = Value{.integer_ = result};
    }
    else
    {
      slots[out] = (p_op.text_ == "unsigned" && *a.integer_ < 0) ? Value{} : a;
    }
    break;
  }
  case Op::Compound:
  {
    const auto b = slots[right].integer_;
    const auto &op = p_op.text_;
    if (p_op.kind_ == Kind::Raw)
    {
      InvalidateAliases(p_state, out);
    }
    slots[out] = {};
    if (!b || *b < INT32_MIN || *b > INT32_MAX)
    {
      if (p_op.kind_ == Kind::Raw)
      {
        Gap("symbolic offset");
        Escape(p_state, a, false);
      }
      break;
    }
    if (p_op.kind_ == Kind::Raw)
    {
      const auto delta = *b * p_op.bytes_ * (op == "+=" ? 1 : -1);
      std::int64_t offset{};
      if (p_op.bytes_ && !__builtin_add_overflow(a.offset_, delta, &offset))
      {
        slots[out] = a;
        slots[out].offset_ = offset;
      }
      else
      {
        Gap("symbolic offset");
        Escape(p_state, a, false);
      }
      break;
    }
    if (!a.integer_ || *a.integer_ < INT32_MIN || *a.integer_ > INT32_MAX)
    {
      break;
    }
    const auto n = *a.integer_;
    auto &result = slots[out].integer_;
    if (op == "+=")
    {
      result = n + *b;
    }
    else if (op == "-=")
    {
      result = n - *b;
    }
    else if (op == "*=")
    {
      result = n * *b;
    }
    else if (op == "&=")
    {
      result = n & *b;
    }
    else if (op == "|=")
    {
      result = n | *b;
    }
    else if (op == "^=")
    {
      result = n ^ *b;
    }
    else if (op == "%=" && *b)
    {
      result = n % *b;
    }
    else if (op == "/=" && *b)
    {
      result = n / *b;
    }
    else if (op == ">>=" && n >= 0 && *b >= 0 && *b < 32)
    {
      result = n >> *b;
    }
    else if (op == "<<=" && n >= 0 && *b >= 0 && *b < 32)
    {
      result = n << *b;
    }
    break;
  }
  case Op::Multiply:
  {
    const auto b = slots[right].integer_;
    slots[out] = {};
    if (a.integer_ && b && *a.integer_ >= 0 && *b >= 0 &&
        (*b == 0 || *a.integer_ <= INT32_MAX / *b))
    {
      slots[out].integer_ = *a.integer_ * *b;
    }
    break;
  }
  case Op::Allocate:
  case Op::Resize:
  case Op::Local:
    // Direct calls bind the receiver and references to their actual arguments.
    if (p_op.family_ == Family::External && p_state.frames_.size() > 1)
    {
      const auto &receiver = slots[out];
      if (receiver.target_ || receiver.integer_ || receiver.failed_)
      {
        break;
      }
      Gap("unknown receiver");
    }
    Allocate(p_state, p_op, out, a);
    break;
  case Op::Copy:
  case Op::Move:
  case Op::Reset:
    if (Owner(p_op.kind_))
    {
      if (out == source)
      {
        break;
      }
      SetOwner(p_state, out, a, p_op);
      if (p_op.op_ == Op::Move && a.owns_)
      {
        slots[source] = Value{.integer_ = 0, .deleter_ = a.deleter_};
      }
    }
    else
    {
      slots[out] = Borrow(a);
      if (p_op.kind_ == Kind::Raw)
      {
        InvalidateAliases(p_state, out);
      }
    }
    break;
  case Op::Borrow:
    slots[out] = Borrow(a);
    if (a.target_)
    {
      Remember(p_state.memory_[a.target_], p_op.at_, "borrowed here");
    }
    break;
  case Op::Complement:
    slots[out] = a.integer_ ? Value{.integer_ = ~*a.integer_} : Value{};
    break;
  case Op::Length:
  {
    const auto &block = p_state.memory_[a.target_];
    slots[out] = {};
    if (!a.offset_ && !block.unknown_ && block.length_ >= 0)
    {
      slots[out].integer_ = block.length_;
    }
    else
    {
      slots[out].unknown_length_ = true;
      Gap("unknown string length");
    }
    break;
  }
  case Op::Offset:
  {
    const auto index = right ? slots[right].integer_ : std::optional<std::int64_t>(p_op.number_);
    const bool symbolic =
        !index || *index < INT32_MIN || *index > INT32_MAX || (right && !p_op.bytes_);
    if (p_op.text_ == "element read" &&
        (symbolic || !a.target_ || p_state.memory_[a.target_].unknown_))
    {
      Gap("unknown element read");
      slots[out] = Value{.unknown_element_ = true};
      break;
    }
    if (symbolic)
    {
      Gap("symbolic element address");
      report_.skipped_ = true;
      break;
    }
    slots[out] = Borrow(a);
    InvalidateAliases(p_state, out);
    if (__builtin_add_overflow(a.offset_, *index * std::max(1, p_op.bytes_), &slots[out].offset_))
    {
      Gap("pointer offset overflow");
      report_.skipped_ = true;
    }
    break;
  }
  case Op::Use:
    if (p_op.extent_ && slots[frame.slots_[p_op.extent_]].integer_ == 0)
    {
      break;
    }
    if (a.failed_)
    {
      ReportBug(p_state, p_op.at_, 7, "null allocation result used", 0);
    }
    else if (a.target_ && p_state.memory_[a.target_].ended_ && !p_state.memory_[a.target_].unknown_)
    {
      ReportBug(p_state, p_op.at_, 1, "access after lifetime end", a.target_);
    }
    else if (a.target_ && !a.member_ && (p_op.bytes_ || p_op.extent_))
    {
      const auto &block = p_state.memory_[a.target_];
      const auto index = right ? slots[right].integer_ : std::optional<std::int64_t>(0);
      const auto width = p_op.extent_ ? slots[frame.slots_[p_op.extent_]].integer_
                                      : std::optional<std::int64_t>(p_op.bytes_);
      if (p_state.uncertain_bounds_ || block.unknown_ || !block.bytes_ || !index || !width ||
          *width <= 0 || *index > INT32_MAX || *index < INT32_MIN)
      {
        break;
      }
      std::int64_t offset{};
      if (!__builtin_add_overflow(a.offset_, *index * p_op.bytes_, &offset) &&
          (offset < 0 || offset > *block.bytes_ - *width))
      {
        ReportBug(p_state, p_op.at_, 9,
                  std::format("{}-byte access at offset {} exceeds {}-byte allocation", *width,
                              offset, *block.bytes_),
                  a.target_);
      }
    }
    break;
  case Op::Release:
    Free(p_state, a, p_op.family_, p_op.at_);
    break;
  case Op::Destroy:
  case Op::EndObject:
    if (a.target_ && p_state.memory_[a.target_].family_ != Family::Static)
    {
      auto &block = p_state.memory_[a.target_];
      block.ended_ = true;
      EndFields(p_state, a.target_, p_op.at_);
      Remember(block, p_op.at_, "object lifetime ended");
    }
    break;
  case Op::Drop:
    Drop(p_state, source, p_op.at_);
    break;
  case Op::Detach:
    slots[out] = Borrow(a);
    slots[source] = Value{.integer_ = 0, .deleter_ = a.deleter_};
    if (a.target_)
    {
      Remember(p_state.memory_[a.target_], p_op.at_, "ownership released to raw pointer");
    }
    break;
  case Op::Swap:
    std::swap(slots[source], slots[right]);
    InvalidateAliases(p_state, source);
    InvalidateAliases(p_state, right);
    break;
  case Op::Escape:
    Escape(p_state, a, false);
    break;
  case Op::Call:
    if (program_->contains(p_op.number_) && p_state.frames_.size() < kDepth)
    {
      std::vector<int> args;
      for (auto arg : p_op.args_)
      {
        args.push_back(frame.slots_[arg]);
      }
      Enter(p_state, p_op.number_, out, args);
      break;
    }
    [[fallthrough]];
  case Op::Opaque:
    Gap(p_op.op_ == Op::Call && program_->contains(p_op.number_) ? "call depth limit"
                                                                 : "opaque call");
    // A retained reference may replace the pointer now or on a later call. Other
    // copies of the old pointer still identify the original allocation.
    for (const auto arg : p_op.mutable_pointers_)
    {
      if (arg)
      {
        p_state.exposed_.insert(frame.slots_[arg]);
      }
    }
    InvalidateExposed(p_state);
    for (auto arg : p_op.args_)
    {
      Escape(p_state, slots[frame.slots_[arg]], true);
    }
    for (const auto arg : p_op.mutable_scalars_)
    {
      auto &slot = slots[frame.slots_[arg]];
      if (slot.target_ || slot.member_)
      {
        Escape(p_state, slot, true);
      }
      else
      {
        slot = {};
      }
    }
    slots[out] = Value{.predicate_ = p_state.next_predicate_++};
    break;
  case Op::Branch:
    Branch(p_state, p_op, source);
    break;
  case Op::Jump:
    frame.pc_ = p_op.number_;
    break;
  case Op::Return:
    Exit(p_state, p_op, a);
    break;
  case Op::Test:
  {
    const auto integer = a.target_ ? std::optional<std::int64_t>(1) : a.integer_;
    if (a.unknown_length_ || slots[right].unknown_length_)
    {
      slots[out] = Value{.unknown_length_ = true};
      break;
    }
    if (right && (!integer || !slots[right].integer_))
    {
      slots[out] = Value{.predicate_ = p_state.next_predicate_++};
      Gap("symbolic comparison");
      break;
    }
    if (integer)
    {
      const auto n = right ? *slots[right].integer_ : p_op.number_;
      const bool test = (p_op.text_ == "==" || p_op.text_ == "case") ? *integer == n
                        : p_op.text_ == "!="                         ? *integer != n
                        : p_op.text_ == "<"                          ? *integer < n
                        : p_op.text_ == "<="                         ? *integer <= n
                        : p_op.text_ == ">"                          ? *integer > n
                                                                     : *integer >= n;
      slots[out] = Value{.integer_ = test};
    }
    else if (p_op.text_ == "case" ||
             ((p_op.text_ == "==" || p_op.text_ == "!=") && p_op.number_ != 0 && !a.inverted_))
    {
      const bool negate = p_op.text_ == "!=";
      if (!slots[source].predicate_)
      {
        slots[source].predicate_ = p_state.next_predicate_++;
      }
      const auto predicate = slots[source].predicate_;
      if (p_op.number_ == 0)
      {
        slots[out] = Value{.predicate_ = predicate, .inverted_ = !a.inverted_};
        break;
      }
      if (p_state.conditions_.contains(predicate) &&
          p_state.conditions_.at(predicate) == a.inverted_)
      {
        slots[out] = Value{.integer_ = negate};
        break;
      }
      bool matched = false;
      for (auto it = p_state.cases_.lower_bound({predicate, INT32_MIN});
           it != p_state.cases_.end() && it->first.first == predicate; ++it)
      {
        if (p_state.conditions_.contains(it->second) && p_state.conditions_.at(it->second))
        {
          slots[out] = Value{.integer_ = (it->first.second == p_op.number_) != negate};
          matched = true;
          break;
        }
      }
      if (matched)
      {
        break;
      }
      auto &key = p_state.cases_[{predicate, p_op.number_}];
      if (!key)
      {
        key = p_state.next_predicate_++;
      }
      slots[out] = Value{.predicate_ = key, .inverted_ = negate, .case_source_ = predicate};
    }
    else if (p_op.number_ == 0 && (p_op.text_ == "==" || p_op.text_ == "!="))
    {
      if (!slots[source].predicate_)
      {
        slots[source].predicate_ = p_state.next_predicate_++;
      }
      slots[out] = Value{.predicate_ = slots[source].predicate_,
                         .inverted_ = a.inverted_ != (p_op.text_ == "==")};
    }
    else
    {
      slots[out] = Value{.predicate_ = p_state.next_predicate_++};
      Gap("symbolic comparison");
    }
    break;
  }
  case Op::Add:
    if (a.unknown_length_)
    {
      slots[out] = a;
    }
    else if (a.integer_)
    {
      slots[out] = Value{.integer_ = *a.integer_ + p_op.number_};
    }
    else if (a.predicate_ && !a.inverted_)
    {
      // Transfer previously tested equalities through a constant translation.
      const auto key = p_state.next_predicate_++;
      slots[out] = Value{.predicate_ = key};
      for (auto it = p_state.cases_.lower_bound({a.predicate_, INT32_MIN});
           it != p_state.cases_.end() && it->first.first == a.predicate_; ++it)
      {
        int translated{};
        if (__builtin_add_overflow(it->first.second, p_op.number_, &translated) ||
            !p_state.conditions_.contains(it->second))
        {
          continue;
        }
        if (p_state.conditions_.at(it->second))
        {
          slots[out] = Value{.integer_ = translated};
          break;
        }
        if (!translated)
        {
          p_state.conditions_[key] = true;
        }
        else
        {
          p_state.cases_[{key, translated}] = it->second;
        }
      }
    }
    else
    {
      slots[out] = {};
    }
    break;
  case Op::Gap:
    if (p_op.text_ == "unnamed enum value")
    {
      if (!a.integer_)
      {
        p_state.unnamed_enum_ = true;
        Gap(p_op.text_);
      }
      break;
    }
    Gap(p_op.text_);
    if (p_op.number_)
    {
      report_.skipped_ = true;
      p_state.stop_ = true;
    }
    break;
  }
}
Report Engine::Run(int p_entry)
{
  State initial;
  Enter(initial, p_entry, 0, {});
  Queue(std::move(initial));
  int steps = 0;
  while (!queue_.empty() && !report_.skipped_)
  {
    auto state = std::move(queue_.front());
    queue_.pop_front();
    while (!state.stop_ && !state.frames_.empty() && !report_.skipped_)
    {
      auto &frame = state.frames_.back();
      const auto &code = program_->at(frame.function_).code_;
      if (state.slots_.size() > 24000 || state.memory_.size() > 4096)
      {
        Gap("storage limit");
        report_.skipped_ = true;
        break;
      }
      if (++steps > kSteps || ++frame.visits_[frame.pc_] > kVisits ||
          frame.pc_ >= static_cast<int>(code.size()))
      {
        Gap(steps > kSteps ? "instruction limit" : "loop or control-flow limit");
        report_.skipped_ = true;
        break;
      }
      Execute(state, code[frame.pc_++]);
    }
  }
  auto &findings = report_.findings_;
  if (report_.skipped_)
  {
    findings.clear();
  }
  // Scalar arguments expose no allocation. Other gaps may hide a transfer.
  if (std::ranges::any_of(
          report_.gaps_, [](const auto &p_gap)
          { return p_gap != "external scalar call" && p_gap != "unnamed enum value"; }))
  {
    std::erase_if(findings, [](const auto &p_f) { return p_f.rule_ == 6; });
  }
  std::ranges::sort(findings);
  findings.erase(std::unique(findings.begin(), findings.end(),
                             [](const Finding &p_l, const Finding &p_r)
                             { return p_l.at_ == p_r.at_ && p_l.rule_ == p_r.rule_; }),
                 findings.end());
  return std::move(report_);
}
} // namespace
Report Analyze(const Program &p_program, int p_entry, bool p_trace)
{
  return Engine(p_program, p_trace).Run(p_entry);
}
} // namespace cppcatch
