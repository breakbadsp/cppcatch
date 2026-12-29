#include "ir.hpp"
#include "numbers.hpp"
#include "text.hpp"
#include <algorithm>
#include <cstdint>
#include <deque>
#include <format>
#include <limits>
#include <optional>
#include <tuple>
#include <utility>

namespace cppcatch
{
namespace
{
constexpr int kSteps = 60000;
constexpr int kStates = 256;
constexpr int kPending = 64;
// An unknown loop condition is assumed to hold this many times in a row.
constexpr int kUnrolls = 3;
constexpr int kVisits = 128;
constexpr int kDepth = 4;
constexpr size_t kEvidencePaths = 12;
constexpr size_t kEvidenceEvents = 48;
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
  bool weak_observer_{};
  bool shared_{};
  int predicate_{};
  bool inverted_{};
  Family deleter_{};
  Slot member_{};
  bool unknown_element_{};
  // The address lies somewhere inside its target, at an offset nobody knows.
  bool drifts_{};
  // The number that decides that offset if only one does, and the bytes in each step.
  int shift_{};
  std::int64_t step_{};
  bool unknown_length_{};
  // Byte range of the array member this address was formed from, if any.
  std::int64_t low_{}, high_{-1};
  // The number for the length of a view, once it is known or something asked for it.
  int size_{};
};
struct Storage
{
  Family family_{};
  bool freed_{}, ended_{}, external_{}, unknown_{}, transferred_{};
  std::vector<Note> history_;
  std::map<std::pair<std::int64_t, int>, int> fields_{};
  // The bytes that a member slot occupies, from its offset to its end.
  std::map<int, std::pair<std::int64_t, std::int64_t>> extents_{};
  ByteText text_{};
  // Numbers last read from or written to an element, by offset and width.
  std::map<std::int64_t, std::pair<int, Value>> cells_{};
  // The unknown length of the text at an offset, by element width. Asking again
  // without a write in between gives the same number.
  std::map<std::pair<std::int64_t, int>, int> lengths_{};
  // Byte ranges of objects ended by an explicit destructor call. The storage survives.
  std::map<std::int64_t, std::int64_t> dead_objects_{};
  // A global array, which any function without a visible body may change.
  bool shared_{};
  bool use_reported_{}, bounds_reported_{};
  // Steps at which the storage appeared and became invalid.
  int born_{}, died_{};
  // Step of the last string operation on a global array.
  int written_{};
  bool heap_destructor_{};
  int binding_{};
  int element_bytes_{};
  std::int64_t capacity_{};
  std::optional<std::int64_t> bytes_{};
};
struct Forks
{
  int count_{};
  bool last_{};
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
  std::map<int, Forks> forks_{};
  Location call_{};
  int entered_{};
};
struct OriginInfo
{
  Location at_;
  std::string function_;
  std::string symbol_;
  Family family_{};
  bool vector_{};
  bool unknown_{};
  bool announced_{};
  bool routine_local_{};
};
struct State
{
  explicit State(const Numbers &p_numbers) : decisions_(p_numbers)
  {
  }
  Decisions decisions_;
  std::vector<Frame> frames_;
  std::vector<Value> slots_{{}};
  std::vector<Storage> memory_{{}};
  std::map<int, int> globals_;
  std::set<int> exposed_;
  std::set<int> unresolved_pointers_;
  std::vector<Note> guards_;
  int step_{};
  int next_group_{1};
  bool stop_{};
  bool unnamed_enum_{};
  bool uncertain_bounds_{};
  // Set once something on this path may have released or stored an allocation unseen.
  bool blind_{};
  // Set when two results of one opaque function decided this path. They may be equal.
  bool correlated_{};
  std::map<int, int> origins_;
  // Objects behind unknown pointers, so that copies of one pointer share one object.
  std::map<int, int> pointees_;
  std::map<int, int> decided_origins_;
  std::map<int, int> arrays_;
  // Characters read from a string of known length, and searches in one. The
  // engine knows how long the string is but not what it says.
  std::set<int> contents_;
  bool uncertain_text_{};
  // Bounded opt-in lifetime evidence for this path; stays empty unless enabled.
  std::vector<EvidenceEvent> evidence_;
  std::vector<OriginInfo> origin_info_;
  std::set<int> field_slots_;
  std::map<int, std::string> slot_names_;
  bool evidence_truncated_{};
};
// An unresolved pointer reference can designate any exposed pointer slot or
// another unresolved reference. A write invalidates those alternatives in both
// directions, but leaves independent copies of the pointer value intact.
void InvalidateAliases(State &p_state, Numbers &p_numbers, int p_written)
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
      p_state.slots_[p_slot] = Value{.predicate_ = p_numbers.Fresh()};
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
void ForgetNumbers(Storage &p_block)
{
  p_block.cells_.clear();
  p_block.lengths_.clear();
}
void ReplaceCells(Storage &p_block, std::int64_t p_begin, std::int64_t p_end)
{
  std::erase_if(p_block.cells_, [&](const auto &p_cell)
                { return p_cell.first < p_end && p_cell.first + p_cell.second.first > p_begin; });
}
void ForgetCells(Storage &p_block, std::int64_t p_begin, std::int64_t p_end)
{
  ReplaceCells(p_block, p_begin, p_end);
  p_block.lengths_.clear();
}
constexpr std::int64_t kHighest = std::numeric_limits<std::int64_t>::max();
// Arithmetic happens in int or in the wider operand type, whatever the result is put in.
int ArithmeticType(int p_left, int p_right)
{
  const auto promote = [](int p_type) { return p_type && std::abs(p_type) < 32 ? -32 : p_type; };
  const auto left = promote(p_left), right = promote(p_right);
  if (std::abs(left) == std::abs(right))
  {
    return std::max(left, right);
  }
  return std::abs(left) > std::abs(right) ? left : right;
}
Wide Floor(Wide p_value, Wide p_step)
{
  return p_value / p_step - (p_value % p_step < 0);
}
std::optional<std::int64_t> Narrowed(const std::optional<Wide> &p_value)
{
  const bool fits = p_value && *p_value >= INT64_MIN && *p_value <= INT64_MAX;
  return fits ? std::optional(static_cast<std::int64_t>(*p_value)) : std::nullopt;
}
Slot Binding(const Storage &p_block, const Value &p_address)
{
  if (p_address.drifts_)
  {
    return 0;
  }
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
struct Range
{
  std::int64_t low_{};
  std::optional<std::int64_t> high_;
};
// An array member ends before its object does.
Range Bounds(const Storage &p_block, const Value &p_address)
{
  if (p_address.high_ < 0)
  {
    return {0, p_block.bytes_};
  }
  return {p_address.low_, p_address.high_};
}
// A member is keyed by the object that declares it, which can start at the same
// offset as one of its other members.
bool Within(const Storage &p_block, std::int64_t p_offset, int p_slot, std::int64_t p_begin,
            std::int64_t p_end)
{
  if (const auto it = p_block.extents_.find(p_slot); it != p_block.extents_.end())
  {
    return it->second.first >= p_begin && it->second.second <= p_end;
  }
  return p_offset >= p_begin && p_offset < p_end;
}
// Code that steps back out of a member is looking for the object around it.
void LeaveMember(const Storage &p_block, Value &p_address, std::int64_t p_step)
{
  if (const auto it = p_block.extents_.find(p_address.member_);
      p_step && p_address.member_ && it != p_block.extents_.end())
  {
    // The address named a member. After a step only its place in the object counts.
    p_address.offset_ = it->second.first + p_step;
    p_address.member_ = 0;
  }
  if (p_address.offset_ < p_address.low_)
  {
    p_address.low_ = 0;
    p_address.high_ = -1;
  }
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
  if (const Note note{p_location, p_text};
      !p_storage.history_.empty() && p_storage.history_.back() == note)
  {
    return;
  }
  if (p_storage.history_.size() >= 10)
  {
    p_storage.history_.erase(p_storage.history_.begin() + 1);
  }
  p_storage.history_.push_back({p_location, p_text});
}
const char *AllocateAction(Family p_family, bool p_resize)
{
  if (p_resize)
  {
    return "reallocate_c";
  }
  switch (p_family)
  {
  case Family::Scalar:
    return "allocate_scalar";
  case Family::Array:
    return "allocate_array";
  case Family::C:
    return "allocate_c";
  case Family::Managed:
    return "allocate_managed";
  case Family::Stack:
    return "allocate_stack";
  case Family::Static:
    return "allocate_static";
  case Family::External:
    return "origin_external";
  case Family::None:
    break;
  }
  return "allocate";
}
const char *OriginAction(const OriginInfo &p_info)
{
  if (p_info.vector_)
  {
    return "origin_vector";
  }
  if (p_info.unknown_)
  {
    return "origin_unknown";
  }
  switch (p_info.family_)
  {
  case Family::Stack:
    return "origin_stack";
  case Family::Static:
    return "origin_static";
  case Family::External:
    return "origin_external";
  case Family::Scalar:
    return "allocate_scalar";
  case Family::Array:
    return "allocate_array";
  case Family::C:
    return "allocate_c";
  case Family::Managed:
    return "allocate_managed";
  case Family::None:
    break;
  }
  return "origin_unknown";
}
const char *DeleteAction(Family p_family)
{
  switch (p_family)
  {
  case Family::Scalar:
    return "delete_scalar";
  case Family::Array:
    return "delete_array";
  case Family::C:
    return "free_c";
  case Family::None:
  case Family::Stack:
  case Family::Static:
  case Family::Managed:
  case Family::External:
    break;
  }
  return "release";
}
class Engine final
{
public:
  Engine(const Program &p_program, bool p_trace, bool p_evidence)
      : program_(&p_program), trace_(p_trace), evidence_(p_evidence)
  {
  }
  Report Run(int p_entry);

private:
  const Program *program_;
  bool trace_;
  bool evidence_;
  Location current_at_{};
  Numbers numbers_;
  std::deque<State> queue_;
  Report report_;
  int paths_{};
  int cleanup_depth_{};
  void EndFields(State &p_state, int p_id, const Location &p_at);
  int completed_{};
  std::string CurrentFunction(const State &p_state) const;
  bool HasNames(const State &p_state) const;
  std::string SlotName(const State &p_state, Slot p_ir_slot, int p_runtime_slot) const;
  void RegisterOrigin(State &p_state, int p_target, const Location &p_at, std::string p_function,
                      std::string p_symbol, Family p_family, bool p_routine_local, bool p_announced,
                      bool p_vector = false, bool p_unknown = false);
  void PushEvent(State &p_state, const Location &p_at, std::string p_function, std::string p_action,
                 std::string p_symbol, int p_target, int p_group);
  void EnsureOrigin(State &p_state, int p_target);
  bool RoutineLocal(const State &p_state, int p_target) const;
  bool TrackedTarget(const State &p_state, int p_target) const;
  void RecordEvent(State &p_state, const Location &p_at, std::string p_action, std::string p_symbol,
                   int p_target = 0, int p_group = 0);
  void Gap(State &p_state, const std::string &p_reason);
  void Abandon(State &p_state, const std::string &p_reason);
  void Reachable(State &p_state, const Value &p_address, int p_number, Wide p_first, Wide p_end,
                 const std::string &p_what, const Location &p_at);
  void Access(State &p_state, const Value &p_address, std::optional<std::int64_t> p_offset,
              std::optional<std::int64_t> p_width, const Location &p_at);
  void AccessElement(State &p_state, const Instruction &p_op, const Value &p_address);
  TextLength Measure(State &p_state, const Value &p_address, int p_width, const Location &p_at);
  void Text(State &p_state, const Instruction &p_op, const Value &p_address);
  void Fill(State &p_state, const Instruction &p_op, const Value &p_address);
  void CopyText(State &p_state, const Instruction &p_op, const Value &p_to, const Value &p_from);
  void Format(State &p_state, const Instruction &p_op, const Value &p_to, int p_out);
  void Construct(State &p_state, const Instruction &p_op, const Value &p_address, int p_out);
  void Store(State &p_state, const Instruction &p_op, Value p_address, int p_source);
  bool Materialize(State &p_state, int p_slot, const Location &p_at);
  void Forget(State &p_state, int p_slot);
  void Opaque(State &p_state, const Instruction &p_op, int p_out);
  void Test(State &p_state, const Instruction &p_op, int p_out, int p_left, int p_right);
  void ComparePointers(State &p_state, const std::string &p_op, int p_out, const Value &p_left,
                       const Value &p_right);
  std::optional<std::int64_t> Known(const State &p_state, const Value &p_value) const;
  std::optional<Wide> Exact(const State &p_state, const Value &p_value) const;
  Value Result(const std::optional<Wide> &p_result);
  // The unknown number in a slot, which gets one if it has none yet.
  int Number(State &p_state, int p_slot);
  void Limit(State &p_state, int p_slot, int p_domain);
  int Cast(const State &p_state, int p_number, int p_type);
  bool Contents(const State &p_state, int p_predicate) const;
  void Resolve(State &p_state, int p_slot, const Location &p_at);
  // The object behind a pointer, including one that could still be null.
  int Target(const State &p_state, const Value &p_value) const;
  void Alias(State &p_state, const Instruction &p_op, int p_source, int p_out);
  void Convert(State &p_state, const Instruction &p_op, int p_source, int p_out);
  void Compound(State &p_state, const Instruction &p_op, int p_source, int p_right, int p_out);
  void Arithmetic(State &p_state, const Instruction &p_op, int p_left, int p_right, int p_out);
  void Share(State &p_state, const Function &p_function, const Frame &p_frame);
  bool Suspect(State &p_state);
  int Measured(State &p_state, const Value &p_address, int p_width, std::int64_t p_minimum);
  int Size(State &p_state, int p_slot, Kind p_kind, const Location &p_at);
  void View(State &p_state, const Instruction &p_op, int p_source, int p_count, int p_out);
  void CopyBytes(State &p_state, const Value &p_to, const Value &p_from, std::int64_t p_bytes);
  bool CopyPointers(State &p_state, const Value &p_to, const Value &p_from, int p_width,
                    std::int64_t p_bytes);
  void Vector(State &p_state, const Instruction &p_op, int p_source, int p_right, int p_out);
  void Queue(State p_state);
  void Enter(State &p_state, int p_id, int p_destination, const std::vector<int> &p_args);
  void Execute(State &p_state, const Instruction &p_op);
  void Exit(State &p_state, const Instruction &p_op, Value p_result);
  void ReportBug(State &p_state, const Location &p_at, int p_rule, const std::string &p_text,
                 int p_target, PathAction p_action = PathAction::Stop);
  // Set while an operation relies on what a string already holds.
  bool on_text_{};
  void Allocate(State &p_state, const Instruction &p_op, int p_out, Value p_old);
  void Free(State &p_state, Value p_value, Family p_family, const Location &p_at,
            const std::string &p_symbol = {});
  void Drop(State &p_state, int p_slot, const Location &p_at, std::string p_symbol = {},
            bool p_is_field = false);
  void SetOwner(State &p_state, int p_slot, Value p_value, const Instruction &p_op);
  void Escape(State &p_state, Value p_value, bool p_opaque);
  void InvalidateExposed(State &p_state);
  void EscapeFields(State &p_state);
  void Branch(State &p_state, const Instruction &p_op, int p_source);
};

// No numbers were found that lead here. The checks on the way may exclude each other.
constexpr const char *kUnproven = "related conditions";
// These leave every allocation accounted for. Arguments of an opaque call are
// marked individually, and a dropped path has no effect on the ones that remain.
bool Harmless(const std::string &p_gap)
{
  return p_gap == "external scalar call" || p_gap == "unnamed enum value" ||
         p_gap == "opaque call" || p_gap == "call depth limit" || p_gap == "loop unrolling" ||
         p_gap == "path limit" || p_gap == "unknown string length" ||
         p_gap == "unknown string contents" || p_gap == "exception handler" || p_gap == kUnproven;
}
std::string Engine::CurrentFunction(const State &p_state) const
{
  return !evidence_ || p_state.frames_.empty()
             ? std::string{}
             : program_->at(p_state.frames_.back().function_).name_;
}
bool Engine::HasNames(const State &p_state) const
{
  return !p_state.frames_.empty() && !program_->at(p_state.frames_.back().function_).names_.empty();
}
std::string Engine::SlotName(const State &p_state, Slot p_ir_slot, int p_runtime_slot) const
{
  if (!p_state.frames_.empty())
  {
    const auto &frame = p_state.frames_.back();
    const auto &names = program_->at(frame.function_).names_;
    if (p_ir_slot > 0)
    {
      if (const auto it = names.find(p_ir_slot); it != names.end())
      {
        return it->second;
      }
    }
    if (p_runtime_slot > 0)
    {
      if (const auto it = p_state.slot_names_.find(p_runtime_slot); it != p_state.slot_names_.end())
      {
        return it->second;
      }
      for (const auto &[slot, name] : names)
      {
        if (slot > 0 && static_cast<size_t>(slot) < frame.slots_.size() &&
            frame.slots_[slot] == p_runtime_slot)
        {
          return name;
        }
      }
    }
  }
  else if (p_runtime_slot > 0)
  {
    if (const auto it = p_state.slot_names_.find(p_runtime_slot); it != p_state.slot_names_.end())
    {
      return it->second;
    }
  }
  return {};
}
void Engine::RegisterOrigin(State &p_state, int p_target, const Location &p_at,
                            std::string p_function, std::string p_symbol, Family p_family,
                            bool p_routine_local, bool p_announced, bool p_vector, bool p_unknown)
{
  if (!evidence_ || p_target <= 0)
  {
    return;
  }
  if (static_cast<size_t>(p_target) >= p_state.origin_info_.size())
  {
    p_state.origin_info_.resize(static_cast<size_t>(p_target) + 1);
  }
  p_state.origin_info_[p_target] =
      OriginInfo{p_at,      std::move(p_function), std::move(p_symbol), p_family, p_vector,
                 p_unknown, p_announced,           p_routine_local};
}
void Engine::PushEvent(State &p_state, const Location &p_at, std::string p_function,
                       std::string p_action, std::string p_symbol, int p_target, int p_group)
{
  if (!evidence_ || p_state.evidence_truncated_)
  {
    return;
  }
  if (!p_state.evidence_.empty())
  {
    const auto &last = p_state.evidence_.back();
    if (last.at_ == p_at && last.function_ == p_function && last.action_ == p_action &&
        last.symbol_ == p_symbol && last.target_ == p_target && last.group_ == p_group)
    {
      return;
    }
  }
  if (p_state.evidence_.size() >= kEvidenceEvents)
  {
    p_state.evidence_truncated_ = true;
    return;
  }
  p_state.evidence_.push_back(
      {p_at, std::move(p_function), std::move(p_action), std::move(p_symbol), p_target, p_group});
}
void Engine::EnsureOrigin(State &p_state, int p_target)
{
  if (!evidence_ || p_target <= 0 || static_cast<size_t>(p_target) >= p_state.origin_info_.size())
  {
    return;
  }
  auto &info = p_state.origin_info_[p_target];
  if (info.announced_)
  {
    return;
  }
  info.announced_ = true;
  info.routine_local_ = false;
  PushEvent(p_state, info.at_, info.function_, OriginAction(info), info.symbol_, p_target, 0);
}
bool Engine::RoutineLocal(const State &p_state, int p_target) const
{
  return p_target > 0 && static_cast<size_t>(p_target) < p_state.origin_info_.size() &&
         p_state.origin_info_[p_target].routine_local_ &&
         !p_state.origin_info_[p_target].announced_;
}
bool Engine::TrackedTarget(const State &p_state, int p_target) const
{
  return p_target > 0 && static_cast<size_t>(p_target) < p_state.origin_info_.size() &&
         p_state.origin_info_[p_target].announced_;
}
void Engine::RecordEvent(State &p_state, const Location &p_at, std::string p_action,
                         std::string p_symbol, int p_target, int p_group)
{
  if (!evidence_)
  {
    return;
  }
  if (p_target > 0)
  {
    EnsureOrigin(p_state, p_target);
  }
  PushEvent(p_state, p_at, CurrentFunction(p_state), std::move(p_action), std::move(p_symbol),
            p_target, p_group);
}
void Engine::Gap(State &p_state, const std::string &p_reason)
{
  report_.gaps_.insert(p_reason);
  p_state.blind_ |= !Harmless(p_reason);
}
// Later operations on this path would act on a wrong state. Other paths are unaffected.
void Engine::Abandon(State &p_state, const std::string &p_reason)
{
  Gap(p_state, p_reason);
  if (evidence_)
  {
    if (!p_state.evidence_truncated_)
    {
      PushEvent(p_state, current_at_, CurrentFunction(p_state), "abandoned", p_reason, 0, 0);
    }
    p_state.evidence_truncated_ = true;
  }
  p_state.stop_ = true;
}
void Engine::ReportBug(State &p_state, const Location &p_at, int p_rule, const std::string &p_text,
                       int p_target, PathAction p_action)
{
  const auto &block = p_state.memory_[p_target];
  auto notes = block.history_;
  // A helper that receives an object already in the wrong state is not at fault.
  // Blame the outermost such call, so that every caller gets a finding of its own.
  const auto since = p_rule == 1 || p_rule == 3  ? block.died_
                     : on_text_ && block.shared_ ? block.written_
                                                 : block.born_;
  auto at = p_at;
  for (const auto &frame : p_state.frames_)
  {
    if (p_target && p_rule != 2 && p_rule != 6 && frame.entered_ > since)
    {
      at = frame.call_;
      notes.push_back({p_at, "reached inside the called function"});
      break;
    }
  }
  if (std::ranges::any_of(report_.findings_, [&](const Finding &p_other)
                          { return p_other.at_ == at && p_other.rule_ == p_rule; }))
  {
    p_state.stop_ |= p_action == PathAction::Stop;
    if (evidence_ && p_action == PathAction::Stop)
    {
      p_state.evidence_truncated_ = true;
    }
    return;
  }
  if (!p_state.decisions_.Possible(p_rule == 6))
  {
    Abandon(p_state, kUnproven);
    return;
  }
  if (evidence_)
  {
    RecordEvent(p_state, at, std::format("CC{:03}", p_rule), "", p_target);
  }
  notes.insert(notes.end(), p_state.guards_.begin(), p_state.guards_.end());
  report_.findings_.push_back({at, p_rule, p_text, std::move(notes)});
  if (p_action == PathAction::Stop)
  {
    p_state.stop_ = true;
    if (evidence_)
    {
      p_state.evidence_truncated_ = true;
    }
  }
}
void Engine::Queue(State p_state)
{
  if (++paths_ > kStates || queue_.size() >= kPending)
  {
    Gap(p_state, "path limit");
    if (evidence_)
    {
      report_.truncated_ = true;
    }
    return;
  }
  queue_.push_back(std::move(p_state));
}
void Engine::Share(State &p_state, const Function &p_function, const Frame &p_frame)
{
  for (const auto &[slot, id, bytes, at] : p_function.arrays_)
  {
    auto &target = p_state.arrays_[id];
    if (!target)
    {
      target = static_cast<int>(p_state.memory_.size());
      // No caller hands this object over, so an error is reported where it happens.
      p_state.memory_.push_back(Storage{.family_ = Family::Static,
                                        .history_ = {{at, "storage acquired here"}},
                                        .shared_ = true,
                                        .born_ = std::numeric_limits<int>::max()});
      std::string name;
      if (evidence_)
      {
        if (const auto it = p_function.names_.find(slot); it != p_function.names_.end())
        {
          name = it->second;
        }
      }
      RegisterOrigin(p_state, target, at, p_function.name_, std::move(name), Family::Static, true,
                     false);
    }
    if (auto &block = p_state.memory_[target]; bytes && !block.bytes_)
    {
      block.bytes_ = bytes;
    }
    p_state.slots_[p_frame.slots_[slot]] = Value{.target_ = target};
  }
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
      p_state.slots_.push_back(Value{.predicate_ = numbers_.Fresh()});
      p_state.exposed_.insert(it->second);
    }
    frame.slots_[slot] = it->second;
  }
  Share(p_state, fn, frame);
  for (size_t i = 0; i < fn.parameters_.size(); ++i)
  {
    const auto &param = fn.parameters_[i];
    const int slot = frame.slots_[param.slot_];
    if (i >= p_args.size())
    {
      p_state.slots_[slot].predicate_ = numbers_.Parameter();
      continue;
    }
    if (param.by_reference_)
    {
      frame.slots_[param.slot_] = p_args[i];
      continue;
    }
    auto &source = p_state.slots_[p_args[i]];
    p_state.slots_[slot] = source;
    // Lowering already constructed the by-value argument, including any copy
    // from a named owner. Its temporary and the parameter are one owner.
    if (Owner(param.kind_))
    {
      source = {};
    }
  }
  frame.entered_ = p_state.frames_.empty() ? 0 : p_state.step_;
  if (!p_state.frames_.empty())
  {
    const auto &caller = p_state.frames_.back();
    frame.call_ = program_->at(caller.function_).code_[caller.pc_ - 1].at_;
  }
  p_state.frames_.push_back(std::move(frame));
}
void Engine::Free(State &p_state, Value p_value, Family p_family, const Location &p_at,
                  const std::string &p_symbol)
{
  if (!p_value.target_)
  {
    return;
  }
  auto &block = p_state.memory_[p_value.target_];
  const bool interior = p_value.offset_ && !p_value.drifts_;
  const auto record_release = [&](bool p_completed = false)
  {
    if (evidence_)
    {
      const auto action = p_value.owns_ ? "release_final" : DeleteAction(p_family);
      const auto count = p_state.evidence_.size();
      RecordEvent(p_state, p_at,
                  p_completed ? std::string(action) : std::string("attempt_") + action, p_symbol,
                  p_value.target_, p_value.owns_ ? p_value.group_ : 0);
      if (!p_completed || p_state.evidence_.size() == count || p_state.evidence_truncated_)
      {
        return;
      }
      // Slots can outlast their last source use. Record identities, never infer future use.
      auto &aliases = p_state.evidence_.back().aliases_;
      const auto collect = [&](int p_slot, const std::string &p_name)
      {
        if (p_slot <= 0 || static_cast<size_t>(p_slot) >= p_state.slots_.size())
        {
          return;
        }
        const auto &slot = p_state.slots_[p_slot];
        if (!slot.owns_ && !slot.weak_observer_ && slot.target_ == p_value.target_ &&
            std::ranges::find(aliases, p_name) == aliases.end())
        {
          aliases.push_back(p_name);
        }
      };
      for (const auto &frame : p_state.frames_)
      {
        const auto &fn = program_->at(frame.function_);
        for (const auto &[id, name] : fn.names_)
        {
          if (id > 0 && static_cast<size_t>(id) < frame.slots_.size())
          {
            if (!p_state.field_slots_.contains(frame.slots_[id]))
            {
              collect(frame.slots_[id], fn.name_ + "::" + name);
            }
          }
        }
      }
      for (const auto &[slot, name] : p_state.slot_names_)
      {
        collect(slot, name);
      }
      constexpr size_t kAliasLimit = 8;
      if (aliases.size() > kAliasLimit)
      {
        aliases.resize(kAliasLimit);
        p_state.evidence_truncated_ = true;
      }
    }
  };
  if (block.family_ == Family::External && !block.unknown_ && !interior && !p_value.member_)
  {
    // The origin is unknown, but the caller's object still ends here.
    record_release(!block.freed_);
    if (block.freed_)
    {
      ReportBug(p_state, p_at, 3, "allocation released twice", p_value.target_);
      return;
    }
    for (const auto &[key, slot] : block.fields_)
    {
      // A destructor may release what the members point to.
      Escape(p_state, p_state.slots_[slot], true);
    }
    auto &released = p_state.memory_[p_value.target_];
    released.freed_ = true;
    released.died_ = p_state.step_;
    released.ended_ = true;
    Remember(released, p_at, "storage released here");
    return;
  }
  if (block.family_ == Family::External ||
      (block.unknown_ && block.family_ != Family::Stack && block.family_ != Family::Static))
  {
    if (!p_value.owns_)
    {
      record_release();
    }
    return;
  }
  if (block.freed_)
  {
    record_release();
    ReportBug(p_state, p_at, 3, "allocation released twice", p_value.target_);
    return;
  }
  if (block.family_ == Family::Stack || block.family_ == Family::Static || interior ||
      p_value.member_)
  {
    record_release();
    ReportBug(p_state, p_at, 4, "release of a non-heap or interior address", p_value.target_);
    return;
  }
  if (p_value.drifts_)
  {
    // Only the start of the allocation can be released, and this may be another place.
    Gap(p_state, "symbolic offset");
  }
  if (block.family_ == Family::Managed && !p_value.owns_)
  {
    record_release();
    ReportBug(p_state, p_at, 8, "manual delete of a shared managed object", p_value.target_);
    return;
  }
  if (block.family_ != p_family)
  {
    record_release();
    ReportBug(p_state, p_at, 5, "allocation and release families differ", p_value.target_);
    return;
  }
  if (!p_value.owns_ &&
      std::ranges::any_of(p_state.slots_, [&](const Value &p_other)
                          { return p_other.owns_ && p_other.target_ == p_value.target_; }))
  {
    record_release();
    ReportBug(p_state, p_at, 8, "manual release while a smart owner remains", p_value.target_);
    return;
  }
  if (block.heap_destructor_)
  {
    Gap(p_state, "heap destructor");
    if (evidence_)
    {
      RecordEvent(p_state, p_at, "unmodeled", "heap destructor");
    }
  }
  record_release(true);
  block.freed_ = true;
  block.ended_ = true;
  block.died_ = p_state.step_;
  EndFields(p_state, p_value.target_, p_at);
  Remember(block, p_at, p_value.owns_ ? "last owner released the object" : "storage released here");
}
void Engine::EndFields(State &p_state, int p_id, const Location &p_at)
{
  if (cleanup_depth_ >= 64)
  {
    Abandon(p_state, "field cleanup depth");
    return;
  }
  ++cleanup_depth_;
  auto &fields = p_state.memory_[p_id].fields_;
  for (auto item = fields.rbegin(); item != fields.rend() && !p_state.stop_; ++item)
  {
    Drop(p_state, item->second, p_at,
         evidence_ ? SlotName(p_state, 0, item->second) : std::string{}, true);
  }
  --cleanup_depth_;
}
void Engine::Drop(State &p_state, int p_slot, const Location &p_at, std::string p_symbol,
                  bool p_is_field)
{
  const auto old = p_state.slots_[p_slot];
  p_state.slots_[p_slot] = {};
  if (!old.target_ || !old.owns_)
  {
    return;
  }
  if (evidence_ && p_symbol.empty())
  {
    p_symbol = SlotName(p_state, 0, p_slot);
  }
  const bool is_field = p_is_field || (evidence_ && p_state.field_slots_.contains(p_slot));
  auto &block = p_state.memory_[old.target_];
  if (block.external_ || std::ranges::any_of(p_state.slots_, [&](const Value &p_v)
                                             { return p_v.owns_ && p_v.group_ == old.group_; }))
  {
    Remember(block, p_at, "owner released, another holder may remain");
    if (evidence_ && (is_field || !p_symbol.empty() || !HasNames(p_state)))
    {
      RecordEvent(p_state, p_at, "drop", p_symbol, old.target_, old.group_);
    }
    return;
  }
  Free(p_state, old, block.family_, p_at, p_symbol);
}
void Engine::SetOwner(State &p_state, int p_slot, Value p_value, const Instruction &p_op)
{
  const auto old = p_state.slots_[p_slot];
  const bool was_owning = p_value.owns_;
  const std::string slot_symbol = evidence_ ? SlotName(p_state, p_op.out_, p_slot) : std::string{};
  const bool is_field = evidence_ && p_state.field_slots_.contains(p_slot);
  if (p_op.op_ == Op::Reset && !p_op.a_)
  {
    p_value = Value{.integer_ = 0};
  }
  if (p_op.op_ == Op::Reset && p_op.kind_ == Kind::Unique)
  {
    p_value.deleter_ = old.deleter_ != Family::None ? old.deleter_ : p_op.family_;
    if (p_value.target_ && p_value.deleter_ == Family::None)
    {
      Abandon(p_state, "custom deleter");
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
  else if (p_op.text_ == "adopt" && p_value.integer_ == 0)
  {
    // shared_ptr<T>(static_cast<T *>(nullptr)) owns a control block, even
    // though get() is null. The nullptr_t overload creates an empty handle.
    p_value.group_ = p_state.next_group_++;
    p_value.owns_ = true;
    p_value.shared_ = true;
  }
  p_state.slots_[p_slot] = p_value;
  if (evidence_ && p_op.op_ != Op::Allocate && p_value.owns_)
  {
    if (p_op.op_ == Op::LockWeak)
    {
      RecordEvent(p_state, p_op.at_, "lock_weak", slot_symbol, p_value.target_, p_value.group_);
    }
    else if (!was_owning)
    {
      RecordEvent(p_state, p_op.at_,
                  p_op.kind_ == Kind::Shared ? "acquire_shared" : "acquire_unique", slot_symbol,
                  p_value.target_, p_value.group_);
    }
    else if (p_value.target_ && (is_field || !slot_symbol.empty() || !HasNames(p_state)))
    {
      if (p_op.op_ == Op::Move)
      {
        // Lowering may move a temporary created by a source-level copy.
        const bool named = !SlotName(p_state, p_op.a_, 0).empty();
        const auto action = p_op.kind_ == Kind::Shared ? (named ? "move_shared" : "bind_shared")
                                                       : (named ? "move_unique" : "bind_unique");
        RecordEvent(p_state, p_op.at_, action, slot_symbol, p_value.target_, p_value.group_);
      }
      else if (p_op.op_ == Op::Copy && p_op.kind_ == Kind::Shared)
      {
        RecordEvent(p_state, p_op.at_, "copy_shared", slot_symbol, p_value.target_, p_value.group_);
      }
    }
  }
  if (old.owns_)
  {
    p_state.slots_.push_back(old);
    Drop(p_state, static_cast<int>(p_state.slots_.size() - 1), p_op.at_, slot_symbol, is_field);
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
        Abandon(p_state, size ? "zero size realloc" : "unknown realloc size");
        return;
      }
      const auto old_symbol =
          evidence_ ? SlotName(p_state, p_op.a_, p_state.frames_.back().slots_[p_op.a_])
                    : std::string{};
      Free(p_state, p_old, Family::C, p_op.at_, old_symbol);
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
  p_state.memory_.back().born_ = p_state.step_;
  p_state.memory_.back().heap_destructor_ = p_op.heap_destructor_;
  const bool routine_local = p_op.op_ == Op::Local;
  const std::string out_symbol = evidence_ ? SlotName(p_state, p_op.out_, p_out) : std::string{};
  RegisterOrigin(p_state, id, p_op.at_, CurrentFunction(p_state), out_symbol, p_op.family_,
                 routine_local, !routine_local);
  const auto old = p_old.target_;
  if (p_op.op_ == Op::Resize && old && !p_old.member_ && !p_old.offset_ && !p_old.drifts_ &&
      !p_state.memory_[old].unknown_)
  {
    // What fits in the new block keeps its contents.
    const auto bytes = p_state.slots_[p_state.frames_.back().slots_[p_op.b_]].integer_;
    auto &block = p_state.memory_.back();
    block.text_.CopyFrom(p_state.memory_[old].text_, 0, 0, bytes.value_or(0));
    block.cells_ = p_state.memory_[old].cells_;
    ForgetCells(block, bytes.value_or(0), kHighest);
  }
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
  if (evidence_ && !routine_local)
  {
    const int group = Owner(p_op.kind_) ? p_state.slots_[p_out].group_ : 0;
    PushEvent(p_state, p_op.at_, CurrentFunction(p_state),
              AllocateAction(p_op.family_, p_op.op_ == Op::Resize), out_symbol, id, group);
  }
}
// The slot may or may not hold a new value. A later decision on it must not be
// treated as independent of an earlier one.
void Engine::Forget(State &p_state, int p_slot)
{
  auto &value = p_state.slots_[p_slot];
  if (const auto old = value.predicate_; old)
  {
    if (p_state.decisions_.Touches(old))
    {
      p_state.decided_origins_.try_emplace(-p_slot, old);
    }
  }
  value = Value{.predicate_ = numbers_.Fresh()};
  p_state.origins_[value.predicate_] = -p_slot;
}
// Gives an unknown pointer an object of its own, once the program relies on it.
bool Engine::Materialize(State &p_state, int p_slot, const Location &p_at)
{
  auto &value = p_state.slots_[p_slot];
  if (value.target_)
  {
    return true;
  }
  if (value.integer_ || value.failed_ || value.inverted_ || value.member_ || !p_slot)
  {
    return false;
  }
  if (!value.predicate_)
  {
    value.predicate_ = numbers_.Fresh();
  }
  const auto key = value.predicate_;
  const auto known = p_state.decisions_.Truth(key);
  if (known == false)
  {
    return false;
  }
  if (!known)
  {
    p_state.decisions_.Decide(key, true);
  }
  auto &object = p_state.pointees_[key];
  if (!object)
  {
    object = static_cast<int>(p_state.memory_.size());
    p_state.memory_.push_back(Storage{
        .family_ = Family::External, .history_ = {{p_at, kUnknownOrigin}}, .born_ = p_state.step_});
    RegisterOrigin(p_state, object, p_at, CurrentFunction(p_state),
                   evidence_ ? SlotName(p_state, 0, p_slot) : std::string{}, Family::External,
                   false, false, false, true);
  }
  value.target_ = object;
  return true;
}
int Engine::Target(const State &p_state, const Value &p_value) const
{
  if (p_value.target_ || p_value.integer_ || !p_value.predicate_)
  {
    return p_value.target_;
  }
  const auto it = p_state.pointees_.find(p_value.predicate_);
  const bool null = p_state.decisions_.Truth(p_value.predicate_) == false;
  return it == p_state.pointees_.end() || null ? 0 : it->second;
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
    if (Target(p_state, slot))
    {
      pending.push_back(slot);
    }
    const auto deleter = slot.deleter_;
    Forget(p_state, binding);
    slot.deleter_ = deleter;
  };
  while (!pending.empty())
  {
    auto value = pending.back();
    pending.pop_back();
    value.target_ = Target(p_state, value);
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
    block.text_.Clear();
    ForgetNumbers(block);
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
    Forget(p_state, p_slot);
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
      if (const auto target = Target(p_state, value);
          target && !p_state.memory_[target].transferred_)
      {
        Escape(p_state, value, false);
        reachable.push_back(target);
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
  const std::string fn_name = evidence_ ? fn.name_ : std::string{};
  const std::string ret_symbol =
      evidence_ && p_op.a_ ? SlotName(p_state, p_op.a_, frame.slots_[p_op.a_]) : std::string{};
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
    block.died_ = p_state.step_;
    Remember(block, p_op.at_, "stack allocation expired here");
    if (evidence_ && TrackedTarget(p_state, id))
    {
      PushEvent(p_state, p_op.at_, fn_name, "destroy_stack", p_state.origin_info_[id].symbol_, id,
                0);
    }
  }
  p_state.frames_.pop_back();
  // Field slots may belong to a caller object even when first accessed in a helper.
  auto &unresolved = p_state.unresolved_pointers_;
  unresolved.erase(unresolved.lower_bound(base), unresolved.lower_bound(base + fn.slots_));
  std::fill_n(p_state.slots_.begin() + base, fn.slots_, Value{});
  if (evidence_ && fn.boolean_result_ &&
      std::ranges::any_of(fn.parameters_, [](const Parameter &p_param)
                          { return p_param.kind_ != Kind::Plain || p_param.by_reference_; }))
  {
    const auto result = Known(p_state, p_result);
    PushEvent(p_state, p_op.at_, fn_name,
              !result   ? "return_unknown"
              : *result ? "return_true"
                        : "return_false",
              "", 0, 0);
  }
  if (evidence_ && fn.result_ != Kind::Plain)
  {
    const int ret_target = Target(p_state, p_result);
    if (ret_target || p_result.group_ || (p_result.integer_ == 0 && !p_state.frames_.empty()))
    {
      if (ret_target > 0)
      {
        EnsureOrigin(p_state, ret_target);
      }
      PushEvent(p_state, p_op.at_, fn_name, "return", ret_symbol, ret_target,
                p_result.owns_ ? p_result.group_ : 0);
    }
  }
  if (p_result.target_ &&
      (fn.result_ == Kind::Borrow || fn.result_ == Kind::Raw || fn.result_ == Kind::Reference))
  {
    auto &block = p_state.memory_[p_result.target_];
    if (block.ended_ && !block.unknown_)
    {
      // On targets that copy invalid pointer values the caller can still use
      // the same address, even when its storage ended by leaving scope.
      const bool propagate = fn.result_ == Kind::Raw && !p_state.frames_.empty();
      ReportBug(p_state, p_op.at_, 2, "returned borrow outlives its target", p_result.target_,
                propagate ? PathAction::Continue : PathAction::Stop);
      if (!propagate)
      {
        return;
      }
      Remember(block, p_op.at_,
               block.freed_ ? "released address returned here" : "expired address returned here");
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
      RegisterOrigin(p_state, p_result.target_, p_op.at_, fn_name, "", Family::Stack, true, false);
    }
    p_state.slots_[dest] = p_result;
    return;
  }
  ++completed_;
  Escape(p_state, p_result, false);
  EscapeFields(p_state);
  if (p_state.unnamed_enum_ || p_state.blind_ || p_state.correlated_)
  {
    return;
  }
  for (size_t i = 1; i < p_state.memory_.size(); ++i)
  {
    const auto &block = p_state.memory_[i];
    if (block.family_ == Family::External || block.family_ == Family::Stack ||
        block.family_ == Family::Static || block.freed_ || block.external_ || block.transferred_ ||
        block.unknown_)
    {
      continue;
    }
    ReportBug(p_state, p_op.at_, 6, "allocation lost on exit", static_cast<int>(i),
              PathAction::Continue);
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
    value.predicate_ = numbers_.Fresh();
  }
  const int key = value.predicate_;
  if (const auto known = p_state.decisions_.Truth(key); known)
  {
    if (*known == value.inverted_)
    {
      frame.pc_ = p_op.number_;
    }
    return;
  }
  const auto subject = numbers_.IsTruth(key) ? numbers_.At(key).source_ : key;
  if (const auto origin = p_state.origins_.find(subject); origin != p_state.origins_.end())
  {
    const auto [it, fresh] = p_state.decided_origins_.try_emplace(origin->second, subject);
    p_state.correlated_ |= !fresh && it->second != subject;
  }
  // One of the two outcomes may contradict what the string says.
  p_state.uncertain_text_ |= Contents(p_state, subject);
  auto &forks = frame.forks_[frame.pc_ - 1];
  if (++forks.count_ > kUnrolls)
  {
    // Every earlier decision here was the one that came back to this point.
    Gap(p_state, "loop unrolling");
    const bool taken = !forks.last_;
    p_state.decisions_.Decide(key, taken != value.inverted_);
    p_state.stop_ |= p_state.decisions_.Contradictory();
    forks = {};
    if (!taken)
    {
      frame.pc_ = p_op.number_;
    }
    return;
  }
  const bool repeated = forks.count_ > 1;
  const bool last = std::exchange(forks.last_, true);
  State other = p_state;
  other.frames_.back().forks_[frame.pc_ - 1].last_ = false;
  // The bound that ends an unknown loop may keep the index in range.
  // Not so for a bound that outside input chooses freely.
  const bool bounded = repeated && !p_state.decisions_.Tainted(subject);
  other.uncertain_bounds_ |= bounded && !last;
  p_state.uncertain_bounds_ |= bounded && last;
  other.frames_.back().pc_ = p_op.number_;
  const bool truth = !value.inverted_;
  other.decisions_.Decide(key, !truth);
  other.guards_.push_back({p_op.at_, "condition is false"});
  if (!other.decisions_.Contradictory())
  {
    Queue(std::move(other));
  }
  p_state.decisions_.Decide(key, truth);
  p_state.guards_.push_back({p_op.at_, "condition is true"});
  p_state.stop_ |= p_state.decisions_.Contradictory();
}
// The value of an unknown number once the decisions on this path leave only one.
std::optional<Wide> Engine::Exact(const State &p_state, const Value &p_value) const
{
  if (p_value.integer_ || !p_value.predicate_ || p_value.target_)
  {
    return p_value.integer_;
  }
  if (p_value.inverted_)
  {
    // The value is whether the number is zero.
    const auto truth = p_state.decisions_.Truth(p_value.predicate_);
    return truth ? std::optional<Wide>(!*truth) : std::nullopt;
  }
  const auto range = p_state.decisions_.Span(p_value.predicate_);
  return range.low_ == range.high_ ? std::optional(range.low_) : std::nullopt;
}
std::optional<std::int64_t> Engine::Known(const State &p_state, const Value &p_value) const
{
  return Narrowed(Exact(p_state, p_value));
}
// A result as a value, or an unknown one if there is none.
Value Engine::Result(const std::optional<Wide> &p_result)
{
  const auto integer = Narrowed(p_result);
  return Value{.integer_ = integer,
               .predicate_ = integer || !p_result ? 0 : numbers_.Constant(*p_result)};
}
int Engine::Number(State &p_state, int p_slot)
{
  auto &value = p_state.slots_[p_slot];
  if (!p_slot || value.target_ || value.integer_)
  {
    return numbers_.Fresh();
  }
  if (!value.predicate_)
  {
    value.predicate_ = numbers_.Fresh();
  }
  return value.inverted_ ? numbers_.Compute(Operation::Not, value.predicate_, 0, 1)
                         : value.predicate_;
}
void Engine::Limit(State &p_state, int p_slot, int p_domain)
{
  const auto &value = p_state.slots_[p_slot];
  if (p_slot && p_domain && std::abs(p_domain) != 1 && !value.target_ && !value.integer_ &&
      !value.inverted_ && !value.failed_ && !value.member_)
  {
    numbers_.SetType(Number(p_state, p_slot), p_domain);
  }
}
int Engine::Cast(const State &p_state, int p_number, int p_type)
{
  return Inside(p_state.decisions_.Span(p_number), TypeRange(p_type))
             ? p_number
             : numbers_.Compute(Operation::Cast, p_number, 0, p_type);
}
bool Engine::Contents(const State &p_state, int p_predicate) const
{
  return p_state.contents_.contains(numbers_.At(p_predicate).root_);
}
void Engine::ComparePointers(State &p_state, const std::string &p_op, int p_out,
                             const Value &p_left, const Value &p_right)
{
  auto &result = p_state.slots_[p_out];
  const auto null = [](const Value &p_value) { return !p_value.target_ && p_value.integer_ == 0; };
  // A released address can be reused, and two unknown objects can be the same one.
  const auto distinct = [&](const Value &p_value)
  {
    const auto &block = p_state.memory_[p_value.target_];
    return p_value.target_ && !block.ended_ && block.family_ != Family::External &&
           block.family_ != Family::Static;
  };
  std::optional<std::int64_t> difference;
  if (null(p_left) && null(p_right))
  {
    difference = 0;
  }
  else if (p_left.target_ && p_left.target_ == p_right.target_ && !p_left.member_ &&
           !p_right.member_ && !p_left.drifts_ && !p_right.drifts_)
  {
    difference = p_left.offset_ - p_right.offset_;
  }
  else if (p_op == "==" || p_op == "!=")
  {
    const auto known = (null(p_left) && p_right.target_) || (null(p_right) && p_left.target_) ||
                       (p_left.target_ != p_right.target_ && distinct(p_left) && distinct(p_right));
    if (known)
    {
      difference = 1;
    }
  }
  if (!difference)
  {
    result = Value{.predicate_ = numbers_.Fresh()};
    Gap(p_state, "symbolic comparison");
    return;
  }
  const auto n = *difference;
  result = Value{.integer_ = p_op == "=="   ? n == 0
                             : p_op == "!=" ? n != 0
                             : p_op == "<"  ? n < 0
                             : p_op == "<=" ? n <= 0
                             : p_op == ">"  ? n > 0
                                            : n >= 0};
}
void Engine::Test(State &p_state, const Instruction &p_op, int p_out, int p_left, int p_right)
{
  auto &slots = p_state.slots_;
  const Value a = slots[p_left], b = slots[p_right];
  if (p_op.kind_ == Kind::Raw && p_right)
  {
    ComparePointers(p_state, p_op.text_, p_out, a, b);
    return;
  }
  const auto exact = [&](const Value &p_value)
  {
    return p_value.target_ || p_op.kind_ == Kind::Raw ? std::optional<Wide>(p_value.integer_)
                                                      : Exact(p_state, p_value);
  };
  auto integer = a.target_ ? std::optional<Wide>(1) : exact(a);
  const auto right = exact(b);
  Wide number = p_op.number_;
  int source = p_left;
  auto op = p_op.text_;
  if (p_right)
  {
    if (!integer && !right)
    {
      const auto type = ArithmeticType(p_op.domain_, p_op.right_domain_);
      const auto first = Cast(p_state, Number(p_state, p_left), type);
      const auto second = Cast(p_state, Number(p_state, p_right), type);
      const bool equal = op == "==" || op == "!=", swapped = op == ">" || op == "<=";
      const auto key = numbers_.Combine(equal ? Operation::Equal : Operation::Less,
                                        swapped ? second : first, swapped ? first : second, 1);
      slots[p_out] = Value{.predicate_ = key, .inverted_ = op == "!=" || op == "<=" || op == ">="};
      if (numbers_.At(first).root_ != numbers_.At(second).root_)
      {
        // Whatever the other side is, someone checked these numbers.
        p_state.decisions_.Trust(key);
        Gap(p_state, "symbolic comparison");
        // How two unknown numbers relate, such as a count and a capacity, often decides
        // which buffer size and index can occur together.
        p_state.uncertain_bounds_ = true;
      }
      return;
    }
    if (right)
    {
      number = *right;
    }
    else
    {
      number = *integer;
      integer = std::nullopt;
      source = p_right;
      op = op == "<" ? ">" : op == ">" ? "<" : op == "<=" ? ">=" : op == ">=" ? "<=" : op;
    }
  }
  if (integer)
  {
    const bool test = (op == "==" || op == "case") ? *integer == number
                      : op == "!="                 ? *integer != number
                      : op == "<"                  ? *integer < number
                      : op == "<="                 ? *integer <= number
                      : op == ">"                  ? *integer > number
                                                   : *integer >= number;
    slots[p_out] = Value{.integer_ = test};
    return;
  }
  const bool equality = op == "==" || op == "!=" || op == "case";
  Value result;
  if (equality && !number && !slots[source].target_)
  {
    Number(p_state, source);
    result = Value{.predicate_ = slots[source].predicate_,
                   .inverted_ = slots[source].inverted_ != (op != "!=")};
  }
  else if (equality)
  {
    const auto subject = Number(p_state, source);
    // Equal to one means true.
    const bool same = number == 1 && Inside(p_state.decisions_.Span(subject), {0, 1});
    result =
        Value{.predicate_ = same ? subject : numbers_.Compute(Operation::Equal, subject, number, 1),
              .inverted_ = op == "!="};
  }
  else
  {
    const bool above = op == "<=" || op == ">";
    result = Value{
        .predicate_ = numbers_.Compute(Operation::Less, Number(p_state, source), number + above, 1),
        .inverted_ = op == ">" || op == ">="};
  }
  const auto truth = p_state.decisions_.Truth(result.predicate_);
  slots[p_out] = truth ? Value{.integer_ = *truth != result.inverted_} : result;
}
// A decision that compared unknown characters may have led here against what the
// string really says.
bool Engine::Suspect(State &p_state)
{
  if (p_state.uncertain_text_)
  {
    Gap(p_state, "unknown string contents");
  }
  return p_state.uncertain_text_;
}
// An unknown index, offset or size is an error when the checks on this path leave no valid
// value, or when outside input can still choose an invalid one.
void Engine::Reachable(State &p_state, const Value &p_address, int p_number, Wide p_first,
                       Wide p_end, const std::string &p_what, const Location &p_at)
{
  auto &block = p_state.memory_[p_address.target_];
  if (!p_number || p_state.uncertain_bounds_ || block.unknown_ || block.ended_ ||
      block.bounds_reported_)
  {
    return;
  }
  const auto interval = p_state.decisions_.Span(p_number);
  const bool never = interval.low_ >= p_end || interval.high_ < p_first;
  const bool input =
      (interval.low_ < p_first || interval.high_ >= p_end) &&
      (p_state.decisions_.Tainted(p_number) || p_state.decisions_.FromComparison(p_number)) &&
      p_state.decisions_.Reaches(p_number, p_first, p_end);
  if (!never && !input && !Inside(interval, {p_first, p_end - 1}) && report_.gaps_.empty() &&
      p_state.decisions_.Unproven(p_number))
  {
    // Nobody can tell whether the number is still wrong here.
    Gap(p_state, kUnproven);
  }
  if ((!never && !input) || Suspect(p_state))
  {
    return;
  }
  const auto [low, high] = Bounds(block, p_address);
  block.bounds_reported_ = true;
  ReportBug(
      p_state, p_at, 9,
      std::format("{} exceeds {}-byte {}",
                  never ? "every " + p_what + " allowed here" : p_what + " from unchecked input",
                  high.value_or(0) - low, p_address.high_ < 0 ? "allocation" : "member"),
      p_address.target_, PathAction::Continue);
}
void Engine::Access(State &p_state, const Value &p_address, std::optional<std::int64_t> p_offset,
                    std::optional<std::int64_t> p_width, const Location &p_at)
{
  if (!p_address.target_ || p_address.member_)
  {
    return;
  }
  auto &block = p_state.memory_[p_address.target_];
  std::int64_t offset{};
  const auto [low, high] = Bounds(block, p_address);
  if (p_address.drifts_ && high && p_offset && p_width && *p_width > 0)
  {
    // How far the address can move in its own steps, in either direction.
    const auto begin = Wide{p_address.offset_} + *p_offset;
    const auto below = low - begin, above = *high - *p_width - begin;
    const bool forward = p_address.step_ > 0;
    const Wide step = std::max<std::int64_t>(1, std::abs(p_address.step_));
    Reachable(p_state, p_address, p_address.shift_, -Floor(forward ? -below : above, step),
              Floor(forward ? above : -below, step) + 1, "offset", p_at);
    return;
  }
  if (p_address.drifts_ || block.unknown_ || block.ended_ || block.bounds_reported_ || !high ||
      !p_offset || !p_width || *p_width <= 0 ||
      __builtin_add_overflow(p_address.offset_, *p_offset, &offset) ||
      (offset >= low && offset <= *high - *p_width) || Suspect(p_state))
  {
    return;
  }
  if (p_state.uncertain_bounds_)
  {
    // A relation that nobody states may keep this path from happening.
    if (report_.gaps_.empty())
    {
      Gap(p_state, kUnproven);
    }
    return;
  }
  block.bounds_reported_ = true;
  ReportBug(p_state, p_at, 9,
            std::format("{}-byte access at offset {} exceeds {}-byte {}", *p_width, offset - low,
                        *high - low, p_address.high_ < 0 ? "allocation" : "member"),
            p_address.target_, PathAction::Continue);
}
void Engine::AccessElement(State &p_state, const Instruction &p_op, const Value &p_address)
{
  const auto &slots = p_state.slots_;
  const auto &frame = p_state.frames_.back();
  if (p_address.failed_)
  {
    if (evidence_)
    {
      RecordEvent(p_state, p_op.at_, "use", SlotName(p_state, p_op.a_, frame.slots_[p_op.a_]));
    }
    ReportBug(p_state, p_op.at_, 7, "null allocation result used", 0);
    return;
  }
  if (!p_address.target_)
  {
    if (evidence_ && !p_address.integer_ && p_address.predicate_)
    {
      RecordEvent(p_state, p_op.at_, "use", SlotName(p_state, p_op.a_, frame.slots_[p_op.a_]));
    }
    return;
  }
  if (evidence_ && !RoutineLocal(p_state, p_address.target_))
  {
    RecordEvent(p_state, p_op.at_, "use", SlotName(p_state, p_op.a_, frame.slots_[p_op.a_]),
                p_address.target_, p_address.owns_ ? p_address.group_ : 0);
  }
  auto &block = p_state.memory_[p_address.target_];
  const auto &index = slots[frame.slots_[p_op.b_]];
  const auto position = p_op.b_ ? Known(p_state, index) : std::optional<std::int64_t>(0);
  const bool member = p_op.text_ == "member";
  std::optional<std::int64_t> offset;
  if (std::int64_t bytes{}; position && !__builtin_mul_overflow(*position, p_op.bytes_, &bytes))
  {
    offset = bytes + (member ? p_op.number_ : 0);
  }
  // Reusing the storage of a destroyed object byte by byte is allowed.
  bool dead = false;
  if (!p_op.extent_ && (member || p_op.bytes_ != 1) && !p_address.member_ && offset &&
      !p_address.drifts_)
  {
    // An access to an object around the dead one can still use its other members.
    const auto begin = p_address.offset_ + *offset;
    const auto it = block.dead_objects_.upper_bound(begin);
    const auto size = p_op.bytes_ ? p_op.bytes_ : std::max(1, p_op.maximum_);
    dead = it != block.dead_objects_.begin() && begin + size <= std::prev(it)->second;
  }
  if ((block.ended_ || dead) && !block.unknown_)
  {
    // Later operations are still meaningful, such as releasing an expired stack
    // address. One report per object is enough for its accesses.
    if (!std::exchange(block.use_reported_, true))
    {
      ReportBug(p_state, p_op.at_, 1, "access after lifetime end", p_address.target_,
                PathAction::Continue);
    }
    return;
  }
  if (!p_op.bytes_ && !p_op.extent_)
  {
    return;
  }
  const auto width = p_op.extent_ ? slots[frame.slots_[p_op.extent_]].integer_
                                  : std::optional<std::int64_t>(p_op.bytes_);
  const auto [low, high] = Bounds(block, p_address);
  const bool measured = high && !p_address.member_;
  if (p_op.b_ && !position && index.predicate_ && p_op.bytes_ && measured)
  {
    const auto number = Number(p_state, frame.slots_[p_op.b_]);
    if (!p_address.drifts_)
    {
      Reachable(p_state, p_address, number, (low - p_address.offset_) / p_op.bytes_,
                (*high - p_address.offset_) / p_op.bytes_, "index", p_op.at_);
    }
    else if (p_state.decisions_.Tainted(number) || p_state.decisions_.Tainted(p_address.shift_))
    {
      Gap(p_state, kUnproven);
    }
    return;
  }
  if (p_op.extent_ && !width && measured)
  {
    const auto size = Number(p_state, frame.slots_[p_op.extent_]);
    if (!p_address.drifts_)
    {
      Reachable(p_state, p_address, size, 0, Wide{*high} - p_address.offset_ + 1, "size", p_op.at_);
    }
    else if (p_state.decisions_.Tainted(size) || p_state.decisions_.Tainted(p_address.shift_))
    {
      Gap(p_state, kUnproven);
    }
    return;
  }
  if (p_op.text_ == "unbounded" && high && !block.unknown_ && !p_address.member_)
  {
    Gap(p_state, "unknown string length");
  }
  Access(p_state, p_address, offset, width, p_op.at_);
}
TextLength Engine::Measure(State &p_state, const Value &p_address, int p_width,
                           const Location &p_at)
{
  if (!p_address.target_ || p_address.member_ || p_address.drifts_ || p_width <= 0)
  {
    return {};
  }
  auto &block = p_state.memory_[p_address.target_];
  if (block.unknown_ || block.ended_)
  {
    return {};
  }
  const auto [low, high] = Bounds(block, p_address);
  const auto length = block.text_.Length(p_address.offset_, p_width, high);
  if (length.unterminated_ && !p_state.uncertain_bounds_ && !block.bounds_reported_ &&
      !Suspect(p_state))
  {
    block.bounds_reported_ = true;
    ReportBug(p_state, p_at, 9,
              std::format("string without a terminator is read past its {}-byte {}", *high - low,
                          p_address.high_ < 0 ? "allocation" : "member"),
              p_address.target_, PathAction::Continue);
  }
  return length;
}
// The number for the length of the text at an address. Later checks can agree on it until
// the text changes. A width of zero stands for the size of a string object.
int Engine::Measured(State &p_state, const Value &p_address, int p_width, std::int64_t p_minimum)
{
  // No text comes near the largest number, so adding to a length never wraps.
  const Interval domain{p_minimum, kHighest / 2};
  if (!p_address.target_ || p_address.member_ || p_address.drifts_)
  {
    return numbers_.Length(domain);
  }
  auto &block = p_state.memory_[p_address.target_];
  auto &known = block.lengths_[{p_address.offset_, p_width}];
  if (known)
  {
    return known;
  }
  known = numbers_.Length(domain);
  // The characters that were read or written before belong to the same text.
  for (auto it = block.cells_.lower_bound(p_address.offset_); it != block.cells_.end(); ++it)
  {
    const auto &[width, value] = it->second;
    const auto distance = it->first - p_address.offset_;
    if (p_width && width == p_width && !(distance % width) && value.predicate_ && !value.integer_ &&
        !value.inverted_ && !value.target_)
    {
      numbers_.Describe(known, distance / width, value.predicate_);
    }
  }
  return known;
}
int Engine::Size(State &p_state, int p_slot, Kind p_kind, const Location &p_at)
{
  if (p_kind == Kind::Borrow)
  {
    // Two views of one text can have different lengths, so each value has its own.
    auto &size = p_state.slots_[p_slot].size_;
    size = size ? size : numbers_.Length({0, kHighest / 2});
    return size;
  }
  Materialize(p_state, p_slot, p_at);
  const auto &value = p_state.slots_[p_slot];
  if (p_kind == Kind::String)
  {
    return Measured(p_state, value, 0, 0);
  }
  const auto length = Measure(p_state, value, 1, p_at);
  return length.exact_ ? numbers_.Length({length.minimum_, length.minimum_})
                       : Measured(p_state, value, 1, length.unterminated_ ? 0 : length.minimum_);
}
void Engine::View(State &p_state, const Instruction &p_op, int p_source, int p_count, int p_out)
{
  auto &slots = p_state.slots_;
  int size = 0;
  auto view = Borrow(slots[p_source]);
  if (p_op.text_ == "empty")
  {
    size = numbers_.Length({0, 0});
  }
  else if (p_op.text_ == "counted")
  {
    const auto count = Known(p_state, slots[p_count]);
    size = count ? numbers_.Length({*count, *count}) : Number(p_state, p_count);
  }
  else if (p_op.text_ == "whole")
  {
    size = Size(p_state, p_source, p_op.kind_, p_op.at_);
  }
  else if (p_op.text_ == "cut")
  {
    // The rest after some characters, or as many of them as were asked for.
    constexpr int kSize = 64;
    const auto count = [&](int p_slot)
    {
      const auto known = Exact(p_state, slots[p_slot]);
      return known ? numbers_.Constant(*Calculate(Operation::Cast, *known, 0, kSize))
                   : Cast(p_state, Number(p_state, p_slot), kSize);
    };
    size = Size(p_state, p_source, p_op.kind_, p_op.at_);
    const auto skipped = count(p_count);
    // Skipping more than there is throws or is undefined.
    p_state.decisions_.Decide(numbers_.Combine(Operation::Less, size, skipped, 1), false);
    p_state.stop_ |= p_state.decisions_.Contradictory();
    if (p_op.bytes_ && !p_state.stop_)
    {
      const auto start = p_state.decisions_.Span(skipped);
      if (start.low_ == start.high_ && start.low_ <= INT32_MAX)
      {
        const auto distance = static_cast<std::int64_t>(start.low_) * p_op.bytes_;
        if (__builtin_add_overflow(view.offset_, distance, &view.offset_))
        {
          Abandon(p_state, "pointer offset overflow");
        }
      }
      else
      {
        view.shift_ = view.drifts_ ? 0 : skipped;
        view.step_ = p_op.bytes_;
        view.drifts_ = true;
        Gap(p_state, "symbolic offset");
      }
    }
    size = numbers_.Combine(Operation::Subtract, size, skipped, kSize);
    if (p_op.extent_)
    {
      const auto limit = count(p_state.frames_.back().slots_[p_op.extent_]);
      size = numbers_.Combine(Operation::Least, size, limit, kSize);
    }
  }
  view.size_ = size;
  slots[p_out] = view;
  if (evidence_ && p_op.text_ != "empty" && view.target_)
  {
    const auto out_name = SlotName(p_state, p_op.out_, p_out);
    const auto src_name = SlotName(p_state, p_op.a_, p_source);
    RecordEvent(p_state, p_op.at_, "borrow", !out_name.empty() ? out_name : src_name, view.target_,
                0);
  }
}
// Copies what is known about the bytes, but not the members of a record.
void Engine::CopyBytes(State &p_state, const Value &p_to, const Value &p_from, std::int64_t p_bytes)
{
  if (!p_to.target_ || !p_from.target_)
  {
    return;
  }
  const auto source = p_state.memory_[p_from.target_];
  auto &block = p_state.memory_[p_to.target_];
  const auto end = p_to.offset_ + p_bytes;
  if (p_to.member_ || p_to.drifts_ || p_bytes <= 0)
  {
    block.text_.Clear();
    ForgetNumbers(block);
    return;
  }
  ForgetCells(block, p_to.offset_, end);
  if (source.unknown_ || block.unknown_ || p_from.member_ || p_from.drifts_)
  {
    block.text_.Forget(p_to.offset_, end);
    return;
  }
  block.text_.CopyFrom(source.text_, p_from.offset_, p_to.offset_, p_bytes);
  for (const auto &[offset, cell] : source.cells_)
  {
    if (offset >= p_from.offset_ && offset + cell.first <= p_from.offset_ + p_bytes)
    {
      block.cells_[offset - p_from.offset_ + p_to.offset_] = cell;
    }
  }
}
// Copies an array of pointers. Returns false when the engine does not know the elements.
bool Engine::CopyPointers(State &p_state, const Value &p_to, const Value &p_from, int p_width,
                          std::int64_t p_bytes)
{
  constexpr int kElements = 64;
  const auto usable = [&](const Value &p_value)
  {
    return p_value.target_ && !p_value.drifts_ && !p_value.member_ &&
           !p_state.memory_[p_value.target_].unknown_;
  };
  if (p_width <= 0 || p_bytes <= 0 || p_bytes % p_width || p_bytes / p_width > kElements ||
      !usable(p_to) || !usable(p_from))
  {
    return false;
  }
  std::vector<Value> values;
  for (std::int64_t at = 0; at < p_bytes; at += p_width)
  {
    auto element = p_from;
    element.offset_ += at;
    const auto from = Binding(p_state.memory_[p_from.target_], element);
    element = p_to;
    element.offset_ += at;
    const auto to = Binding(p_state.memory_[p_to.target_], element);
    if (!from || (to && p_state.slots_[to].owns_))
    {
      return false;
    }
    values.push_back(Borrow(p_state.slots_[from]));
  }
  for (size_t i = 0; i < values.size(); ++i)
  {
    auto element = p_to;
    element.offset_ += static_cast<std::int64_t>(i) * p_width;
    auto &block = p_state.memory_[p_to.target_];
    auto binding = Binding(block, element);
    if (!binding)
    {
      binding = static_cast<int>(p_state.slots_.size());
      block.fields_[{element.offset_, 0}] = binding;
      p_state.slots_.emplace_back();
    }
    p_state.slots_[binding] = values[i];
    InvalidateAliases(p_state, numbers_, binding);
  }
  return true;
}
void Engine::Text(State &p_state, const Instruction &p_op, const Value &p_address)
{
  auto &text = p_state.memory_[p_address.target_].text_;
  const auto begin = p_address.offset_;
  const auto end = begin + std::int64_t{p_op.length_} * p_op.bytes_;
  text.Characters(begin, p_op.length_, p_op.bytes_);
  text.Zero(end, std::max(end, begin + p_op.number_));
  if (p_op.bytes_ == 1 && p_op.length_ > 0)
  {
    auto &cells = p_state.memory_[p_address.target_].cells_;
    for (size_t i = 0; i < p_op.text_.size(); ++i)
    {
      cells[begin + static_cast<std::int64_t>(i)] = {1, Value{.integer_ = p_op.text_[i]}};
    }
  }
}
void Engine::Fill(State &p_state, const Instruction &p_op, const Value &p_address)
{
  auto &block = p_state.memory_[p_address.target_];
  if (!p_address.target_ || p_address.member_ || block.unknown_)
  {
    return;
  }
  if (p_address.drifts_)
  {
    block.text_.Clear();
    return;
  }
  const auto &slots = p_state.slots_;
  const auto &frame = p_state.frames_.back();
  const auto count =
      p_op.extent_ ? slots[frame.slots_[p_op.extent_]].integer_ : std::optional<std::int64_t>(1);
  const auto value =
      p_op.b_ ? slots[frame.slots_[p_op.b_]].integer_ : std::optional<std::int64_t>(0);
  if (!count || *count < 0 || *count > INT32_MAX)
  {
    block.text_.Clear();
    return;
  }
  const auto begin = p_address.offset_;
  if (!value)
  {
    block.text_.Forget(begin, begin + *count * p_op.bytes_);
  }
  else if (p_op.bytes_ == 1 ? (*value & 0xff) == 0 : *value == 0)
  {
    block.text_.Zero(begin, begin + *count * p_op.bytes_);
  }
  else
  {
    block.text_.Characters(begin, *count, p_op.bytes_);
  }
}
void Engine::CopyText(State &p_state, const Instruction &p_op, const Value &p_to,
                      const Value &p_from)
{
  const auto &frame = p_state.frames_.back();
  const auto limit =
      p_op.extent_ ? p_state.slots_[frame.slots_[p_op.extent_]].integer_ : std::nullopt;
  const bool known_limit = limit && *limit >= 0 && *limit <= INT32_MAX;
  const auto width = std::int64_t{p_op.bytes_};
  const auto writable = [&]
  { return p_to.target_ && !p_to.member_ && !p_state.memory_[p_to.target_].unknown_; };
  // Without a known length there is nothing to compare with the size of the buffer.
  const auto unproven = [&]
  {
    if (writable() && Bounds(p_state.memory_[p_to.target_], p_to).high_ &&
        !p_state.memory_[p_to.target_].bounds_reported_)
    {
      Gap(p_state, "unknown string length");
    }
  };
  if (p_op.text_ == "bytes")
  {
    if (!writable())
    {
      return;
    }
    // Take the source first, because the two ranges can overlap.
    const bool copied = known_limit && p_from.target_ && !p_from.member_ && !p_from.drifts_ &&
                        !p_state.memory_[p_from.target_].unknown_;
    const auto source = copied ? p_state.memory_[p_from.target_].text_ : ByteText{};
    auto &block = p_state.memory_[p_to.target_];
    if (!known_limit || p_to.drifts_)
    {
      block.text_.Clear();
    }
    else if (copied)
    {
      block.text_.CopyFrom(source, p_from.offset_, p_to.offset_, *limit);
    }
    else
    {
      block.text_.Forget(p_to.offset_, p_to.offset_ + *limit);
    }
    return;
  }
  if (p_to.drifts_)
  {
    p_state.memory_[p_to.target_].text_.Clear();
    ForgetNumbers(p_state.memory_[p_to.target_]);
    unproven();
    return;
  }
  const bool append = p_op.text_ == "append";
  auto &text = p_state.memory_[p_to.target_].text_;
  ForgetNumbers(p_state.memory_[p_to.target_]);
  if (p_op.extent_ && !known_limit)
  {
    const auto size = frame.slots_[p_op.extent_];
    const auto high = writable() ? Bounds(p_state.memory_[p_to.target_], p_to).high_ : std::nullopt;
    if (!append && high && !limit)
    {
      // This copy fills up to its limit.
      Reachable(p_state, p_to, Number(p_state, size), 0, Wide{*high - p_to.offset_} / width + 1,
                "size", p_op.at_);
    }
    if (writable())
    {
      text.Clear();
    }
    return;
  }
  // A bounded copy stops at the limit, so a missing terminator matters only before it.
  TextLength source;
  if (p_from.target_ && !p_from.member_ && !p_from.drifts_)
  {
    const auto &block = p_state.memory_[p_from.target_];
    if (!block.unknown_ && !block.ended_)
    {
      source = block.text_.Length(p_from.offset_, p_op.bytes_, Bounds(block, p_from).high_);
    }
    if (source.unterminated_ && (!known_limit || *limit > source.minimum_))
    {
      Measure(p_state, p_from, p_op.bytes_, p_op.at_);
    }
  }
  if (!known_limit || *limit > 0)
  {
    Access(p_state, p_from, 0, width, p_op.at_);
  }
  const auto characters = known_limit ? std::min(source.minimum_, *limit) : source.minimum_;
  const bool exact = source.exact_ || (known_limit && source.minimum_ >= *limit);
  std::int64_t start = 0;
  bool start_exact = true;
  if (append)
  {
    const auto old = Measure(p_state, p_to, p_op.bytes_, p_op.at_);
    start = old.minimum_;
    start_exact = old.exact_;
  }
  const bool padded = known_limit && !append;
  const auto written = padded ? *limit : characters + 1;
  Access(p_state, p_to, start * width, written * width, p_op.at_);
  if (!writable())
  {
    return;
  }
  if (!start_exact || (!exact && !padded))
  {
    unproven();
  }
  const auto begin = p_to.offset_ + start * width;
  if (!start_exact || !exact)
  {
    text.Forget(begin, INT64_MAX);
  }
  if (!start_exact)
  {
    return;
  }
  text.Characters(begin, characters, p_op.bytes_);
  if (exact)
  {
    text.Zero(begin + characters * width, begin + written * width);
  }
}
void Engine::Format(State &p_state, const Instruction &p_op, const Value &p_to, int p_out)
{
  const auto &frame = p_state.frames_.back();
  std::int64_t total = p_op.length_;
  bool exact = p_op.number_ != 0;
  for (const auto slot : p_op.args_)
  {
    const auto part = Measure(p_state, p_state.slots_[frame.slots_[slot]], p_op.bytes_, p_op.at_);
    total += part.minimum_;
    exact &= part.exact_;
  }
  for (const auto slot : p_op.numbers_)
  {
    const auto value = Known(p_state, p_state.slots_[frame.slots_[slot]]);
    exact &= value.has_value();
    if (value && p_op.number_)
    {
      // The minimum already counts one character.
      total += static_cast<std::int64_t>(std::to_string(*value).size()) - 1;
    }
  }
  const auto limit = p_op.extent_ ? p_state.slots_[frame.slots_[p_op.extent_]].integer_
                                  : std::optional<std::int64_t>(INT64_MAX);
  if (limit && *limit != 0)
  {
    const auto kept = *limit > 0 ? std::min(total, *limit - 1) : total;
    Access(p_state, p_to, 0, (kept + 1) * p_op.bytes_, p_op.at_);
  }
  if (p_to.target_ && !p_to.member_ && limit != 0)
  {
    auto &text = p_state.memory_[p_to.target_].text_;
    ForgetNumbers(p_state.memory_[p_to.target_]);
    text.Forget(p_to.drifts_ ? INT64_MIN : p_to.offset_, INT64_MAX);
    const auto high = Bounds(p_state.memory_[p_to.target_], p_to).high_;
    if (!p_op.extent_ && !exact && high && !p_state.memory_[p_to.target_].bounds_reported_ &&
        !p_state.memory_[p_to.target_].unknown_ &&
        (p_to.drifts_ || p_op.maximum_ < 0 || p_to.offset_ + p_op.maximum_ >= *high))
    {
      Gap(p_state, "unknown string length");
    }
    if (!p_to.drifts_ && exact && limit && *limit > 0 && !p_state.memory_[p_to.target_].unknown_)
    {
      const auto kept = std::min(total, *limit - 1);
      const auto end = p_to.offset_ + kept * p_op.bytes_;
      text.Characters(p_to.offset_, kept, p_op.bytes_);
      text.Zero(end, end + p_op.bytes_);
    }
  }
  if (p_op.out_)
  {
    p_state.slots_[p_out] = exact ? Value{.integer_ = total} : Value{};
    if (!exact)
    {
      // A short narrow text of numbers always fits in memory. Output to a stream can
      // fail, and so can a wide text that is cut off.
      const bool fails = !p_to.target_ || p_op.bytes_ > 1 || p_op.maximum_ < 0;
      const auto key =
          numbers_.Fresh({fails ? -1 : 0, p_op.maximum_ >= 0 ? Wide{p_op.maximum_} : kUnlimited});
      p_state.slots_[p_out].predicate_ = key;
      if (p_op.maximum_ >= 0)
      {
        // The result is the untruncated length, a common source of bad indices.
        const auto full = [&](int p_slot)
        {
          const auto &value = p_state.slots_[frame.slots_[p_slot]];
          const auto range = p_state.decisions_.Span(value.predicate_);
          return !Known(p_state, value) && value.predicate_ && !value.inverted_ &&
                 range.high_ >= INT32_MAX && (!range.low_ || range.low_ <= INT32_MIN);
        };
        // A checked number may print fewer digits than its type allows.
        if (std::ranges::all_of(p_op.numbers_, full))
        {
          p_state.decisions_.AddInput(key);
        }
      }
    }
  }
}
void Engine::Construct(State &p_state, const Instruction &p_op, const Value &p_address, int p_out)
{
  p_state.slots_[p_out] = Borrow(p_address);
  if (!p_address.target_ || p_address.member_)
  {
    return;
  }
  auto &block = p_state.memory_[p_address.target_];
  if (p_address.drifts_)
  {
    block.text_.Clear();
    ForgetNumbers(block);
    return;
  }
  const auto count = p_op.extent_
                         ? p_state.slots_[p_state.frames_.back().slots_[p_op.extent_]].integer_
                         : std::optional<std::int64_t>(1);
  const auto begin = p_address.offset_;
  std::int64_t bytes{};
  const auto end = count && !__builtin_mul_overflow(*count, p_op.bytes_, &bytes) && bytes >= 0 &&
                           bytes <= INT32_MAX
                       ? begin + bytes
                       : INT64_MAX;
  block.text_.Forget(begin, end);
  ForgetCells(block, begin, end);
  std::erase_if(block.dead_objects_,
                [&](const auto &p_dead) { return p_dead.first < end && p_dead.second > begin; });
  // The new object starts with fresh members. An owner that was never destroyed
  // stays in its old slot, where nothing can release it.
  for (auto item = block.fields_.begin(); item != block.fields_.end();)
  {
    if (!Within(block, item->first.first, item->second, begin, end))
    {
      ++item;
      continue;
    }
    const auto old = p_state.slots_[item->second];
    if (old.owns_ && old.target_)
    {
      p_state.memory_[old.target_].transferred_ = true;
    }
    item = block.fields_.erase(item);
  }
}
void Engine::Store(State &p_state, const Instruction &p_op, Value p_address, int p_source)
{
  auto &slots = p_state.slots_;
  auto &block = p_state.memory_[p_address.target_];
  if (p_op.extent_)
  {
    const auto index = Known(p_state, slots[p_state.frames_.back().slots_[p_op.extent_]]);
    std::int64_t bytes{};
    if (!index || __builtin_mul_overflow(*index, p_op.bytes_, &bytes) ||
        __builtin_add_overflow(p_address.offset_, bytes, &p_address.offset_))
    {
      block.text_.Clear();
      ForgetNumbers(block);
      if (const auto binding = Binding(block, p_address); binding && !slots[binding].owns_)
      {
        slots[binding] = {};
      }
      return;
    }
  }
  if (p_address.drifts_)
  {
    // The write can land on any element.
    block.text_.Clear();
    ForgetNumbers(block);
    for (const auto &[key, slot] : block.fields_)
    {
      if (!slots[slot].owns_)
      {
        Escape(p_state, slots[slot], false);
        Forget(p_state, slot);
      }
    }
    if (p_op.kind_ == Kind::Raw || p_op.kind_ == Kind::Borrow)
    {
      if (evidence_)
      {
        const int stored = Target(p_state, slots[p_source]);
        RecordEvent(p_state, p_op.at_, "store_raw", SlotName(p_state, p_op.b_, p_source), stored,
                    0);
      }
      Escape(p_state, slots[p_source], false);
    }
    return;
  }
  bool split = false;
  if (!p_address.member_ && p_op.bytes_)
  {
    const auto end = p_address.offset_ + p_op.bytes_;
    const auto partial = [&](int p_slot, std::int64_t p_low, std::int64_t p_high)
    {
      if (p_low < end && p_high > p_address.offset_ &&
          (p_low != p_address.offset_ || p_high != end) && !slots[p_slot].owns_)
      {
        const auto known = slots[p_slot].integer_, byte = slots[p_source].integer_;
        const auto shift = (p_address.offset_ - p_low) * 8;
        if (known && byte && p_low <= p_address.offset_ && p_high >= end && p_high - p_low <= 4)
        {
          // Every supported target stores the lowest byte first.
          const auto mask = ((std::int64_t{1} << (p_op.bytes_ * 8)) - 1) << shift;
          const auto bits = (*known & ~mask) | ((*byte << shift) & mask);
          const auto width = (p_high - p_low) * 8;
          const auto sign = std::int64_t{1} << (width - 1);
          slots[p_slot].integer_ = ((bits & (sign * 2 - 1)) ^ sign) - sign;
        }
        else
        {
          Forget(p_state, p_slot);
        }
        return true;
      }
      return false;
    };
    for (const auto &[slot, range] : block.extents_)
    {
      partial(slot, range.first, range.second);
    }
    if (block.binding_ && block.bytes_)
    {
      split = partial(block.binding_, 0, *block.bytes_);
    }
    const auto &value = slots[p_source].integer_;
    ForgetCells(block, p_address.offset_, end);
    if (p_op.kind_ == Kind::Plain && p_address.target_ && !block.unknown_ &&
        !slots[p_source].target_)
    {
      block.cells_[p_address.offset_] = {p_op.bytes_, slots[p_source]};
    }
    if (!value || block.unknown_)
    {
      block.text_.Forget(p_address.offset_, end);
    }
    else if (*value)
    {
      block.text_.Characters(p_address.offset_, 1, p_op.bytes_);
    }
    else
    {
      block.text_.Zero(p_address.offset_, end);
    }
  }
  auto binding = split ? 0 : Binding(block, p_address);
  if (!binding && p_op.kind_ == Kind::Raw && p_address.target_ && !block.unknown_ &&
      (block.family_ == Family::Array || block.family_ == Family::C))
  {
    binding = static_cast<int>(slots.size());
    block.fields_[{p_address.offset_, 0}] = binding;
    slots.push_back({});
    if (evidence_)
    {
      p_state.field_slots_.insert(binding);
    }
  }
  if (binding)
  {
    slots[binding] = Borrow(slots[p_source]);
    if (p_op.kind_ == Kind::Raw)
    {
      InvalidateAliases(p_state, numbers_, binding);
    }
    if (evidence_ && (p_op.kind_ == Kind::Raw || p_op.kind_ == Kind::Borrow))
    {
      const bool is_field = p_address.member_ != 0 || p_state.field_slots_.contains(binding);
      const auto bind_name = SlotName(p_state, 0, binding);
      const auto src_name = SlotName(p_state, p_op.b_, p_source);
      const int stored = Target(p_state, slots[binding]);
      RecordEvent(p_state, p_op.at_, is_field ? "store_field" : "store_raw",
                  !bind_name.empty() ? bind_name : src_name, stored, 0);
    }
  }
  else if (p_op.text_ != "optional" && (p_op.kind_ == Kind::Raw || p_op.kind_ == Kind::Borrow))
  {
    if (evidence_)
    {
      const int stored = Target(p_state, slots[p_source]);
      RecordEvent(p_state, p_op.at_, "store_raw", SlotName(p_state, p_op.b_, p_source), stored, 0);
      RecordEvent(p_state, p_op.at_, "unmodeled", "indirect store");
    }
    Escape(p_state, slots[p_source], false);
    Gap(p_state, "indirect store");
  }
}
void Engine::Opaque(State &p_state, const Instruction &p_op, int p_out)
{
  auto &slots = p_state.slots_;
  const auto &frame = p_state.frames_.back();
  if (p_op.text_ == "external scalar call")
  {
    Gap(p_state, p_op.text_);
    return;
  }
  Gap(p_state, p_op.op_ == Op::Call && program_->contains(p_op.number_) ? "call depth limit"
                                                                        : "opaque call");
  if (evidence_)
  {
    const std::string callee_name = p_op.op_ == Op::Call && program_->contains(p_op.number_)
                                        ? program_->at(p_op.number_).name_
                                        : p_op.text_;
    std::set<int> emitted_targets;
    bool emitted = false;
    const auto record_arg = [&](Slot p_arg)
    {
      const int runtime = frame.slots_[p_arg];
      const auto &val = slots[runtime];
      const int target = Target(p_state, val);
      if ((!target && !val.group_) || (target && !emitted_targets.insert(target).second))
      {
        return;
      }
      auto sym = SlotName(p_state, p_arg, runtime);
      if (sym.empty())
      {
        sym = callee_name;
      }
      RecordEvent(p_state, p_op.at_, "escape_opaque", sym, target, val.owns_ ? val.group_ : 0);
      emitted = true;
    };
    for (const auto arg : p_op.args_)
    {
      record_arg(arg);
    }
    for (const auto arg : p_op.mutable_scalars_)
    {
      record_arg(arg);
    }
    if (!emitted)
    {
      auto sym = !callee_name.empty() ? callee_name : SlotName(p_state, p_op.out_, p_out);
      if (sym.empty())
      {
        for (const auto arg : p_op.args_)
        {
          sym = SlotName(p_state, arg, frame.slots_[arg]);
          if (!sym.empty())
          {
            break;
          }
        }
      }
      RecordEvent(p_state, p_op.at_, "opaque_call", sym);
    }
  }
  for (const auto arg : p_op.pointees_)
  {
    const auto target = slots[frame.slots_[arg]].target_;
    auto &block = p_state.memory_[target];
    if (target && block.ended_ && !block.unknown_ && !std::exchange(block.use_reported_, true))
    {
      ReportBug(p_state, p_op.at_, 1, "expired object passed to a function", target,
                PathAction::Continue);
    }
  }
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
  for (auto &block : p_state.memory_)
  {
    if (block.family_ == Family::External || block.shared_)
    {
      ForgetNumbers(block);
      block.text_.Clear();
    }
    if (block.shared_)
    {
      for (const auto &[key, slot] : block.fields_)
      {
        Escape(p_state, slots[slot], true);
        Forget(p_state, slot);
      }
    }
  }
  for (const auto arg : p_op.args_)
  {
    // The callee may have been given the number to validate it.
    p_state.decisions_.Trust(slots[frame.slots_[arg]].predicate_);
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
      Forget(p_state, frame.slots_[arg]);
    }
  }
  // A later check on the result can say something about the numbers passed in.
  std::vector<int> sources;
  for (const auto arg : p_op.args_)
  {
    const auto &number = slots[frame.slots_[arg]];
    if (number.predicate_ && !number.target_ && !number.integer_)
    {
      sources.push_back(number.predicate_);
    }
  }
  const auto result = numbers_.Derive(std::move(sources));
  slots[p_out] = Value{.predicate_ = result};
  if (p_op.origin_)
  {
    p_state.origins_[slots[p_out].predicate_] = p_op.origin_;
  }
}
// An alias that may be null still names its object. Operations that follow the
// pointer, or that decided it is not null, act on that object.
void Engine::Resolve(State &p_state, int p_slot, const Location &p_at)
{
  const auto &value = p_state.slots_[p_slot];
  if (!p_slot || value.target_ || value.integer_ || value.inverted_ || !value.predicate_ ||
      !p_state.pointees_.contains(value.predicate_))
  {
    return;
  }
  if (p_state.decisions_.Truth(value.predicate_) == true)
  {
    Materialize(p_state, p_slot, p_at);
  }
}
// The result of a search or a copy points into the memory it was given.
void Engine::Alias(State &p_state, const Instruction &p_op, int p_source, int p_out)
{
  const auto origin = p_state.slots_[p_source];
  if (origin.integer_ || !Materialize(p_state, p_source, p_op.at_))
  {
    p_state.slots_[p_out] = Value{.predicate_ = numbers_.Fresh()};
    return;
  }
  auto value = Borrow(p_state.slots_[p_source]);
  const bool inside = p_op.text_ == "inside";
  value.drifts_ |= inside;
  value.shift_ = inside ? 0 : value.shift_;
  value.predicate_ = 0;
  if (p_op.number_ && !value.member_)
  {
    value.predicate_ = numbers_.Fresh();
    p_state.pointees_[value.predicate_] = value.target_;
    if (inside && !p_state.memory_[value.target_].text_.Empty())
    {
      p_state.contents_.insert(value.predicate_);
    }
    value.target_ = 0;
  }
  p_state.slots_[p_out] = value;
}
void Engine::Convert(State &p_state, const Instruction &p_op, int p_source, int p_out)
{
  auto &slots = p_state.slots_;
  const auto a = slots[p_source];
  const int type = p_op.text_ == "signed" ? -p_op.number_ : p_op.number_;
  const bool truth = p_op.text_ == "bool";
  if (a.integer_)
  {
    slots[p_out] = truth ? Value{.integer_ = *a.integer_ != 0}
                         : Result(Calculate(Operation::Cast, *a.integer_, 0, type));
    return;
  }
  if (a.target_)
  {
    slots[p_out] = truth ? a : Value{};
    return;
  }
  const auto key = Number(p_state, p_source);
  const auto &value = slots[p_source];
  if (value.inverted_ || numbers_.IsTruth(key))
  {
    // The result of a test is already zero or one.
    slots[p_out] = value;
    return;
  }
  if (truth || p_op.domain_ == 1)
  {
    const bool known = Inside(p_state.decisions_.Span(key), {0, 1});
    slots[p_out] = Value{.predicate_ = known ? key : numbers_.Compute(Operation::Truth, key, 0, 1)};
    return;
  }
  if (!p_op.domain_)
  {
    // Nothing else tells the type of the result of an unsupported expression.
    numbers_.SetType(key, type);
  }
  const auto result = Cast(p_state, key, type);
  slots[p_out] = result == key ? value : Value{.predicate_ = result};
}
void Engine::Compound(State &p_state, const Instruction &p_op, int p_source, int p_right, int p_out)
{
  auto &slots = p_state.slots_;
  const auto &op = p_op.text_;
  const auto b = Known(p_state, slots[p_right]);
  const bool small = b && *b >= INT32_MIN && *b <= INT32_MAX;
  if (p_op.kind_ == Kind::Raw)
  {
    const auto delta = small ? *b * p_op.bytes_ * (op == "+=" ? 1 : -1) : 0;
    std::int64_t offset{};
    if (!small || !p_op.bytes_)
    {
      Materialize(p_state, p_source, p_op.at_);
    }
    const auto a = slots[p_source];
    InvalidateAliases(p_state, numbers_, p_out);
    if (small && p_op.bytes_ && !__builtin_add_overflow(a.offset_, delta, &offset))
    {
      slots[p_out] = a;
      slots[p_out].offset_ = offset;
      LeaveMember(p_state.memory_[a.target_], slots[p_out], delta);
    }
    else if (a.target_ && !a.member_ && !a.owns_)
    {
      auto moved = a;
      const auto step = op == "+=" ? p_op.bytes_ : -p_op.bytes_;
      if (!b && p_op.bytes_ > 0 && !a.drifts_)
      {
        moved.shift_ = Number(p_state, p_right);
        moved.step_ = step;
      }
      else if (!b && a.shift_ && std::abs(a.step_) == p_op.bytes_)
      {
        const auto operation = a.step_ == step ? Operation::Add : Operation::Subtract;
        moved.shift_ = numbers_.Combine(operation, a.shift_, Number(p_state, p_right), 0);
      }
      else
      {
        moved.shift_ = 0;
        Gap(p_state, "symbolic offset");
      }
      moved.drifts_ = true;
      slots[p_out] = moved;
    }
    else
    {
      slots[p_out] = {};
      Gap(p_state, "symbolic offset");
      Escape(p_state, a, false);
    }
    return;
  }
  Arithmetic(p_state, p_op, p_source, p_right, p_out);
}
// Arithmetic on two numbers, of which one or both can be unknown.
void Engine::Arithmetic(State &p_state, const Instruction &p_op, int p_left, int p_right, int p_out)
{
  auto &slots = p_state.slots_;
  const auto operation =
      p_op.op_ == Op::Multiply ? Operation::Multiply : ParseOperation(p_op.text_);
  const auto left = slots[p_left].target_ ? std::optional<Wide>(slots[p_left].integer_)
                                          : Exact(p_state, slots[p_left]);
  const auto right = Exact(p_state, slots[p_right]);
  const bool shift = operation == Operation::ShiftLeft || operation == Operation::ShiftRight;
  const auto type = ArithmeticType(p_op.domain_, shift ? 0 : p_op.right_domain_);
  // The operands get the common type first.
  const auto first = left ? Calculate(Operation::Cast, *left, 0, type) : left;
  const auto second = right && !shift ? Calculate(Operation::Cast, *right, 0, type) : right;
  if (operation && left && right)
  {
    slots[p_out] =
        Result(first && second ? Calculate(*operation, *first, *second, type) : std::nullopt);
    return;
  }
  const auto number = [&](int p_slot, bool p_cast)
  {
    const auto key = Number(p_state, p_slot);
    return p_cast ? Cast(p_state, key, type) : key;
  };
  const bool commutes = operation == Operation::Add || operation == Operation::Multiply ||
                        operation == Operation::And || operation == Operation::Or ||
                        operation == Operation::Xor;
  int result = 0;
  if (operation && second)
  {
    result = numbers_.Compute(*operation, number(p_left, true), *second, type);
  }
  else if (first && (commutes || operation == Operation::Subtract))
  {
    result = numbers_.Compute(commutes ? *operation : Operation::SubtractFrom,
                              number(p_right, true), *first, type);
  }
  else if (operation && !right && (!left || first))
  {
    const auto source = first ? numbers_.Constant(*first) : number(p_left, true);
    result = numbers_.Combine(*operation, source, number(p_right, !shift), type);
  }
  else
  {
    std::vector<int> sources;
    for (const auto slot : {left ? 0 : p_left, right ? 0 : p_right})
    {
      if (slot)
      {
        sources.push_back(number(slot, false));
      }
    }
    result = numbers_.Unsupported(std::move(sources));
  }
  slots[p_out] = Value{.predicate_ = result};
}
void Engine::Vector(State &p_state, const Instruction &p_op, int p_source, int p_right, int p_out)
{
  auto &slots = p_state.slots_;
  const auto &op = p_op.text_;
  const bool init = op == "init";
  const int id = init ? 0 : slots[p_source].target_;
  auto &block = p_state.memory_[id];
  if (!init && (!block.element_bytes_ || block.ended_ || block.unknown_ || !block.bytes_))
  {
    return Abandon(p_state, "unknown vector storage");
  }
  const int width = init ? p_op.bytes_ : block.element_bytes_;
  const auto size = init ? 0 : *block.bytes_ / width;
  const auto capacity = init ? 0 : block.capacity_;
  if (op == "size" || op == "empty" || op == "capacity")
  {
    slots[p_out] = Value{.integer_ = op == "size" ? size : op == "empty" ? !size : capacity};
    return;
  }
  const auto count = p_right ? Known(p_state, slots[p_right]) : std::optional<std::int64_t>(0);
  if (op == "data" || op == "front" || op == "back" || op == "index")
  {
    const auto index = op == "back" ? size - 1 : count.value_or(0);
    if (!count || index < INT32_MIN || index > INT32_MAX)
    {
      return Abandon(p_state, "unknown vector index");
    }
    slots[p_out] = op == "data" && !capacity ? Value{.integer_ = 0}
                                             : Value{.target_ = id, .offset_ = index * width};
    if (evidence_ && slots[p_out].target_)
    {
      const auto out_name = SlotName(p_state, p_op.out_, p_out);
      const auto src_name = SlotName(p_state, p_op.a_, p_source);
      RecordEvent(p_state, p_op.at_, "borrow", !out_name.empty() ? out_name : src_name,
                  slots[p_out].target_, 0);
    }
    return;
  }
  const bool append = op == "push_back";
  if (!append && (!count || *count < 0 || *count > INT32_MAX))
  {
    return Abandon(p_state, "unknown vector extent");
  }
  const auto next = append ? size + 1 : op == "reserve" ? size : *count;
  if (next > INT32_MAX || (next && next < size))
  {
    return Abandon(p_state, "unsupported vector resize");
  }
  // libstdc++ reserves exactly the requested count. Growth adds the larger
  // of the old size and the insertion count. Size alone bounds live elements.
  const auto required = op == "reserve" ? *count : next;
  const bool replace = init || required > capacity || (size && !next);
  if (replace)
  {
    const auto new_capacity = init || op == "reserve" ? required
                              : required > capacity   ? std::max(required, 2 * size)
                                                      : capacity;
    const auto target = static_cast<int>(p_state.memory_.size());
    Storage fresh{.family_ = Family::Stack,
                  .history_ = {{p_op.at_, "vector storage acquired here"}},
                  .born_ = p_state.step_,
                  .element_bytes_ = width,
                  .capacity_ = new_capacity};
    if (!init)
    {
      if (evidence_ && TrackedTarget(p_state, id))
      {
        RecordEvent(p_state, p_op.at_, required > capacity ? "vector_reallocate" : "destroy_vector",
                    SlotName(p_state, p_op.a_, p_source), id, 0);
      }
      block.ended_ = true;
      block.died_ = p_state.step_;
      Remember(block, p_op.at_,
               required > capacity ? "vector storage reallocated" : "vector elements destroyed");
      if (next)
      {
        fresh.cells_ = std::move(block.cells_);
        fresh.text_ = std::move(block.text_);
      }
    }
    p_state.memory_.push_back(std::move(fresh));
    slots[init ? p_out : p_source] = Value{.target_ = target};
    RegisterOrigin(p_state, target, p_op.at_, CurrentFunction(p_state),
                   evidence_
                       ? SlotName(p_state, init ? p_op.out_ : p_op.a_, init ? p_out : p_source)
                       : std::string{},
                   Family::Stack, true, false, true);
  }
  auto &live = p_state.memory_[slots[init ? p_out : p_source].target_];
  live.bytes_ = next * width;
  if (next > size)
  {
    live.lengths_.clear();
    const auto &frame = p_state.frames_.back();
    const auto &args = p_op.args_;
    if (args.empty() || (args.size() == 1 && slots[frame.slots_[args.front()]].integer_ == 0))
    {
      live.text_.Zero(size * width, next * width);
      return;
    }
    if (next - size > kListedElements)
    {
      return Abandon(p_state, "large vector fill");
    }
    for (auto i = size; i < next; ++i)
    {
      const auto &value = slots[frame.slots_[args[args.size() == 1 ? 0 : i]]];
      live.cells_[i * width] = {width, value};
    }
  }
}
void Engine::Execute(State &p_state, const Instruction &p_op)
{
  auto &frame = p_state.frames_.back();
  const int out = frame.slots_[p_op.out_], source = frame.slots_[p_op.a_],
            right = frame.slots_[p_op.b_];
  const bool indexed = p_op.op_ == Op::Use || p_op.op_ == Op::Read || p_op.op_ == Op::Offset;
  Limit(p_state, indexed ? right : source, p_op.domain_);
  Limit(p_state, right, p_op.right_domain_);
  Resolve(p_state, source, p_op.at_);
  Resolve(p_state, right, p_op.at_);
  const Value a = p_state.slots_[source];
  auto &slots = p_state.slots_;
  if (trace_)
  {
    report_.events_.push_back(
        std::format("{}:{} {} {}", p_op.at_.line_, p_op.at_.column_, p_op.text_,
                    a.target_ ? p_state.memory_[a.target_].history_.front().at_.line_ : 0));
  }
  const bool computes = p_op.op_ == Op::Test || p_op.op_ == Op::Convert ||
                        p_op.op_ == Op::Compound || p_op.op_ == Op::Multiply || p_op.op_ == Op::Add;
  const bool from_length = computes && (a.unknown_length_ || p_state.slots_[right].unknown_length_);
  switch (p_op.op_)
  {
  case Op::Bind:
    if (a.target_)
    {
      p_state.memory_[a.target_].binding_ = right;
      if (evidence_ && static_cast<size_t>(a.target_) < p_state.origin_info_.size() &&
          p_state.origin_info_[a.target_].symbol_.empty())
      {
        p_state.origin_info_[a.target_].symbol_ = SlotName(p_state, p_op.b_, right);
      }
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
      Gap(p_state, "indirect load");
      if (p_op.op_ == Op::Load)
      {
        slots[out] = {};
        if (evidence_)
        {
          RecordEvent(p_state, p_op.at_, "unmodeled", "indirect load");
        }
      }
      else if (p_op.kind_ == Kind::Raw)
      {
        // A previous loop iteration may have resolved this reference to a real slot.
        // Use its original scratch slot for the unknown binding, leaving unrelated locals intact.
        p_state.unresolved_pointers_.insert(scratch);
        frame.slots_[p_op.out_] = scratch;
        slots[scratch] = Value{.predicate_ = numbers_.Fresh()};
        if (evidence_)
        {
          RecordEvent(p_state, p_op.at_, "unmodeled", "indirect load");
        }
      }
      else
      {
        if (evidence_)
        {
          if (!p_state.evidence_truncated_)
          {
            PushEvent(p_state, p_op.at_, CurrentFunction(p_state), "abandoned", "indirect load", 0,
                      0);
          }
          p_state.evidence_truncated_ = true;
        }
        p_state.stop_ = true;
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
    const auto bytes =
        p_op.extent_ && !a.drifts_ ? slots[frame.slots_[p_op.extent_]].integer_ : std::nullopt;
    if (p_op.text_ == "bytes")
    {
      // A copy of the text follows, or already happened.
      ForgetCells(block, bytes ? a.offset_ : INT64_MIN, bytes ? a.offset_ + *bytes : INT64_MAX);
    }
    else if (bytes)
    {
      block.text_.Forget(a.offset_, a.offset_ + *bytes);
      ForgetCells(block, a.offset_, a.offset_ + *bytes);
    }
    else
    {
      block.text_.Clear();
      ForgetNumbers(block);
    }
    if (right && bytes && CopyPointers(p_state, a, slots[right], p_op.bytes_, *bytes))
    {
      break;
    }
    const auto binding = Binding(block, a);
    // Record keys identify the enclosing object, not exact field byte ranges.
    const bool zero = p_op.text_ == "zero";
    for (const auto &[key, slot] : block.fields_)
    {
      if (a.member_ || slots[slot].owns_)
      {
        continue;
      }
      const auto extent = block.extents_.find(slot);
      const auto known = bytes && extent != block.extents_.end();
      const auto end = a.offset_ + bytes.value_or(0);
      if (known && (extent->second.second <= a.offset_ || extent->second.first >= end))
      {
        continue;
      }
      const bool cleared =
          zero && known && extent->second.first >= a.offset_ && extent->second.second <= end;
      if (!cleared)
      {
        Gap(p_state, "bulk field write");
      }
      slots[slot] = cleared ? Value{.integer_ = 0} : Value{};
      InvalidateAliases(p_state, numbers_, slot);
    }
    if (binding && !slots[binding].owns_)
    {
      slots[binding] = zero && bytes && *bytes >= p_op.length_ && p_op.length_ > 0
                           ? Value{.integer_ = 0}
                           : Value{};
      if (p_op.text_ == "input")
      {
        slots[binding].predicate_ = numbers_.Fresh();
        p_state.decisions_.AddInput(slots[binding].predicate_);
      }
      InvalidateAliases(p_state, numbers_, binding);
    }
    break;
  }
  case Op::Store:
    Store(p_state, p_op, a, right);
    break;
  case Op::Field:
  {
    if (a.unknown_element_ || a.drifts_)
    {
      const auto scratch = frame.base_ + p_op.out_ - 1;
      frame.slots_[p_op.out_] = scratch;
      slots[scratch] = {};
      break;
    }
    if (!Materialize(p_state, source, p_op.at_))
    {
      Abandon(p_state, "unknown field base");
      break;
    }
    auto &fields = p_state.memory_[slots[source].target_].fields_;
    auto [it, created] =
        fields.try_emplace(std::pair{a.offset_, p_op.number_}, static_cast<int>(slots.size()));
    if (created)
    {
      Value value;
      if (p_op.bytes_)
      {
        auto &block = p_state.memory_[slots[source].target_];
        const auto begin = a.offset_ + p_op.length_;
        block.extents_[it->second] = {begin, begin + p_op.bytes_};
        if (block.text_.IsZero(begin, p_op.bytes_).value_or(false) && !block.unknown_)
        {
          value.integer_ = 0;
        }
      }
      slots.push_back(value);
    }
    frame.slots_[p_op.out_] = it->second;
    if (evidence_)
    {
      p_state.field_slots_.insert(it->second);
      if (const auto name = SlotName(p_state, p_op.out_, 0); !name.empty())
      {
        p_state.slot_names_[it->second] = name;
      }
    }
    break;
  }
  case Op::CopyFields:
  {
    if (p_op.number_ && p_state.frames_.size() == 1 && !a.target_)
    {
      break;
    }
    const bool assign = p_op.text_ == "assign";
    if (a.drifts_ || slots[out].drifts_)
    {
      Abandon(p_state, "unknown record copy");
      break;
    }
    if (!Materialize(p_state, source, p_op.at_) || !Materialize(p_state, out, p_op.at_))
    {
      if (assign)
      {
        Gap(p_state, "unknown record copy");
        if (evidence_)
        {
          RecordEvent(p_state, p_op.at_, "unmodeled", "unknown record copy");
        }
        Escape(p_state, a, true);
        Escape(p_state, slots[out], true);
        break;
      }
      Abandon(p_state, "unknown record copy");
      break;
    }
    const auto from_block = slots[source].target_;
    const bool track_fields = evidence_ && !(p_op.number_ && p_state.frames_.size() == 1) &&
                              slots[out].target_ != from_block;
    auto &fields = p_state.memory_[slots[out].target_].fields_;
    if (assign)
    {
      // References to the old members stay bound, so write through their slots.
      for (const auto &[field, slot] : fields)
      {
        std::int64_t relative{}, offset{};
        if (__builtin_sub_overflow(field.first, slots[out].offset_, &relative) || relative < 0 ||
            relative >= p_op.bytes_ || __builtin_add_overflow(a.offset_, relative, &offset))
        {
          continue;
        }
        const auto &from = p_state.memory_[from_block].fields_;
        const auto it = from.find({offset, field.second});
        slots[slot] = it == from.end() ? Value{} : Borrow(slots[it->second]);
        InvalidateAliases(p_state, numbers_, slot);
        if (track_fields && it != from.end())
        {
          const int copied_target = Target(p_state, slots[slot]);
          if (copied_target)
          {
            auto sym = SlotName(p_state, 0, slot);
            if (sym.empty())
            {
              sym = SlotName(p_state, 0, it->second);
            }
            RecordEvent(p_state, p_op.at_, "store_field", sym, copied_target, 0);
          }
        }
      }
    }
    CopyBytes(p_state, slots[out], a.target_ ? a : slots[source], p_op.bytes_);
    std::vector<std::pair<std::pair<std::int64_t, int>, int>> copies;
    std::map<int, std::pair<std::int64_t, std::int64_t>> extents;
    for (const auto &[field, slot] : p_state.memory_[from_block].fields_)
    {
      std::int64_t relative{}, offset{};
      if (__builtin_sub_overflow(field.first, a.offset_, &relative) || relative < 0 ||
          relative >= p_op.bytes_ || __builtin_add_overflow(slots[out].offset_, relative, &offset))
      {
        continue;
      }
      if (assign && fields.contains({offset, field.second}))
      {
        continue;
      }
      const auto value = slots[slot];
      const int dest_slot = static_cast<int>(slots.size());
      copies.push_back({{offset, field.second}, dest_slot});
      const auto &known = p_state.memory_[from_block].extents_;
      if (const auto it = known.find(slot); it != known.end())
      {
        const auto moved = slots[out].offset_ - a.offset_;
        extents[dest_slot] = {it->second.first + moved, it->second.second + moved};
      }
      if (evidence_)
      {
        p_state.field_slots_.insert(dest_slot);
        if (const auto it = p_state.slot_names_.find(slot); it != p_state.slot_names_.end())
        {
          p_state.slot_names_[dest_slot] = it->second;
        }
        if (track_fields)
        {
          const int copied_target = Target(p_state, value);
          if (copied_target)
          {
            RecordEvent(p_state, p_op.at_, "store_field", SlotName(p_state, 0, dest_slot),
                        copied_target, value.owns_ ? value.group_ : 0);
          }
        }
      }
      slots.push_back(value);
    }
    for (const auto &[field, slot] : copies)
    {
      fields[field] = slot;
    }
    p_state.memory_[slots[out].target_].extents_.merge(extents);
    break;
  }
  case Op::Unknown:
    slots[out] = Value{.predicate_ = numbers_.Fresh()};
    if (p_op.text_ == "length")
    {
      const auto size = Size(p_state, source, p_op.kind_, p_op.at_);
      slots[out].predicate_ = size;
      if (p_op.kind_ == Kind::String)
      {
        if (const auto exact = Known(p_state, slots[out]))
        {
          slots[out] = Value{.integer_ = *exact};
        }
      }
    }
    if (p_op.text_ == "input")
    {
      p_state.decisions_.AddInput(slots[out].predicate_);
    }
    if (p_op.origin_)
    {
      p_state.origins_[slots[out].predicate_] = p_op.origin_;
    }
    break;
  case Op::Constant:
  case Op::Null:
    slots[out] = Value{.integer_ = p_op.number_};
    break;
  case Op::Terminate:
    if (evidence_)
    {
      RecordEvent(p_state, p_op.at_, "terminate", "");
    }
    p_state.stop_ = true;
    break;
  case Op::StackAllocate:
    Allocate(p_state, p_op, out, a);
    frame.stack_blocks_.push_back(slots[out].target_);
    break;
  case Op::Convert:
    Convert(p_state, p_op, source, out);
    break;
  case Op::Compound:
    Compound(p_state, p_op, source, right, out);
    break;
  case Op::Alias:
    Alias(p_state, p_op, source, out);
    break;
  case Op::Multiply:
    Arithmetic(p_state, p_op, source, right, out);
    break;
  case Op::Allocate:
  case Op::Resize:
  case Op::Local:
    // Direct calls bind the receiver and references to their actual arguments.
    if (p_op.family_ == Family::External && p_state.frames_.size() > 1)
    {
      const auto &receiver = slots[out];
      if (receiver.target_ || receiver.integer_ || receiver.failed_ ||
          (receiver.predicate_ && Materialize(p_state, out, p_op.at_)))
      {
        break;
      }
      Gap(p_state, "unknown receiver");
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
      const Value old_out = slots[out];
      if (p_op.kind_ == Kind::Borrow && !a.integer_)
      {
        // Both copies keep one length, also when nothing has asked for it yet.
        Size(p_state, source, p_op.kind_, p_op.at_);
      }
      slots[out] = Borrow(slots[source]);
      if (p_op.kind_ == Kind::Weak && p_op.op_ == Op::Move && out != source)
      {
        slots[source] = Value{.integer_ = 0};
      }
      if (p_op.kind_ == Kind::Raw)
      {
        InvalidateAliases(p_state, numbers_, out);
      }
      if (evidence_)
      {
        const bool is_field = p_state.field_slots_.contains(out);
        const auto dest_name = SlotName(p_state, p_op.out_, out);
        const auto src_name = SlotName(p_state, p_op.a_, source);
        const int new_target = Target(p_state, slots[out]);
        const int old_target = Target(p_state, old_out);
        slots[out].weak_observer_ = p_op.kind_ == Kind::Weak;
        if (p_op.kind_ == Kind::Weak)
        {
          if ((new_target || slots[out].group_) &&
              (is_field || !dest_name.empty() || !HasNames(p_state)))
          {
            RecordEvent(p_state, p_op.at_, "observe_weak",
                        !dest_name.empty() ? dest_name : src_name, new_target, slots[out].group_);
          }
        }
        else if (p_op.kind_ == Kind::Raw)
        {
          if (is_field)
          {
            if (new_target || old_target || (!slots[out].integer_ && slots[out].predicate_))
            {
              RecordEvent(p_state, p_op.at_,
                          slots[out].integer_ == 0 && !new_target ? "clear_field" : "store_field",
                          !dest_name.empty() ? dest_name : src_name, new_target, 0);
            }
          }
          else if (!dest_name.empty() || (!HasNames(p_state) && out != source))
          {
            if (old_target && (new_target != old_target || slots[out].integer_ == 0))
            {
              RecordEvent(p_state, p_op.at_, "rebind_raw", dest_name, new_target, 0);
            }
            else if (new_target || (!slots[out].integer_ && slots[out].predicate_))
            {
              RecordEvent(p_state, p_op.at_, "alias_raw", dest_name, new_target, 0);
            }
          }
        }
        else if (p_op.kind_ == Kind::Borrow)
        {
          if (is_field && (new_target || old_target))
          {
            RecordEvent(p_state, p_op.at_, "store_field", !dest_name.empty() ? dest_name : src_name,
                        new_target, 0);
          }
          else if (new_target && !dest_name.empty())
          {
            RecordEvent(p_state, p_op.at_, "borrow", dest_name, new_target, 0);
          }
        }
      }
    }
    break;
  case Op::Expired:
  case Op::LockWeak:
  {
    // A weak observer names a control block even after its allocation dies.
    // Only an existing strong slot may supply the ownership acquired by lock().
    const auto holder =
        std::ranges::find_if(slots, [&](const Value &p_value)
                             { return a.group_ && p_value.owns_ && p_value.group_ == a.group_; });
    const bool expired = holder == slots.end();
    if (expired && a.integer_ != 0 &&
        (!a.group_ || !a.target_ || p_state.memory_[a.target_].unknown_ ||
         p_state.memory_[a.target_].external_))
    {
      Abandon(p_state, "unknown weak ownership");
      break;
    }
    if (p_op.op_ == Op::Expired || expired)
    {
      slots[out] = Value{.integer_ = p_op.op_ == Op::Expired && expired};
      if (evidence_ && p_op.op_ == Op::LockWeak && (a.target_ || a.group_))
      {
        const auto sym = SlotName(p_state, p_op.a_, source);
        RecordEvent(p_state, p_op.at_, "weak_expired",
                    !sym.empty() ? sym : SlotName(p_state, p_op.out_, out), a.target_, a.group_);
      }
    }
    else
    {
      SetOwner(p_state, out, *holder, p_op);
    }
    break;
  }
  case Op::Borrow:
    slots[out] = Borrow(a);
    if (a.target_)
    {
      Remember(p_state.memory_[a.target_], p_op.at_, "borrowed here");
      if (evidence_)
      {
        const auto out_name = SlotName(p_state, p_op.out_, out);
        const auto src_name = SlotName(p_state, p_op.a_, source);
        const bool after_use = !p_state.evidence_.empty() &&
                               p_state.evidence_.back().action_ == "use" &&
                               p_state.evidence_.back().at_ == p_op.at_ &&
                               p_state.evidence_.back().target_ == a.target_;
        if (a.owns_ || !out_name.empty() || !after_use)
        {
          RecordEvent(p_state, p_op.at_, "borrow", !out_name.empty() ? out_name : src_name,
                      a.target_, a.owns_ ? a.group_ : 0);
        }
      }
    }
    break;
  case Op::Complement:
    // In two's complement this is minus one, minus the number. A conversion follows.
    slots[out] = a.integer_ ? Value{.integer_ = ~*a.integer_}
                            : Value{.predicate_ = numbers_.Compute(Operation::SubtractFrom,
                                                                   Number(p_state, source), -1, 0)};
    break;
  case Op::Length:
  {
    Materialize(p_state, source, p_op.at_);
    const auto length = Measure(p_state, slots[source], p_op.bytes_, p_op.at_);
    if (!p_op.out_)
    {
      break;
    }
    slots[out] = {};
    if (length.exact_)
    {
      slots[out].integer_ = length.minimum_;
    }
    else
    {
      slots[out].unknown_length_ = true;
      slots[out].predicate_ =
          Measured(p_state, slots[source], p_op.bytes_, length.unterminated_ ? 0 : length.minimum_);
      // A missing terminator was already reported, unless the bounds are unsure.
      if (!length.unterminated_ || p_state.uncertain_bounds_)
      {
        Gap(p_state, "unknown string length");
      }
    }
    break;
  }
  case Op::Read:
  {
    // Reads the number stored at an address. An address itself is never its value.
    const auto index = p_op.b_ ? Known(p_state, slots[right]) : std::optional<std::int64_t>(0);
    Value result{.predicate_ = numbers_.Fresh()};
    if (!index || *index < INT32_MIN || *index > INT32_MAX ||
        !Materialize(p_state, source, p_op.at_) || slots[source].drifts_)
    {
      if (slots[source].target_ && !p_state.memory_[slots[source].target_].text_.Empty())
      {
        p_state.contents_.insert(result.predicate_);
      }
      slots[out] = result;
      break;
    }
    auto address = slots[source];
    address.offset_ += *index * p_op.bytes_;
    auto &block = p_state.memory_[address.target_];
    const auto cell = block.cells_.find(address.offset_);
    if (const auto binding = Binding(block, address); binding)
    {
      if (!slots[binding].predicate_ && !slots[binding].integer_)
      {
        slots[binding].predicate_ = result.predicate_;
      }
      result = Borrow(slots[binding]);
    }
    else if (cell != block.cells_.end() && cell->second.first == p_op.bytes_)
    {
      result = cell->second.second;
    }
    else if (!address.member_ && !block.unknown_)
    {
      if (const auto zero = block.text_.IsZero(address.offset_, p_op.bytes_); zero)
      {
        if (*zero)
        {
          result.integer_ = 0;
        }
        else
        {
          p_state.decisions_.Decide(result.predicate_, true);
        }
        p_state.contents_.insert(result.predicate_);
      }
      ReplaceCells(block, address.offset_, address.offset_ + p_op.bytes_);
      block.cells_[address.offset_] = {p_op.bytes_, result};
      for (const auto &[place, length] : block.lengths_)
      {
        const auto distance = address.offset_ - place.first;
        if (!result.integer_ && place.second == p_op.bytes_ && distance >= 0 &&
            !(distance % p_op.bytes_))
        {
          numbers_.Describe(length, distance / p_op.bytes_, result.predicate_);
        }
      }
    }
    slots[out] = result;
    break;
  }
  case Op::Vector:
    Vector(p_state, p_op, source, right, out);
    break;
  case Op::View:
    View(p_state, p_op, source, right, out);
    break;
  case Op::SameLength:
  {
    const auto size = Size(p_state, right, p_op.kind_, p_op.at_);
    if (a.target_)
    {
      auto &target = p_state.memory_[a.target_];
      target.lengths_[{a.offset_, 0}] = size;
      const auto &from = slots[right];
      if (from.target_ && !from.drifts_ && !from.offset_ && !a.offset_)
      {
        target.text_ = p_state.memory_[from.target_].text_;
      }
    }
    break;
  }
  case Op::Match:
  {
    const auto size = Size(p_state, source, p_op.kind_, p_op.at_);
    const auto length = p_state.decisions_.Span(size);
    const auto count = static_cast<Wide>(p_op.text_.size());
    if (p_op.kind_ == Kind::Borrow && a.target_ && !a.drifts_ && length.low_ == count &&
        length.high_ == count)
    {
      const auto &cells = p_state.memory_[a.target_].cells_;
      bool known = true;
      bool same = true;
      for (size_t i = 0; known && same && i < p_op.text_.size(); ++i)
      {
        const auto it = cells.find(a.offset_ + static_cast<std::int64_t>(i));
        known = it != cells.end() && it->second.first == 1 && it->second.second.integer_;
        same = known && *it->second.second.integer_ == p_op.text_[i];
      }
      if (known)
      {
        slots[out] = Value{.integer_ = !same};
        break;
      }
    }
    slots[out] = Value{.predicate_ = numbers_.Match(size, p_op.text_)};
    break;
  }
  case Op::Construct:
    Construct(p_state, p_op, a, out);
    break;
  case Op::Text:
    Text(p_state, p_op, a);
    break;
  case Op::Fill:
    Fill(p_state, p_op, a);
    break;
  case Op::CopyText:
  case Op::Format:
    on_text_ = true;
    if (p_op.op_ == Op::Format)
    {
      Format(p_state, p_op, a, out);
    }
    else
    {
      CopyText(p_state, p_op, a, slots[right]);
    }
    on_text_ = false;
    p_state.memory_[a.target_].written_ = p_state.step_;
    break;
  case Op::Offset:
  {
    const auto index =
        right ? Known(p_state, slots[right]) : std::optional<std::int64_t>(p_op.number_);
    if (p_op.text_ == "member")
    {
      if (!Materialize(p_state, source, p_op.at_))
      {
        Abandon(p_state, "unknown field base");
        break;
      }
      slots[out] = Borrow(slots[source]);
      slots[out].offset_ += p_op.number_;
      if (p_op.length_ >= 0)
      {
        slots[out].low_ = slots[out].offset_;
        slots[out].high_ = slots[out].offset_ + p_op.length_;
      }
      break;
    }
    const bool symbolic =
        !index || *index < INT32_MIN || *index > INT32_MAX || (right && !p_op.bytes_);
    if (p_op.text_ == "element read" &&
        (symbolic || !a.target_ || p_state.memory_[a.target_].unknown_))
    {
      Gap(p_state, "unknown element read");
      slots[out] = Value{.unknown_element_ = true};
      break;
    }
    if (symbolic)
    {
      Abandon(p_state, "symbolic element address");
      break;
    }
    slots[out] = Borrow(a);
    InvalidateAliases(p_state, numbers_, out);
    if (__builtin_add_overflow(a.offset_, *index * std::max(1, p_op.bytes_), &slots[out].offset_))
    {
      Abandon(p_state, "pointer offset overflow");
    }
    if (p_op.text_.empty() || p_op.text_ == "offset")
    {
      LeaveMember(p_state.memory_[a.target_], slots[out], slots[out].offset_ - a.offset_);
    }
    if (evidence_ && out != source)
    {
      const auto name = SlotName(p_state, p_op.out_, out);
      const int target = Target(p_state, slots[out]);
      if (!name.empty() && target)
      {
        RecordEvent(p_state, p_op.at_, "alias_raw", name, target, 0);
      }
    }
    break;
  }
  case Op::Use:
    if (p_op.extent_ && slots[frame.slots_[p_op.extent_]].integer_ == 0)
    {
      break;
    }
    AccessElement(p_state, p_op, a);
    break;
  case Op::Release:
    Materialize(p_state, source, p_op.at_);
    Free(p_state, slots[source], p_op.family_, p_op.at_,
         evidence_ ? SlotName(p_state, p_op.a_, source) : std::string{});
    break;
  case Op::EndObject:
    if (a.target_ && !a.member_ && !a.drifts_)
    {
      if (evidence_)
      {
        RecordEvent(p_state, p_op.at_, "end_object", SlotName(p_state, p_op.a_, source), a.target_,
                    0);
      }
      auto &block = p_state.memory_[a.target_];
      const auto end = a.offset_ + std::max(1, p_op.bytes_);
      block.dead_objects_[a.offset_] = end;
      block.died_ = p_state.step_;
      for (const auto &[key, slot] : block.fields_)
      {
        if (Within(block, key.first, slot, a.offset_, end) && !p_state.stop_)
        {
          Drop(p_state, slot, p_op.at_, evidence_ ? SlotName(p_state, 0, slot) : std::string{},
               true);
        }
      }
      Remember(p_state.memory_[a.target_], p_op.at_, "object lifetime ended");
    }
    break;
  case Op::Destroy:
    if (a.target_ && p_state.memory_[a.target_].family_ != Family::Static)
    {
      auto &block = p_state.memory_[a.target_];
      block.ended_ = true;
      block.died_ = p_state.step_;
      if (evidence_ && TrackedTarget(p_state, a.target_))
      {
        auto sym = p_state.origin_info_[a.target_].symbol_;
        if (sym.empty())
        {
          sym = SlotName(p_state, p_op.a_, source);
        }
        RecordEvent(p_state, p_op.at_, "destroy_stack", sym, a.target_, 0);
      }
      EndFields(p_state, a.target_, p_op.at_);
      Remember(block, p_op.at_, "object lifetime ended");
    }
    break;
  case Op::Drop:
    Drop(p_state, source, p_op.at_, evidence_ ? SlotName(p_state, p_op.a_, source) : std::string{},
         evidence_ && p_state.field_slots_.contains(source));
    break;
  case Op::Detach:
    if (evidence_ && a.target_)
    {
      const auto sym = SlotName(p_state, p_op.a_, source);
      RecordEvent(p_state, p_op.at_, "detach",
                  !sym.empty() ? sym : SlotName(p_state, p_op.out_, out), a.target_,
                  a.owns_ ? a.group_ : 0);
    }
    slots[out] = Borrow(a);
    slots[source] = Value{.integer_ = 0, .deleter_ = a.deleter_};
    if (a.target_)
    {
      Remember(p_state.memory_[a.target_], p_op.at_, "ownership released to raw pointer");
    }
    break;
  case Op::Swap:
    std::swap(slots[source], slots[right]);
    InvalidateAliases(p_state, numbers_, source);
    InvalidateAliases(p_state, numbers_, right);
    if (evidence_ && (slots[source].target_ || slots[source].group_ || slots[right].target_ ||
                      slots[right].group_))
    {
      for (const auto slot : {source, right})
      {
        const auto &value = slots[slot];
        RecordEvent(p_state, p_op.at_, "after_swap", SlotName(p_state, 0, slot), value.target_,
                    value.owns_ ? value.group_ : 0);
      }
    }
    break;
  case Op::Escape:
    if (evidence_)
    {
      if (const int target = Target(p_state, a); target || a.group_)
      {
        RecordEvent(p_state, p_op.at_, "escape", SlotName(p_state, p_op.a_, source), target,
                    a.owns_ ? a.group_ : 0);
      }
    }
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
      if (evidence_)
      {
        const auto &callee = program_->at(p_op.number_);
        const bool relevant =
            callee.result_ != Kind::Plain ||
            std::ranges::any_of(callee.parameters_, [](const Parameter &p_param)
                                { return p_param.kind_ != Kind::Plain || p_param.by_reference_; });
        std::string receiver;
        int primary_target = 0;
        int primary_group = 0;
        for (size_t i = 0; i < args.size(); ++i)
        {
          const auto &value = slots[args[i]];
          const int target = Target(p_state, value);
          if (callee.has_receiver_ && i + 1 == callee.parameters_.size())
          {
            receiver = SlotName(p_state, p_op.args_[i], args[i]);
            // A container's stack storage is distinct from the item it returns.
            if (RoutineLocal(p_state, target))
            {
              if (receiver.empty())
              {
                receiver = p_state.origin_info_[target].symbol_;
              }
              continue;
            }
          }
          if (i < callee.parameters_.size() && callee.parameters_[i].by_reference_ &&
              callee.parameters_[i].kind_ == Kind::Plain)
          {
            continue;
          }
          if (target && (!primary_target ||
                         (RoutineLocal(p_state, primary_target) && !RoutineLocal(p_state, target))))
          {
            primary_target = target;
            primary_group = value.owns_ ? value.group_ : 0;
          }
        }
        if (relevant || primary_target)
        {
          const auto count = p_state.evidence_.size();
          RecordEvent(p_state, p_op.at_, "call", callee.name_, primary_target, primary_group);
          if (p_state.evidence_.size() > count && !p_state.evidence_truncated_)
          {
            p_state.evidence_.back().receiver_ = std::move(receiver);
          }
        }
      }
      Enter(p_state, p_op.number_, out, args);
      break;
    }
    [[fallthrough]];
  case Op::Opaque:
    Opaque(p_state, p_op, out);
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
    Test(p_state, p_op, out, source, right);
    break;
  case Op::Add:
  {
    const auto type = ArithmeticType(p_op.domain_, 0);
    const auto number = a.target_ ? std::optional<Wide>(a.integer_) : Exact(p_state, a);
    if (number)
    {
      slots[out] = Result(Calculate(Operation::Add, *number, p_op.number_, type));
    }
    else
    {
      const auto from = Cast(p_state, Number(p_state, source), type);
      slots[out] = Value{.predicate_ = numbers_.Compute(Operation::Add, from, p_op.number_, type)};
    }
    break;
  }
  case Op::Gap:
    if (p_op.text_ == "unnamed enum value")
    {
      if (!a.integer_)
      {
        p_state.unnamed_enum_ = true;
        Gap(p_state, p_op.text_);
        if (evidence_)
        {
          RecordEvent(p_state, p_op.at_, "unmodeled", p_op.text_);
        }
      }
      break;
    }
    Gap(p_state, p_op.text_);
    if (evidence_)
    {
      if (p_op.number_ != 0)
      {
        if (!p_state.evidence_truncated_)
        {
          PushEvent(p_state, p_op.at_, CurrentFunction(p_state), "abandoned", p_op.text_, 0, 0);
        }
        p_state.evidence_truncated_ = true;
      }
      else
      {
        RecordEvent(p_state, p_op.at_, "unmodeled", p_op.text_);
      }
    }
    p_state.stop_ |= p_op.number_ != 0;
    break;
  }
  if (from_length)
  {
    p_state.slots_[out].unknown_length_ = true;
  }
}
Report Engine::Run(int p_entry)
{
  State initial(numbers_);
  Enter(initial, p_entry, 0, {});
  Queue(std::move(initial));
  int steps = 0;
  std::vector<EvidencePath> active_paths;
  std::vector<EvidencePath> quiet_paths;
  bool overflow_active = false;
  bool overflow_quiet = false;
  while (!queue_.empty() && steps <= kSteps)
  {
    auto state = std::move(queue_.front());
    queue_.pop_front();
    while (!state.stop_ && !state.frames_.empty())
    {
      auto &frame = state.frames_.back();
      const auto &fn = program_->at(frame.function_);
      const auto &code = fn.code_;
      if (evidence_)
      {
        current_at_ = frame.pc_ >= 0 && frame.pc_ < static_cast<int>(code.size())
                          ? code[frame.pc_].at_
                          : fn.at_;
      }
      if (state.slots_.size() > 24000 || state.memory_.size() > 4096)
      {
        Abandon(state, "storage limit");
        break;
      }
      if (++steps > kSteps || ++frame.visits_[frame.pc_] > kVisits ||
          frame.pc_ >= static_cast<int>(code.size()))
      {
        Abandon(state, steps > kSteps ? "instruction limit" : "loop or control-flow limit");
        break;
      }
      ++state.step_;
      Execute(state, code[frame.pc_++]);
    }
    if (evidence_ && !state.decisions_.Contradictory() && state.decisions_.Possible(false))
    {
      if (state.guards_.size() > kEvidenceEvents)
      {
        state.guards_.resize(kEvidenceEvents);
        state.evidence_truncated_ = true;
      }
      EvidencePath path{std::move(state.guards_), std::move(state.evidence_),
                        state.evidence_truncated_};
      const bool active = !path.events_.empty() || path.truncated_;
      if (active || !path.guards_.empty())
      {
        auto &bucket = active ? active_paths : quiet_paths;
        auto &overflow = active ? overflow_active : overflow_quiet;
        if (std::ranges::find(bucket, path) == bucket.end())
        {
          if (bucket.size() < kEvidencePaths)
          {
            bucket.push_back(std::move(path));
          }
          else
          {
            overflow = true;
          }
        }
      }
    }
  }
  if (evidence_)
  {
    if (!queue_.empty())
    {
      report_.truncated_ = true;
    }
    if (!active_paths.empty())
    {
      report_.paths_ = std::move(active_paths);
      for (auto &quiet : quiet_paths)
      {
        if (report_.paths_.size() < kEvidencePaths)
        {
          report_.paths_.push_back(std::move(quiet));
        }
        else
        {
          overflow_quiet = true;
          break;
        }
      }
      if (overflow_active || overflow_quiet)
      {
        report_.truncated_ = true;
      }
    }
  }
  // A finding rests on its own path, whatever stopped the others.
  auto &findings = report_.findings_;
  report_.skipped_ = !completed_ && findings.empty() && !report_.gaps_.empty();
  std::ranges::sort(findings);
  findings.erase(std::unique(findings.begin(), findings.end(),
                             [](const Finding &p_l, const Finding &p_r)
                             { return p_l.at_ == p_r.at_ && p_l.rule_ == p_r.rule_; }),
                 findings.end());
  return std::move(report_);
}
} // namespace
Report Analyze(const Program &p_program, int p_entry, bool p_trace, bool p_evidence)
{
  return Engine(p_program, p_trace, p_evidence).Run(p_entry);
}
} // namespace cppcatch
