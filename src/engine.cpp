#include "ir.hpp"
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
  // The address lies somewhere inside its target, at an offset nobody knows.
  bool drifts_{};
  bool unknown_length_{};
  // Byte range of the array member this address was formed from, if any.
  std::int64_t low_{}, high_{-1};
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
  std::optional<std::int64_t> bytes_{};
};
struct Interval
{
  std::int64_t low_{INT64_MIN}, high_{INT64_MAX};
};
// A symbolic condition of the form "source < bound", or its opposite.
struct Comparison
{
  int source_{};
  std::int64_t bound_{};
  bool less_{};
};
// How an unknown number was computed from another one.
struct Link
{
  enum class Kind
  {
    // The result depends on the sources in a way that ranges cannot follow.
    Opaque = 0,
    // The source and a constant, combined by an operation that ranges follow.
    Computed,
    // The source plus a constant.
    Shifted,
    // The source in another type, equal wherever that type can hold it.
    Cast,
    // The source in a type that may not hold it.
    Truncated,
    // Zero or one, for whether the source is nonzero.
    Truth
  };
  Kind kind_{};
  int source_{};
  // The constant of the operation.
  std::int64_t shift_{};
  std::string op_{};
  int other_{};
};
// A decision on a number, and the bits of the original number it can depend on.
struct Decision
{
  int subject_{};
  std::uint64_t bits_{};
  bool exact_{};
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
  int step_{};
  int next_group_{1};
  int next_predicate_{1};
  bool stop_{};
  bool unnamed_enum_{};
  bool uncertain_bounds_{};
  // Set once something on this path may have released or stored an allocation unseen.
  bool blind_{};
  // Set when two results of one opaque function decided this path. They may be equal.
  bool correlated_{};
  // The same for checks on numbers computed from one another.
  bool related_{};
  std::map<int, Interval> intervals_;
  std::map<int, Comparison> comparisons_;
  std::map<int, int> origins_;
  // Objects behind unknown pointers, so that copies of one pointer share one object.
  std::map<int, int> pointees_;
  std::map<int, int> decided_origins_;
  // Unknown numbers that came from outside the program.
  std::set<int> inputs_;
  // What the type or the computation of a number allows, as opposed to a decision.
  std::map<int, Interval> domains_;
  std::map<int, Link> links_;
  // One operation on the same unknown operands always gives the same number.
  std::map<std::tuple<std::string, int, std::int64_t, int>, int> results_;
  std::map<int, int> arrays_;
  // Characters read from a string of known length, and searches in one. The
  // engine knows how long the string is but not what it says.
  std::set<int> contents_;
  bool uncertain_text_{};
  // Unknown text lengths, and the one that a decision on this path rests on.
  std::set<int> lengths_;
  int decided_length_{};
  // Characters say something about the length too.
  std::set<int> characters_;
  bool decided_character_{};
  // Decisions by the number that their subjects were computed from.
  std::map<int, std::vector<Decision>> decided_;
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
// Names for operations that are not spelled as a compound assignment.
constexpr const char *kSubtractFrom = "constant -=";
constexpr const char *kMagnitude = "abs";
constexpr std::int64_t kLowest = std::numeric_limits<std::int64_t>::min();
constexpr std::int64_t kHighest = std::numeric_limits<std::int64_t>::max();
Interval Both(const Interval &p_left, const Interval &p_right)
{
  return {std::max(p_left.low_, p_right.low_), std::min(p_left.high_, p_right.high_)};
}
bool Inside(const Interval &p_inner, const Interval &p_outer)
{
  return p_inner.low_ >= p_outer.low_ && p_inner.high_ <= p_outer.high_;
}
// The extreme values stand for "no limit" and stay where they are.
Interval Shift(Interval p_range, std::int64_t p_distance)
{
  for (auto *end : {&p_range.low_, &p_range.high_})
  {
    if (*end != kLowest && *end != kHighest && __builtin_add_overflow(*end, p_distance, end))
    {
      return {};
    }
  }
  return p_range;
}
// The same for arithmetic in a type, or nothing when an unsigned number can wrap.
std::optional<Interval> Move(const Interval &p_range, std::int64_t p_distance,
                             const Interval &p_type)
{
  const auto moved = Shift(p_range, p_distance);
  const bool wraps =
      p_type.low_ >= 0 && (!Inside(moved, p_type) || (p_distance > 0 && p_range.high_ == kHighest));
  return wraps ? std::nullopt : std::optional(moved);
}
Interval TypeRange(int p_domain)
{
  if (!p_domain)
  {
    return {};
  }
  const int bits = std::abs(p_domain) - (p_domain < 0);
  const auto high = bits >= 63 ? kHighest : (std::int64_t{1} << bits) - 1;
  return {p_domain > 0 ? 0 : bits >= 63 ? kLowest : -high - 1, high};
}
// The range of an operation on a number in the given range and a constant.
std::optional<Interval> Combine(const std::string &p_op, const Interval &p_range,
                                std::int64_t p_constant)
{
  const bool positive = p_range.low_ >= 0;
  const auto apply = [&](const auto &p_step) -> Interval
  {
    return {p_range.low_ == kLowest ? kLowest : p_step(p_range.low_),
            p_range.high_ == kHighest ? kHighest : p_step(p_range.high_)};
  };
  if (p_op == "+=")
  {
    return Shift(p_range, p_constant);
  }
  if (p_op == "-=")
  {
    return Shift(p_range, -p_constant);
  }
  if (p_op == kSubtractFrom || p_op == kMagnitude)
  {
    const auto negate = [](std::int64_t p_end) { return p_end == kLowest ? kHighest : -p_end; };
    const Interval mirrored{p_range.high_ == kHighest ? kLowest : -p_range.high_,
                            negate(p_range.low_)};
    if (p_op == kSubtractFrom)
    {
      return Shift(mirrored, p_constant);
    }
    return positive             ? p_range
           : p_range.high_ <= 0 ? mirrored
                                : Interval{0, std::max(p_range.high_, mirrored.high_)};
  }
  if (p_op == "*=" && p_constant >= 0)
  {
    if (!p_constant)
    {
      return Interval{0, 0};
    }
    const auto limit = kHighest / p_constant;
    return apply(
        [&](std::int64_t p_end)
        { return p_end > limit    ? kHighest
                 : p_end < -limit ? kLowest
                                  : p_end * p_constant; });
  }
  if (p_op == "/=" && p_constant > 0)
  {
    return apply([&](std::int64_t p_end) { return p_end / p_constant; });
  }
  if (p_op == ">>=" && p_constant >= 0 && p_constant < 63)
  {
    return apply([&](std::int64_t p_end) { return p_end >> p_constant; });
  }
  if (p_op == "&=" && p_constant >= 0)
  {
    return Interval{0, positive ? std::min(p_constant, p_range.high_) : p_constant};
  }
  if (p_op == "%=" && p_constant > 0)
  {
    return Interval{positive ? 0 : 1 - p_constant,
                    positive ? std::min(p_constant - 1, p_range.high_) : p_constant - 1};
  }
  if ((p_op == "|=" || p_op == "^=") && positive && p_constant >= 0 &&
      p_range.high_ < kHighest / 4 && p_constant < kHighest / 4)
  {
    // Neither can set a bit above the highest one of its operands.
    std::int64_t mask = 1;
    while (mask <= std::max(p_constant, p_range.high_))
    {
      mask <<= 1;
    }
    return Interval{0, mask - 1};
  }
  return std::nullopt;
}
// The numbers that an operation can have started from to give a result in the range.
std::optional<Interval> Undo(const std::string &p_op, const Interval &p_range,
                             std::int64_t p_constant)
{
  if (p_op == kSubtractFrom)
  {
    return Combine(p_op, p_range, p_constant);
  }
  if (p_op == kMagnitude)
  {
    return Interval{p_range.high_ == kHighest ? kLowest : -p_range.high_, p_range.high_};
  }
  const auto scale = p_op == ">>=" ? std::int64_t{1} << p_constant : p_constant;
  if (scale < 1 || (p_op != "*=" && p_op != "/=" && p_op != ">>="))
  {
    return std::nullopt;
  }
  if (p_op == "*=")
  {
    const auto low = p_range.low_ / scale + (p_range.low_ % scale > 0);
    const auto high = p_range.high_ / scale - (p_range.high_ % scale < 0);
    return Interval{p_range.low_ == kLowest ? kLowest : low,
                    p_range.high_ == kHighest ? kHighest : high};
  }
  // Division drops the fraction towards zero, a shift drops it downwards.
  const bool down = p_op == ">>=";
  const auto multiply = [&](std::int64_t p_end, std::int64_t p_rest)
  {
    std::int64_t result{};
    const bool overflow = __builtin_mul_overflow(p_end, scale, &result) ||
                          __builtin_add_overflow(result, p_rest, &result);
    return !overflow ? result : p_end < 0 ? kLowest : kHighest;
  };
  return Interval{multiply(p_range.low_, down || p_range.low_ > 0 ? 0 : 1 - scale),
                  multiply(p_range.high_, down || p_range.high_ >= 0 ? scale - 1 : 0)};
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
  int completed_{};
  void Gap(State &p_state, const std::string &p_reason);
  void Abandon(State &p_state, const std::string &p_reason);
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
  void Relate(State &p_state, int p_out, int p_source, const std::string &p_op,
              std::int64_t p_bound);
  std::optional<std::int64_t> Known(const State &p_state, const Value &p_value) const;
  // Everything this path says about an unknown number.
  Interval Span(const State &p_state, int p_predicate, int p_depth = 0) const;
  void Limit(State &p_state, int p_slot, int p_domain);
  // Carries a decision on a computed number back to what it was computed from.
  // Returns whether that kept everything the decision says.
  bool Narrow(State &p_state, int p_predicate);
  void Associate(State &p_state, int p_subject, bool p_exact);
  // A check that ranges cannot express still counts as a check.
  void Trust(State &p_state, const Value &p_value, int p_depth = 0);
  bool Tainted(const State &p_state, int p_predicate) const;
  bool Contents(const State &p_state, int p_predicate) const;
  int Result(State &p_state, const std::string &p_op, int p_left, std::int64_t p_right,
             int p_domain);
  void Resolve(State &p_state, int p_slot, const Location &p_at);
  // The object behind a pointer, including one that could still be null.
  int Target(const State &p_state, const Value &p_value) const;
  void Alias(State &p_state, const Instruction &p_op, int p_source, int p_out);
  void Convert(State &p_state, const Instruction &p_op, int p_source, int p_out);
  void Compound(State &p_state, const Instruction &p_op, int p_source, int p_right, int p_out);
  void Share(State &p_state, const Function &p_function, const Frame &p_frame);
  bool Suspect(State &p_state);
  void Measured(State &p_state, const Value &p_address, int p_width, int p_out);
  void Decide(State &p_state, int p_predicate, bool p_truth);
  void Queue(State p_state);
  void Enter(State &p_state, int p_id, int p_destination, const std::vector<int> &p_args);
  void Execute(State &p_state, const Instruction &p_op);
  void Exit(State &p_state, const Instruction &p_op, Value p_result);
  void ReportBug(State &p_state, const Location &p_at, int p_rule, const std::string &p_text,
                 int p_target, PathAction p_action = PathAction::Stop);
  // Set while an operation relies on what a string already holds.
  bool on_text_{};
  void Allocate(State &p_state, const Instruction &p_op, int p_out, Value p_old);
  void Free(State &p_state, Value p_value, Family p_family, const Location &p_at);
  void Drop(State &p_state, int p_slot, const Location &p_at);
  void SetOwner(State &p_state, int p_slot, Value p_value, const Instruction &p_op);
  void Escape(State &p_state, Value p_value, bool p_opaque);
  void InvalidateExposed(State &p_state);
  void EscapeFields(State &p_state);
  void Branch(State &p_state, const Instruction &p_op, int p_source);
};

// These leave every allocation accounted for. Arguments of an opaque call are
// marked individually, and a dropped path has no effect on the ones that remain.
bool Harmless(const std::string &p_gap)
{
  return p_gap == "external scalar call" || p_gap == "unnamed enum value" ||
         p_gap == "opaque call" || p_gap == "call depth limit" || p_gap == "loop unrolling" ||
         p_gap == "path limit" || p_gap == "unknown string length" ||
         p_gap == "unknown string contents" || p_gap == "exception handler";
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
  notes.insert(notes.end(), p_state.guards_.begin(), p_state.guards_.end());
  report_.findings_.push_back({at, p_rule, p_text, std::move(notes)});
  if (p_action == PathAction::Stop)
  {
    p_state.stop_ = true;
  }
}
void Engine::Queue(State p_state)
{
  if (++paths_ > kStates || queue_.size() >= kPending)
  {
    Gap(p_state, "path limit");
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
      p_state.slots_.push_back(Value{.predicate_ = p_state.next_predicate_++});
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
  frame.entered_ = p_state.frames_.empty() ? 0 : p_state.step_;
  if (!p_state.frames_.empty())
  {
    const auto &caller = p_state.frames_.back();
    frame.call_ = program_->at(caller.function_).code_[caller.pc_ - 1].at_;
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
  const bool interior = p_value.offset_ && !p_value.drifts_;
  if (block.family_ == Family::External && !block.unknown_ && !interior && !p_value.member_)
  {
    // The origin is unknown, but the caller's object still ends here.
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
    return;
  }
  if (block.freed_)
  {
    ReportBug(p_state, p_at, 3, "allocation released twice", p_value.target_);
    return;
  }
  if (block.family_ == Family::Stack || block.family_ == Family::Static || interior ||
      p_value.member_)
  {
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
    Gap(p_state, "heap destructor");
  }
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
        Abandon(p_state, size ? "zero size realloc" : "unknown realloc size");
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
  p_state.memory_.back().born_ = p_state.step_;
  p_state.memory_.back().heap_destructor_ = p_op.heap_destructor_;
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
}
// The slot may or may not hold a new value. A later decision on it must not be
// treated as independent of an earlier one.
void Engine::Forget(State &p_state, int p_slot)
{
  auto &value = p_state.slots_[p_slot];
  if (const auto old = value.predicate_; old)
  {
    bool decided = p_state.conditions_.contains(old) || p_state.intervals_.contains(old);
    for (auto it = p_state.cases_.lower_bound({old, INT32_MIN});
         !decided && it != p_state.cases_.end() && it->first.first == old; ++it)
    {
      decided = p_state.conditions_.contains(it->second);
    }
    if (decided)
    {
      p_state.decided_origins_.try_emplace(-p_slot, old);
    }
  }
  value = Value{.predicate_ = p_state.next_predicate_++};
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
    value.predicate_ = p_state.next_predicate_++;
  }
  const auto key = value.predicate_;
  if (const auto it = p_state.conditions_.find(key); it != p_state.conditions_.end() && !it->second)
  {
    return false;
  }
  p_state.conditions_[key] = true;
  auto &object = p_state.pointees_[key];
  if (!object)
  {
    object = static_cast<int>(p_state.memory_.size());
    p_state.memory_.push_back(Storage{
        .family_ = Family::External, .history_ = {{p_at, kUnknownOrigin}}, .born_ = p_state.step_});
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
  const auto known = p_state.conditions_.find(p_value.predicate_);
  const bool null = known != p_state.conditions_.end() && !known->second;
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
    if (p_state.related_)
    {
      // The checks that led here may exclude each other.
      Gap(p_state, "related conditions");
      return;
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
    value.predicate_ = p_state.next_predicate_++;
  }
  const int key = value.predicate_;
  if (const auto range = Span(p_state, key); range.low_ > 0 || range.high_ < 0)
  {
    p_state.conditions_.try_emplace(key, true);
  }
  else if (!range.low_ && !range.high_)
  {
    p_state.conditions_.try_emplace(key, false);
  }
  if (const auto it = p_state.conditions_.find(key); it != p_state.conditions_.end())
  {
    if (it->second == value.inverted_)
    {
      frame.pc_ = p_op.number_;
    }
    return;
  }
  const auto related = p_state.comparisons_.find(key);
  const auto subject = related != p_state.comparisons_.end() ? related->second.source_
                       : value.case_source_                  ? value.case_source_
                                                             : key;
  if (const auto origin = p_state.origins_.find(subject); origin != p_state.origins_.end())
  {
    const auto [it, fresh] = p_state.decided_origins_.try_emplace(origin->second, subject);
    p_state.correlated_ |= !fresh && it->second != subject;
  }
  // Two lengths, or a length and a character, can come from the same text without the
  // engine knowing it. The decisions on them may contradict each other.
  auto root = subject;
  const auto of_text = [&]
  { return p_state.lengths_.contains(root) || p_state.characters_.contains(root); };
  for (int depth = 0; depth < 8 && root && !of_text(); ++depth)
  {
    const auto it = p_state.links_.find(root);
    root = it == p_state.links_.end() ? 0 : it->second.source_;
  }
  if (p_state.lengths_.contains(root))
  {
    p_state.related_ |=
        p_state.decided_character_ || (p_state.decided_length_ && p_state.decided_length_ != root);
    p_state.decided_length_ = root;
  }
  else if (p_state.characters_.contains(root))
  {
    p_state.related_ |= p_state.decided_length_ != 0;
    p_state.decided_character_ = true;
  }
  // One of the two outcomes may contradict what the string says.
  p_state.uncertain_text_ |= Contents(p_state, subject);
  auto &forks = frame.forks_[frame.pc_ - 1];
  if (++forks.count_ > kUnrolls)
  {
    // Every earlier decision here was the one that came back to this point.
    Gap(p_state, "loop unrolling");
    const bool taken = !forks.last_;
    Decide(p_state, key, taken != value.inverted_);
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
  other.uncertain_bounds_ |= repeated && !last;
  p_state.uncertain_bounds_ |= repeated && last;
  other.frames_.back().pc_ = p_op.number_;
  Decide(other, key, value.inverted_);
  if (value.case_source_ && value.inverted_)
  {
    other.conditions_[value.case_source_] = true;
  }
  other.guards_.push_back({p_op.at_, "condition is false"});
  Queue(std::move(other));
  Decide(p_state, key, !value.inverted_);
  if (value.case_source_ && !value.inverted_)
  {
    p_state.conditions_[value.case_source_] = true;
  }
  p_state.guards_.push_back({p_op.at_, "condition is true"});
}
Interval Engine::Span(const State &p_state, int p_predicate, int p_depth) const
{
  Interval range;
  const auto meet = [&](const std::map<int, Interval> &p_known)
  {
    if (const auto it = p_known.find(p_predicate); it != p_known.end())
    {
      range = Both(range, it->second);
    }
  };
  meet(p_state.domains_);
  meet(p_state.intervals_);
  if (p_state.comparisons_.contains(p_predicate))
  {
    range = Both(range, {0, 1});
  }
  if (const auto it = p_state.links_.find(p_predicate); it != p_state.links_.end() && p_depth < 8)
  {
    const auto &[kind, source, shift, op, other] = it->second;
    const auto from = Span(p_state, source, p_depth + 1);
    const auto domain = p_state.domains_.find(p_predicate);
    const auto type = domain == p_state.domains_.end() ? Interval{} : domain->second;
    if (kind == Link::Kind::Truth)
    {
      const bool nonzero = from.low_ > 0 || from.high_ < 0;
      const bool zero = !from.low_ && !from.high_;
      range = Both(range, {nonzero, !zero});
    }
    else if (kind == Link::Kind::Shifted)
    {
      range = Both(range, Move(from, shift, type).value_or(type));
    }
    else if (kind == Link::Kind::Computed)
    {
      const auto result = Combine(op, from, shift);
      if (result && (type.low_ < 0 || Inside(*result, type)))
      {
        range = Both(range, *result);
      }
    }
    else if (kind != Link::Kind::Opaque && Inside(from, type))
    {
      // A conversion keeps every number that the new type can hold.
      range = Both(range, from);
    }
  }
  const auto exclude = [&](std::int64_t p_value)
  {
    range.low_ += range.low_ == p_value;
    range.high_ -= range.high_ == p_value;
  };
  if (const auto it = p_state.conditions_.find(p_predicate); it != p_state.conditions_.end())
  {
    if (!it->second)
    {
      return {0, 0};
    }
    exclude(0);
  }
  for (auto it = p_state.cases_.lower_bound({p_predicate, INT32_MIN});
       it != p_state.cases_.end() && it->first.first == p_predicate; ++it)
  {
    if (const auto known = p_state.conditions_.find(it->second); known != p_state.conditions_.end())
    {
      if (known->second)
      {
        return {it->first.second, it->first.second};
      }
      exclude(it->first.second);
    }
  }
  return range;
}
// The value of an unknown number once the decisions on this path leave only one,
// or 1 for a condition known to be true.
std::optional<std::int64_t> Engine::Known(const State &p_state, const Value &p_value) const
{
  if (p_value.integer_ || !p_value.predicate_ || p_value.target_)
  {
    return p_value.integer_;
  }
  const auto range = Span(p_state, p_value.predicate_);
  if (p_value.inverted_)
  {
    // The value is whether the number is zero.
    return range.low_ > 0 || range.high_ < 0     ? std::optional<std::int64_t>(0)
           : range.low_ == 0 && range.high_ == 0 ? std::optional<std::int64_t>(1)
                                                 : std::nullopt;
  }
  return range.low_ == range.high_ ? std::optional(range.low_) : std::nullopt;
}
void Engine::Limit(State &p_state, int p_slot, int p_domain)
{
  auto &value = p_state.slots_[p_slot];
  if (!p_slot || !p_domain || std::abs(p_domain) == 1 || value.target_ || value.integer_ ||
      value.inverted_ || value.failed_ || value.member_ || value.case_source_)
  {
    return;
  }
  if (!value.predicate_)
  {
    value.predicate_ = p_state.next_predicate_++;
  }
  auto &range = p_state.domains_[value.predicate_];
  range = Both(range, TypeRange(p_domain));
}
bool Engine::Narrow(State &p_state, int p_predicate)
{
  bool exact = true;
  for (int depth = 0; depth < 8; ++depth)
  {
    const auto it = p_state.links_.find(p_predicate);
    if (it == p_state.links_.end())
    {
      return exact;
    }
    const auto [kind, source, shift, op, other] = it->second;
    const auto range = Span(p_state, p_predicate);
    const auto undone =
        kind == Link::Kind::Computed ? Undo(op, range, shift) : std::optional<Interval>{};
    if (kind == Link::Kind::Truncated || kind == Link::Kind::Opaque ||
        (kind == Link::Kind::Computed && !undone))
    {
      // Someone checked part of the number. Which values that leaves is unclear, but a
      // truncated part is a number of its own with a known range.
      Trust(p_state, Value{.predicate_ = kind == Link::Kind::Truncated ? source : p_predicate});
      return false;
    }
    if (kind == Link::Kind::Truth)
    {
      if (range.low_ == range.high_)
      {
        Decide(p_state, source, range.low_ != 0);
      }
      return true;
    }
    const auto domain = p_state.domains_.find(source);
    const auto moved = undone ? *undone : Shift(range, -shift);
    if (domain == p_state.domains_.end())
    {
      return false;
    }
    // Outside the type of the source an unsigned computation has wrapped. A signed
    // one is not allowed to.
    const bool wraps = !undone && (kind == Link::Kind::Cast || domain->second.low_ >= 0);
    if (wraps && !Inside(moved, domain->second))
    {
      return false;
    }
    auto &known = p_state.intervals_[source];
    const auto narrowed = Both(known, moved);
    if (const auto left = Both(narrowed, Span(p_state, source)); left.low_ > left.high_)
    {
      // Only a wrapped computation gives this result.
      Trust(p_state, Value{.predicate_ = source});
      return false;
    }
    known = narrowed;
    // Both signs give the same magnitude, so a gap remains around zero.
    exact &= op != kMagnitude || range.low_ <= 0;
    p_predicate = source;
  }
  return false;
}
// Two decisions that ranges cannot relate can still exclude each other when they
// look at the same bits of one number.
void Engine::Associate(State &p_state, int p_subject, bool p_exact)
{
  auto root = p_subject;
  auto bits = ~std::uint64_t{0};
  for (int depth = 0; depth < 8; ++depth)
  {
    const auto it = p_state.links_.find(root);
    if (it == p_state.links_.end() || !it->second.source_)
    {
      break;
    }
    const auto &link = it->second;
    if (link.kind_ == Link::Kind::Computed && link.op_ == "&=")
    {
      bits &= static_cast<std::uint64_t>(link.shift_);
    }
    else if (link.kind_ == Link::Kind::Computed && link.op_ == ">>=")
    {
      bits <<= link.shift_;
    }
    else if (link.kind_ == Link::Kind::Shifted || link.kind_ == Link::Kind::Computed ||
             link.kind_ == Link::Kind::Opaque)
    {
      bits = ~std::uint64_t{0};
    }
    root = link.source_;
  }
  auto &decided = p_state.decided_[root];
  for (const auto &other : decided)
  {
    p_state.related_ |=
        other.subject_ != p_subject && (!p_exact || !other.exact_) && (other.bits_ & bits);
  }
  if (std::ranges::none_of(decided, [&](const Decision &p_other)
                           { return p_other.subject_ == p_subject && p_other.exact_ == p_exact; }))
  {
    decided.push_back({p_subject, bits, p_exact});
  }
}
void Engine::Trust(State &p_state, const Value &p_value, int p_depth)
{
  const auto key = p_value.predicate_;
  if (!key || p_depth > 8)
  {
    return;
  }
  p_state.inputs_.erase(key);
  if (const auto it = p_state.comparisons_.find(key); it != p_state.comparisons_.end())
  {
    Trust(p_state, Value{.predicate_ = it->second.source_}, p_depth + 1);
  }
  if (const auto it = p_state.links_.find(key); it != p_state.links_.end())
  {
    Trust(p_state, Value{.predicate_ = it->second.source_}, p_depth + 1);
    Trust(p_state, Value{.predicate_ = it->second.other_}, p_depth + 1);
  }
}
bool Engine::Tainted(const State &p_state, int p_predicate) const
{
  for (int depth = 0; p_predicate && depth < 8; ++depth)
  {
    if (p_state.inputs_.contains(p_predicate))
    {
      return true;
    }
    const auto it = p_state.links_.find(p_predicate);
    p_predicate = it == p_state.links_.end() || it->second.kind_ == Link::Kind::Opaque
                      ? 0
                      : it->second.source_;
  }
  return false;
}
bool Engine::Contents(const State &p_state, int p_predicate) const
{
  for (int depth = 0; p_predicate && depth < 8; ++depth)
  {
    if (p_state.contents_.contains(p_predicate))
    {
      return true;
    }
    const auto it = p_state.links_.find(p_predicate);
    p_predicate = it == p_state.links_.end() ? 0 : it->second.source_;
  }
  return false;
}
int Engine::Result(State &p_state, const std::string &p_op, int p_left, std::int64_t p_right,
                   int p_domain)
{
  if (!p_left)
  {
    return p_state.next_predicate_++;
  }
  auto &key = p_state.results_[{p_op, p_left, p_right, p_domain}];
  if (!key)
  {
    key = p_state.next_predicate_++;
  }
  return key;
}
void Engine::Decide(State &p_state, int p_predicate, bool p_truth)
{
  p_state.conditions_[p_predicate] = p_truth;
  // A range cannot leave out one value in the middle.
  const auto splits = [&](int p_source, std::int64_t p_value)
  {
    const auto range = Span(p_state, p_source);
    return range.low_ < p_value && range.high_ > p_value;
  };
  if (const auto it = p_state.comparisons_.find(p_predicate); it != p_state.comparisons_.end())
  {
    const auto [source, bound, less] = it->second;
    auto &interval = p_state.intervals_[source];
    if (less == p_truth)
    {
      interval.high_ = std::min(interval.high_, bound - 1);
    }
    else
    {
      interval.low_ = std::max(interval.low_, bound);
    }
    Associate(p_state, source, Narrow(p_state, source));
    return;
  }
  for (const auto &[item, key] : p_state.cases_)
  {
    if (key == p_predicate)
    {
      if (p_truth)
      {
        p_state.intervals_[item.first] = {item.second, item.second};
      }
      const bool exact = Narrow(p_state, item.first);
      Associate(p_state, item.first, exact && (p_truth || !splits(item.first, item.second)));
      return;
    }
  }
  const bool exact = Narrow(p_state, p_predicate);
  Associate(p_state, p_predicate, exact && (!p_truth || !splits(p_predicate, 0)));
}
void Engine::Relate(State &p_state, int p_out, int p_source, const std::string &p_op,
                    std::int64_t p_bound)
{
  auto &value = p_state.slots_[p_source];
  if (!value.predicate_)
  {
    value.predicate_ = p_state.next_predicate_++;
  }
  const auto source = value.predicate_;
  const bool less = p_op == "<" || p_op == "<=";
  const auto bound = p_bound + (p_op == "<=" || p_op == ">");
  const auto interval = Span(p_state, source);
  if (interval.high_ < bound || interval.low_ >= bound)
  {
    p_state.slots_[p_out] = Value{.integer_ = (interval.high_ < bound) == less};
    return;
  }
  const auto key = Result(p_state, less ? "<" : ">=", source, bound, 0);
  p_state.comparisons_[key] = {source, bound, less};
  p_state.slots_[p_out] = Value{.predicate_ = key};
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
    result = Value{.predicate_ = p_state.next_predicate_++};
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
  Value a = slots[p_left], b = slots[p_right];
  if (p_op.kind_ != Kind::Raw)
  {
    for (auto *value : {&a, &b})
    {
      value->integer_ = value->target_ ? value->integer_ : Known(p_state, *value);
    }
  }
  if (p_op.kind_ == Kind::Raw && p_right)
  {
    ComparePointers(p_state, p_op.text_, p_out, a, b);
    return;
  }
  auto integer = a.target_ ? std::optional<std::int64_t>(1) : a.integer_;
  std::int64_t number = p_op.number_;
  int source = p_left;
  auto op = p_op.text_;
  if (p_right)
  {
    if (!integer && !b.integer_)
    {
      // Whatever the other side is, someone checked these numbers.
      Trust(p_state, a);
      Trust(p_state, b);
      slots[p_out] = Value{.predicate_ = b.predicate_ && !a.inverted_ && !b.inverted_ && !b.target_
                                             ? Result(p_state, op, a.predicate_, b.predicate_, 0)
                                             : p_state.next_predicate_++};
      Gap(p_state, "symbolic comparison");
      // How two unknown numbers relate, such as a count and a capacity, often decides
      // which buffer size and index can occur together.
      p_state.uncertain_bounds_ = true;
      return;
    }
    if (b.integer_)
    {
      number = *b.integer_;
    }
    else
    {
      number = *integer;
      integer = std::nullopt;
      source = p_right;
      op = op == "<" ? ">" : op == ">" ? "<" : op == "<=" ? ">=" : op == ">=" ? "<=" : op;
    }
  }
  const bool equality = op == "==" || op == "!=" || op == "case";
  const auto value = slots[source];
  if (!integer && !value.inverted_ && !value.target_)
  {
    // The decisions so far can exclude every other value.
    integer = Known(p_state, value);
    const auto range = value.predicate_ ? Span(p_state, value.predicate_) : Interval{};
    if (!integer && equality && (number < range.low_ || number > range.high_))
    {
      slots[p_out] = Value{.integer_ = op == "!="};
      return;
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
  const bool boolean =
      value.inverted_ || value.case_source_ ||
      (value.predicate_ && Inside(Span(p_state, value.predicate_), Interval{0, 1}));
  if (equality && boolean && number == 1)
  {
    // Equal to one means true.
    slots[p_out] = value;
    slots[p_out].inverted_ = value.inverted_ != (op == "!=");
    return;
  }
  if (number < INT32_MIN || number > INT32_MAX || (value.inverted_ && (!equality || number)))
  {
    slots[p_out] = Value{.predicate_ = p_state.next_predicate_++};
    Gap(p_state, "symbolic comparison");
    return;
  }
  if (!equality)
  {
    Relate(p_state, p_out, source, op, number);
    return;
  }
  if (!slots[source].predicate_)
  {
    slots[source].predicate_ = p_state.next_predicate_++;
  }
  const auto predicate = slots[source].predicate_;
  const bool negate = op == "!=";
  if (number == 0)
  {
    slots[p_out] = Value{.predicate_ = predicate, .inverted_ = value.inverted_ != !negate};
    return;
  }
  const auto constant = static_cast<int>(number);
  if (p_state.conditions_.contains(predicate) && !p_state.conditions_.at(predicate))
  {
    slots[p_out] = Value{.integer_ = negate};
    return;
  }
  for (auto it = p_state.cases_.lower_bound({predicate, INT32_MIN});
       it != p_state.cases_.end() && it->first.first == predicate; ++it)
  {
    if (p_state.conditions_.contains(it->second) && p_state.conditions_.at(it->second))
    {
      slots[p_out] = Value{.integer_ = (it->first.second == constant) != negate};
      return;
    }
  }
  auto &key = p_state.cases_[{predicate, constant}];
  if (!key)
  {
    key = p_state.next_predicate_++;
  }
  slots[p_out] = Value{.predicate_ = key, .inverted_ = negate, .case_source_ = predicate};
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
  if (p_state.uncertain_bounds_ || p_address.drifts_ || block.unknown_ || block.ended_ ||
      block.bounds_reported_ || !high || !p_offset || !p_width || *p_width <= 0 ||
      __builtin_add_overflow(p_address.offset_, *p_offset, &offset) ||
      (offset >= low && offset <= *high - *p_width) || Suspect(p_state))
  {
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
    ReportBug(p_state, p_op.at_, 7, "null allocation result used", 0);
    return;
  }
  if (!p_address.target_)
  {
    return;
  }
  auto &block = p_state.memory_[p_address.target_];
  const auto &index = slots[frame.slots_[p_op.b_]];
  const auto position = p_op.b_ ? Known(p_state, index) : std::optional<std::int64_t>(0);
  const bool member = p_op.text_ == "member";
  std::optional<std::int64_t> offset;
  if (std::int64_t bytes{}; position && *position <= INT32_MAX && *position >= INT32_MIN &&
                            !__builtin_mul_overflow(*position, p_op.bytes_, &bytes))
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
  if (p_op.b_ && !position && index.predicate_ && !index.inverted_ && p_op.bytes_ && high &&
      !p_address.member_ && !p_address.drifts_)
  {
    // An unknown index is an error when the checks on this path leave no valid
    // value, or when outside input can still choose an invalid one.
    auto interval = Span(p_state, index.predicate_);
    if (index.case_source_)
    {
      interval = {0, 1};
    }
    const auto first = (low - p_address.offset_) / p_op.bytes_;
    const auto end = (*high - p_address.offset_) / p_op.bytes_;
    const bool never = interval.low_ >= end || interval.high_ < first;
    const bool input =
        Tainted(p_state, index.predicate_) && (interval.low_ < first || interval.high_ >= end);
    if ((never || input) && !p_state.uncertain_bounds_ && !block.unknown_ &&
        !block.bounds_reported_ && !Suspect(p_state))
    {
      block.bounds_reported_ = true;
      ReportBug(p_state, p_op.at_, 9,
                std::format("{} exceeds {}-byte {}",
                            never ? "every index allowed here" : "index from unchecked input",
                            *high - low, p_address.high_ < 0 ? "allocation" : "member"),
                p_address.target_, PathAction::Continue);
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
// Gives an unknown text length a number that later checks can agree on.
void Engine::Measured(State &p_state, const Value &p_address, int p_width, int p_out)
{
  int key = 0;
  if (p_address.target_ && !p_address.member_ && !p_address.drifts_)
  {
    auto &known = p_state.memory_[p_address.target_].lengths_[{p_address.offset_, p_width}];
    known = known ? known : p_state.next_predicate_++;
    key = known;
  }
  else
  {
    key = p_state.next_predicate_++;
  }
  p_state.lengths_.insert(key);
  // No text comes near the largest number, so adding to a length never wraps.
  p_state.domains_[key] = {0, kHighest / 2};
  p_state.slots_[p_out].predicate_ = key;
}
void Engine::Text(State &p_state, const Instruction &p_op, const Value &p_address)
{
  auto &text = p_state.memory_[p_address.target_].text_;
  const auto begin = p_address.offset_;
  const auto end = begin + std::int64_t{p_op.length_} * p_op.bytes_;
  text.Characters(begin, p_op.length_, p_op.bytes_);
  text.Zero(end, std::max(end, begin + p_op.number_));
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
    p_state.slots_[p_out] =
        exact ? Value{.integer_ = total} : Value{.predicate_ = p_state.next_predicate_++};
    if (const auto key = p_state.slots_[p_out].predicate_; key)
    {
      // A short narrow text of numbers always fits in memory. Output to a stream can
      // fail, and so can a wide text that is cut off.
      const bool fails = !p_to.target_ || p_op.bytes_ > 1 || p_op.maximum_ < 0;
      p_state.intervals_[key].low_ = fails ? -1 : 0;
      if (p_op.maximum_ >= 0)
      {
        // The result is the untruncated length, a common source of bad indices.
        p_state.intervals_[key].high_ = p_op.maximum_;
        const auto full = [&](int p_slot)
        {
          const auto &value = p_state.slots_[frame.slots_[p_slot]];
          const auto range = Span(p_state, value.predicate_);
          return !Known(p_state, value) && value.predicate_ && !value.inverted_ &&
                 range.high_ >= INT32_MAX && (!range.low_ || range.low_ <= INT32_MIN);
        };
        // A checked number may print fewer digits than its type allows.
        if (std::ranges::all_of(p_op.numbers_, full))
        {
          p_state.inputs_.insert(key);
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
  }
  if (binding)
  {
    slots[binding] = Borrow(slots[p_source]);
    if (p_op.kind_ == Kind::Raw)
    {
      InvalidateAliases(p_state, binding);
    }
  }
  else if (p_op.text_ != "optional" && (p_op.kind_ == Kind::Raw || p_op.kind_ == Kind::Borrow))
  {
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
    Trust(p_state, slots[frame.slots_[arg]]);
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
  const auto result = p_state.next_predicate_++;
  for (const auto arg : p_op.args_)
  {
    // A later check on the result can say something about the number passed in.
    const auto &number = slots[frame.slots_[arg]];
    auto &link = p_state.links_[result];
    if (number.predicate_ && !number.target_)
    {
      (link.source_ ? link.other_ : link.source_) = number.predicate_;
    }
  }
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
  const auto known = p_state.conditions_.find(value.predicate_);
  if (known != p_state.conditions_.end() && known->second)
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
    p_state.slots_[p_out] = Value{.predicate_ = p_state.next_predicate_++};
    return;
  }
  auto value = Borrow(p_state.slots_[p_source]);
  const bool inside = p_op.text_ == "inside";
  value.drifts_ |= inside;
  value.predicate_ = 0;
  if (p_op.number_ && !value.member_)
  {
    value.predicate_ = p_state.next_predicate_++;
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
  const auto bits = p_op.number_;
  const bool is_signed = p_op.text_ == "signed";
  if (a.integer_ && p_op.text_ == "bool")
  {
    slots[p_out] = Value{.integer_ = *a.integer_ != 0};
    return;
  }
  if (a.integer_ && bits > 0 && bits < 63)
  {
    const auto modulus = std::int64_t{1} << bits;
    auto result = *a.integer_ & (modulus - 1);
    if (is_signed && result >= modulus / 2)
    {
      result -= modulus;
    }
    slots[p_out] = Value{.integer_ = result};
    return;
  }
  if (a.integer_)
  {
    slots[p_out] = p_op.text_ == "unsigned" && *a.integer_ < 0 ? Value{} : a;
    return;
  }
  // The result of a test is already zero or one.
  if (p_op.text_ == "bool" || a.inverted_ || a.case_source_ ||
      (a.predicate_ && p_state.comparisons_.contains(a.predicate_)))
  {
    slots[p_out] = a;
    return;
  }
  if (a.target_)
  {
    slots[p_out] = Value{};
    return;
  }
  if (!a.predicate_)
  {
    slots[p_source].predicate_ = p_state.next_predicate_++;
  }
  const auto key = slots[p_source].predicate_;
  const auto type = TypeRange(is_signed ? -bits : bits);
  if (p_op.domain_ == 1)
  {
    const auto truth = Result(p_state, "bool", key, 0, 0);
    p_state.links_[truth] = {Link::Kind::Truth, key, 0};
    p_state.domains_[truth] = {0, 1};
    slots[p_out] = Value{.predicate_ = truth};
    return;
  }
  if (const auto range = Span(p_state, key); Inside(range, type))
  {
    slots[p_out] = slots[p_source];
    return;
  }
  if (p_source == p_out && bits >= 32)
  {
    // The result of arithmetic in its own type. Signed overflow is not allowed.
    auto &domain = p_state.domains_[key];
    domain = is_signed ? Both(domain, type) : type;
    if (!is_signed)
    {
      p_state.intervals_.erase(key);
    }
    return;
  }
  const auto result = Result(p_state, "cast", key, is_signed ? -bits : bits, 0);
  const bool widens = p_op.domain_ && bits >= std::abs(p_op.domain_);
  p_state.links_[result] = {widens ? Link::Kind::Cast : Link::Kind::Truncated, key, 0};
  p_state.domains_[result] = type;
  if (!widens && Tainted(p_state, key))
  {
    // A check on this part does not say anything about the whole, or the reverse.
    p_state.inputs_.insert(result);
  }
  slots[p_out] = Value{.predicate_ = result};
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
    InvalidateAliases(p_state, p_out);
    if (small && p_op.bytes_ && !__builtin_add_overflow(a.offset_, delta, &offset))
    {
      slots[p_out] = a;
      slots[p_out].offset_ = offset;
      LeaveMember(p_state.memory_[a.target_], slots[p_out], delta);
    }
    else if (a.target_ && !a.member_ && !a.owns_)
    {
      slots[p_out] = a;
      slots[p_out].drifts_ = true;
    }
    else
    {
      slots[p_out] = {};
      Gap(p_state, "symbolic offset");
      Escape(p_state, a, false);
    }
    return;
  }
  const auto a = slots[p_source], other = slots[p_right];
  const auto left = a.target_ ? a.integer_ : Known(p_state, a);
  slots[p_out] = {};
  const auto symbolic = [](const Value &p_value)
  {
    return p_value.predicate_ && !p_value.integer_ && !p_value.inverted_ && !p_value.target_ &&
           !p_value.case_source_;
  };
  if (!left || !b)
  {
    const bool swapped =
        left && (op == "+=" || op == "-=" || op == "*=" || op == "&=" || op == "|=" || op == "^=");
    const auto name = swapped && op == "-=" ? std::string(kSubtractFrom) : op;
    const auto &number = swapped ? other : a;
    const auto constant = swapped ? left : b;
    if (!symbolic(number) || (!constant && !symbolic(other)))
    {
      const auto key = p_state.next_predicate_++;
      slots[p_out].predicate_ = key;
      p_state.links_[key] = {Link::Kind::Opaque, a.predicate_, 0, {}, other.predicate_};
      return;
    }
    const auto key = constant
                         ? Result(p_state, name, number.predicate_, *constant, p_op.domain_)
                         : Result(p_state, op + "?", a.predicate_, other.predicate_, p_op.domain_);
    slots[p_out].predicate_ = key;
    const auto from = Span(p_state, number.predicate_);
    if (const bool moves = op == "+=" || (op == "-=" && !swapped); moves && constant)
    {
      const auto distance = op == "-=" ? -*constant : *constant;
      const auto type = TypeRange(p_op.domain_);
      p_state.domains_[key] = Both(type, Move(from, distance, type).value_or(type));
      p_state.links_[key] = {Link::Kind::Shifted, number.predicate_, distance};
    }
    else if (const auto range = constant ? Combine(name, from, *constant) : std::nullopt; range)
    {
      p_state.domains_[key] = *range;
      p_state.links_[key] = {Link::Kind::Computed, number.predicate_, *constant, name};
    }
    else
    {
      p_state.links_[key] = {Link::Kind::Opaque, number.predicate_, 0, {}, other.predicate_};
    }
    return;
  }
  if (*left < INT32_MIN || *left > INT32_MAX || !small)
  {
    return;
  }
  const auto n = *left;
  auto &result = slots[p_out].integer_;
  if (op == kMagnitude)
  {
    result = n < 0 ? -n : n;
  }
  else if (op == "+=")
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
      InvalidateAliases(p_state, slot);
    }
    if (binding && !slots[binding].owns_)
    {
      slots[binding] = zero && bytes && *bytes >= p_op.length_ && p_op.length_ > 0
                           ? Value{.integer_ = 0}
                           : Value{};
      if (p_op.text_ == "input")
      {
        const auto predicate = p_state.next_predicate_++;
        slots[binding].predicate_ = predicate;
        p_state.inputs_.insert(predicate);
      }
      InvalidateAliases(p_state, binding);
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
        Escape(p_state, a, true);
        Escape(p_state, slots[out], true);
        break;
      }
      Abandon(p_state, "unknown record copy");
      break;
    }
    const auto from_block = slots[source].target_;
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
        InvalidateAliases(p_state, slot);
      }
    }
    std::vector<std::pair<std::pair<std::int64_t, int>, int>> copies;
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
      copies.push_back({{offset, field.second}, static_cast<int>(slots.size())});
      slots.push_back(value);
    }
    for (const auto &[field, slot] : copies)
    {
      fields[field] = slot;
    }
    break;
  }
  case Op::Unknown:
    slots[out] = Value{.predicate_ = p_state.next_predicate_++};
    if (p_op.text_ == "length")
    {
      Materialize(p_state, source, p_op.at_);
      Measured(p_state, slots[source], 0, out);
    }
    if (p_op.text_ == "input")
    {
      p_state.inputs_.insert(slots[out].predicate_);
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
  {
    const auto first = Known(p_state, a), second = Known(p_state, slots[right]);
    slots[out] = {};
    if (first && second && *first >= 0 && *second >= 0 &&
        (*second == 0 || *first <= INT32_MAX / *second))
    {
      slots[out].integer_ = *first * *second;
    }
    else if (first || second)
    {
      // A number times a constant is still limited by the checks on the number.
      const auto &number = first ? slots[right] : a;
      const auto constant = first ? *first : *second;
      if (number.predicate_ && !number.inverted_ && !number.target_)
      {
        const auto key = Result(p_state, "*=", number.predicate_, constant, p_op.domain_);
        if (const auto range = Combine("*=", Span(p_state, number.predicate_), constant); range)
        {
          p_state.domains_[key] = *range;
          p_state.links_[key] = {Link::Kind::Computed, number.predicate_, constant, "*="};
        }
        slots[out].predicate_ = key;
      }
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
      Measured(p_state, slots[source], p_op.bytes_, out);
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
    Value result{.predicate_ = p_state.next_predicate_++};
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
        p_state.conditions_[result.predicate_] = !*zero;
        p_state.contents_.insert(result.predicate_);
      }
      ReplaceCells(block, address.offset_, address.offset_ + p_op.bytes_);
      block.cells_[address.offset_] = {p_op.bytes_, result};
      if (p_op.bytes_ == 1 && !result.integer_)
      {
        p_state.characters_.insert(result.predicate_);
      }
    }
    slots[out] = result;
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
    InvalidateAliases(p_state, out);
    if (__builtin_add_overflow(a.offset_, *index * std::max(1, p_op.bytes_), &slots[out].offset_))
    {
      Abandon(p_state, "pointer offset overflow");
    }
    if (p_op.text_.empty() || p_op.text_ == "offset")
    {
      LeaveMember(p_state.memory_[a.target_], slots[out], slots[out].offset_ - a.offset_);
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
    Free(p_state, slots[source], p_op.family_, p_op.at_);
    break;
  case Op::EndObject:
    if (a.target_ && !a.member_ && !a.drifts_)
    {
      auto &block = p_state.memory_[a.target_];
      const auto end = a.offset_ + std::max(1, p_op.bytes_);
      block.dead_objects_[a.offset_] = end;
      block.died_ = p_state.step_;
      for (const auto &[key, slot] : block.fields_)
      {
        if (Within(block, key.first, slot, a.offset_, end) && !p_state.stop_)
        {
          Drop(p_state, slot, p_op.at_);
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
    if (const auto number = a.target_ ? a.integer_ : Known(p_state, a); number)
    {
      slots[out] = Value{.integer_ = *number + p_op.number_};
    }
    else if (a.predicate_ && !a.inverted_)
    {
      // Transfer previously tested equalities through a constant translation.
      const auto type = TypeRange(p_op.domain_);
      const auto moved = Move(Span(p_state, a.predicate_), p_op.number_, type);
      const auto key = Result(p_state, "+=", a.predicate_, p_op.number_, p_op.domain_);
      slots[out] = Value{.predicate_ = key};
      p_state.links_[key] = {Link::Kind::Shifted, a.predicate_, p_op.number_};
      p_state.domains_[key] = type;
      if (moved)
      {
        p_state.domains_[key] = Both(type, *moved);
        if (p_state.intervals_.contains(a.predicate_))
        {
          p_state.intervals_[key] = Both(type, *moved);
        }
      }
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
        Gap(p_state, p_op.text_);
      }
      break;
    }
    Gap(p_state, p_op.text_);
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
  State initial;
  Enter(initial, p_entry, 0, {});
  Queue(std::move(initial));
  int steps = 0;
  while (!queue_.empty() && steps <= kSteps)
  {
    auto state = std::move(queue_.front());
    queue_.pop_front();
    while (!state.stop_ && !state.frames_.empty())
    {
      auto &frame = state.frames_.back();
      const auto &code = program_->at(frame.function_).code_;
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
Report Analyze(const Program &p_program, int p_entry, bool p_trace)
{
  return Engine(p_program, p_trace).Run(p_entry);
}
} // namespace cppcatch
