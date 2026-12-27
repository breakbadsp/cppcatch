#include "numbers.hpp"
#include <algorithm>
#include <cstdlib>
#include <iterator>

namespace cppcatch
{
namespace
{
constexpr int kDepth = 32;
constexpr size_t kCandidates = 256;
constexpr int kEdgeValues = 70;
constexpr size_t kThresholds = 4096;
constexpr int kAttempts = 20000;
constexpr size_t kGroupLimit = 256;
// Arithmetic in a wider type is not followed.
constexpr int kExact = 64;
bool IsExact(int p_type)
{
  return std::abs(p_type) <= kExact;
}
Wide Power(int p_bits)
{
  return Wide{1} << p_bits;
}
// Stays far outside every type when the product is too large.
Wide Times(Wide p_left, Wide p_right)
{
  Wide result{};
  const bool negative = (p_left < 0) != (p_right < 0);
  return __builtin_mul_overflow(p_left, p_right, &result) || result > kUnlimited ||
                 result < -kUnlimited
             ? (negative ? -kUnlimited : kUnlimited)
             : result;
}
bool Overlaps(const Interval &p_left, const Interval &p_right)
{
  return p_left.low_ <= p_right.high_ && p_right.low_ <= p_left.high_;
}
bool Contains(const Interval &p_range, Wide p_value)
{
  return p_value >= p_range.low_ && p_value <= p_range.high_;
}
bool IsTruthOperation(Operation p_operation)
{
  return p_operation == Operation::Truth || p_operation == Operation::Not ||
         p_operation == Operation::Less || p_operation == Operation::Equal;
}
Wide Wrap(Wide p_value, int p_type)
{
  if (!p_type || !IsExact(p_type))
  {
    return p_value;
  }
  const auto modulus = Power(std::abs(p_type));
  auto result = p_value % modulus;
  result += result < 0 ? modulus : 0;
  return p_type < 0 && result >= modulus / 2 ? result - modulus : result;
}
// The exact result before it is put into its type, or nothing for an undefined one.
std::optional<Wide> Apply(Operation p_op, Wide p_left, Wide p_right)
{
  if (p_op == Operation::Add)
  {
    return p_left + p_right;
  }
  if (p_op == Operation::Subtract)
  {
    return p_left - p_right;
  }
  if (p_op == Operation::SubtractFrom)
  {
    return p_right - p_left;
  }
  if (p_op == Operation::Multiply)
  {
    Wide result{};
    const bool overflow = __builtin_mul_overflow(p_left, p_right, &result);
    return overflow ? std::nullopt : std::optional(result);
  }
  if (p_op == Operation::Divide || p_op == Operation::Remainder)
  {
    return !p_right                    ? std::nullopt
           : p_op == Operation::Divide ? std::optional(p_left / p_right)
                                       : std::optional(p_left % p_right);
  }
  if (p_op == Operation::ShiftLeft || p_op == Operation::ShiftRight)
  {
    if (p_right < 0 || p_right > 63)
    {
      return std::nullopt;
    }
    const int bits = static_cast<int>(p_right);
    return p_op == Operation::ShiftRight ? std::optional(p_left >> bits)
                                         : Apply(Operation::Multiply, p_left, Power(bits));
  }
  if (p_op == Operation::And)
  {
    return p_left & p_right;
  }
  if (p_op == Operation::Or)
  {
    return p_left | p_right;
  }
  if (p_op == Operation::Xor)
  {
    return p_left ^ p_right;
  }
  if (p_op == Operation::Least)
  {
    return std::min(p_left, p_right);
  }
  if (p_op == Operation::Greatest)
  {
    return std::max(p_left, p_right);
  }
  if (p_op == Operation::Magnitude)
  {
    return p_left < 0 ? -p_left : p_left;
  }
  if (p_op == Operation::Truth)
  {
    return p_left != 0;
  }
  if (p_op == Operation::Not)
  {
    return p_left == 0;
  }
  if (p_op == Operation::Less)
  {
    return p_left < p_right;
  }
  if (p_op == Operation::Equal)
  {
    return p_left == p_right;
  }
  return p_op == Operation::Cast ? std::optional(p_left) : std::nullopt;
}
// The range of an operation on a range and a constant, before it is put into a type.
std::optional<Interval> Forward(Operation p_op, const Interval &p_range, Wide p_constant)
{
  const auto [low, high] = p_range;
  const auto ends = [&]() -> std::optional<Interval>
  {
    const auto first = Apply(p_op, low, p_constant), second = Apply(p_op, high, p_constant);
    return first && second
               ? std::optional(Interval{std::min(*first, *second), std::max(*first, *second)})
               : std::nullopt;
  };
  if (p_op == Operation::Add || p_op == Operation::Subtract || p_op == Operation::SubtractFrom ||
      p_op == Operation::Multiply || p_op == Operation::Divide || p_op == Operation::ShiftLeft ||
      p_op == Operation::ShiftRight || p_op == Operation::Least || p_op == Operation::Greatest ||
      p_op == Operation::Cast)
  {
    return ends();
  }
  if (p_op == Operation::Magnitude)
  {
    const auto range = *ends();
    return Interval{low <= 0 && high >= 0 ? 0 : range.low_, range.high_};
  }
  if (p_op == Operation::Truth || p_op == Operation::Not)
  {
    const bool nonzero = low > 0 || high < 0, zero = !low && !high;
    return p_op == Operation::Truth ? Interval{nonzero, !zero} : Interval{zero, !nonzero};
  }
  if (p_op == Operation::Less)
  {
    return Interval{high < p_constant, low < p_constant};
  }
  if (p_op == Operation::Equal)
  {
    return Interval{low == p_constant && high == p_constant,
                    low <= p_constant && high >= p_constant};
  }
  if (p_op == Operation::Remainder && p_constant)
  {
    const auto most = (p_constant < 0 ? -p_constant : p_constant) - 1;
    return Interval{low < 0 ? std::max(low, -most) : 0, high > 0 ? std::min(high, most) : 0};
  }
  if (p_op == Operation::And && p_constant >= 0)
  {
    return Interval{0, low >= 0 ? std::min(p_constant, high) : p_constant};
  }
  if (p_op == Operation::And && low >= 0)
  {
    return Interval{0, high};
  }
  if ((p_op == Operation::Or || p_op == Operation::Xor) && low >= 0 && p_constant >= 0)
  {
    // Neither can set a bit above the highest one of its operands.
    Wide mask = 1;
    while (mask <= std::max(p_constant, high))
    {
      mask *= 2;
    }
    return Interval{p_op == Operation::Or ? std::max(low, p_constant) : 0, mask - 1};
  }
  return std::nullopt;
}
Wide DivideDown(Wide p_value, Wide p_by)
{
  return p_value / p_by - (p_value % p_by < 0);
}
// The numbers that an operation without a wrap can have started from.
std::optional<Interval> Undo(Operation p_op, const Interval &p_range, Wide p_constant)
{
  const auto [low, high] = p_range;
  if (p_op == Operation::Add)
  {
    return Interval{low - p_constant, high - p_constant};
  }
  if (p_op == Operation::SubtractFrom)
  {
    return Interval{p_constant - high, p_constant - low};
  }
  if (p_op == Operation::Cast)
  {
    return p_range;
  }
  if (p_op == Operation::Magnitude)
  {
    return Interval{-high, high};
  }
  if (p_op == Operation::Least)
  {
    return Interval{low, high >= p_constant ? kUnlimited : high};
  }
  if (p_op == Operation::Greatest)
  {
    return Interval{low <= p_constant ? -kUnlimited : low, high};
  }
  if ((p_op == Operation::Multiply || p_op == Operation::Divide) && p_constant < 1)
  {
    return std::nullopt;
  }
  if (p_op == Operation::Multiply)
  {
    return Interval{-DivideDown(-low, p_constant), DivideDown(high, p_constant)};
  }
  if (p_op == Operation::Divide)
  {
    // The fraction is dropped towards zero.
    return Interval{Times(low, p_constant) - (low > 0 ? 0 : p_constant - 1),
                    Times(high, p_constant) + (high >= 0 ? p_constant - 1 : 0)};
  }
  if (p_op == Operation::ShiftRight && p_constant >= 0 && p_constant < 64)
  {
    const auto scale = Power(static_cast<int>(p_constant));
    return Interval{Times(low, scale), Times(high, scale) + scale - 1};
  }
  return std::nullopt;
}
// Whether a result outside its type can wrap to a value in the range.
bool WrapsInto(const Interval &p_result, int p_type, const Interval &p_range)
{
  const auto type = TypeRange(p_type);
  const auto meets = [&](Wide p_low, Wide p_high)
  {
    if (p_low > p_high)
    {
      return false;
    }
    const auto low = Wrap(p_low, p_type), high = Wrap(p_high, p_type);
    return p_high - p_low >= Power(std::abs(p_type)) || low > high ||
           (low <= p_range.high_ && high >= p_range.low_);
  };
  return meets(p_result.low_, std::min(p_result.high_, type.low_ - 1)) ||
         meets(std::max(p_result.low_, type.high_ + 1), p_result.high_);
}
// Signed arithmetic is not allowed to leave its type. Conversions and left shifts can.
bool CanWrap(Operation p_operation, int p_type)
{
  return p_type > 0 ||
         (p_type < 0 && (p_operation == Operation::Cast || p_operation == Operation::ShiftLeft));
}
bool CanWrap(const Numbers::Node &p_node)
{
  return CanWrap(p_node.operation_, p_node.type_);
}
// Values worth trying for the source of an operation that gave the value.
void Sources(const Numbers::Node &p_link, Wide p_value, const std::vector<Wide> &p_seeds,
             std::set<Wide> &p_out)
{
  const auto &op = p_link.operation_;
  const Wide constant = p_link.constant_;
  const auto modulus = p_link.type_ ? Power(std::abs(p_link.type_)) : Wide{0};
  if (op == Operation::Remainder || op == Operation::And || op == Operation::Or ||
      op == Operation::Xor)
  {
    for (const auto seed : p_seeds)
    {
      if (op == Operation::Remainder && constant)
      {
        const auto base = seed - seed % constant + p_value;
        p_out.insert({base, base + constant, base - constant});
      }
      else if (op == Operation::And)
      {
        p_out.insert(p_value | (seed & ~constant));
      }
    }
    if (op != Operation::Remainder && op != Operation::And)
    {
      p_out.insert({p_value ^ constant, p_value, p_value & ~constant});
    }
    return;
  }
  if (op == Operation::Truth || op == Operation::Not)
  {
    p_out.insert({0, 1, -1});
    return;
  }
  for (const auto value : {p_value, p_value + modulus, p_value - modulus})
  {
    if (op == Operation::Add)
    {
      p_out.insert(value - constant);
    }
    else if (op == Operation::SubtractFrom)
    {
      p_out.insert(constant - value);
    }
    else if (op == Operation::Magnitude)
    {
      p_out.insert({value, -value});
    }
    else if ((op == Operation::Multiply && constant) || op == Operation::ShiftLeft)
    {
      const auto scale =
          op == Operation::Multiply ? constant : Power(static_cast<int>(constant & 63));
      p_out.insert({value / scale, value / scale + 1, value / scale - 1});
    }
    else if ((op == Operation::Divide && constant) || op == Operation::ShiftRight)
    {
      const auto scale =
          op == Operation::Divide ? constant : Power(static_cast<int>(constant & 63));
      const auto product = Times(value, scale);
      p_out.insert({product, product + scale - 1, product - scale + 1});
    }
    else
    {
      p_out.insert(value);
    }
  }
}
} // namespace
Interval Both(const Interval &p_left, const Interval &p_right)
{
  return {std::max(p_left.low_, p_right.low_), std::min(p_left.high_, p_right.high_)};
}
bool Inside(const Interval &p_inner, const Interval &p_outer)
{
  return p_inner.low_ >= p_outer.low_ && p_inner.high_ <= p_outer.high_;
}
Interval TypeRange(int p_type)
{
  if (!p_type)
  {
    return {};
  }
  if (!IsExact(p_type))
  {
    // The limits stand for everything beyond them. No constant is that far out.
    return {p_type > 0 ? 0 : -kUnlimited, kUnlimited};
  }
  return p_type > 0 ? Interval{0, Power(p_type) - 1}
                    : Interval{-Power(-p_type - 1), Power(-p_type - 1) - 1};
}
std::optional<Operation> ParseOperation(const std::string &p_text)
{
  static const std::map<std::string, Operation> kNames = {
      {"+=", Operation::Add},         {"-=", Operation::Subtract},   {"*=", Operation::Multiply},
      {"/=", Operation::Divide},      {"%=", Operation::Remainder},  {"<<=", Operation::ShiftLeft},
      {">>=", Operation::ShiftRight}, {"&=", Operation::And},        {"|=", Operation::Or},
      {"^=", Operation::Xor},         {"abs", Operation::Magnitude}, {"<", Operation::Less},
      {"==", Operation::Equal}};
  const auto it = kNames.find(p_text);
  return it == kNames.end() ? std::nullopt : std::optional(it->second);
}
int Numbers::Insert(Node p_node)
{
  const auto number = static_cast<int>(nodes_.size());
  p_node.root_ = p_node.root_ ? p_node.root_ : number;
  nodes_.push_back(std::move(p_node));
  return number;
}
int Numbers::Fresh(const Interval &p_domain)
{
  return Insert({.domain_ = p_domain});
}
int Numbers::Parameter()
{
  return Insert({.parameter_ = true});
}
int Numbers::Constant(Wide p_value)
{
  auto &key = constants_[p_value];
  key = key ? key : Fresh({p_value, p_value});
  return key;
}
int Numbers::Length(const Interval &p_domain)
{
  return Insert({.domain_ = p_domain, .length_ = true});
}
int Numbers::Derive(std::vector<int> p_sources)
{
  return Insert({.operation_ = Operation::Derived, .sources_ = std::move(p_sources)});
}
int Numbers::Unsupported(std::vector<int> p_sources)
{
  const auto key = Derive(std::move(p_sources));
  nodes_[key].unsupported_ = true;
  return key;
}
void Numbers::Describe(int p_length, std::int64_t p_index, int p_character)
{
  const auto add = [&](int p_number, int p_other)
  {
    auto &text = nodes_[p_number].text_;
    if (std::ranges::find(text, std::pair{p_index, p_other}) == text.end())
    {
      text.emplace_back(p_index, p_other);
    }
  };
  add(p_length, p_character);
  add(p_character, p_length);
}
int Numbers::Match(int p_length, const std::string &p_literal)
{
  auto &key = matches_[{p_length, p_literal}];
  if (!key)
  {
    if (!nodes_[p_length].length_)
    {
      // A slice has a computed size. Its characters need not be the original prefix.
      const auto equal =
          Compute(Operation::Equal, p_length, static_cast<Wide>(p_literal.size()), 1);
      const auto same =
          p_literal.empty() ? equal : Combine(Operation::And, equal, Fresh({0, 1}), 1);
      key = Compute(Operation::Not, same, 0, 1);
      return key;
    }
    key = Fresh(TypeRange(-32));
    nodes_[key].literals_.emplace_back(p_literal, p_length);
    nodes_[p_length].literals_.emplace_back(p_literal, key);
  }
  return key;
}
void Numbers::SetType(int p_number, int p_type)
{
  auto &node = nodes_[p_number];
  if (node.type_ || !p_type ||
      (node.operation_ != Operation::Leaf && node.operation_ != Operation::Derived))
  {
    return;
  }
  node.type_ = p_type;
  node.domain_ = Both(node.domain_, TypeRange(p_type));
}
bool Numbers::IsTruth(int p_number) const
{
  return IsTruthOperation(nodes_[p_number].operation_);
}
int Numbers::Unfollowed(Operation p_operation, int p_left, Wide p_constant, int p_type, int p_right)
{
  auto &key = results_[{p_operation, p_left, p_constant, p_type, p_right}];
  if (!key)
  {
    key = Unsupported({p_left, p_right});
    SetType(key, p_type);
  }
  return key;
}
int Numbers::Compute(Operation p_operation, int p_source, Wide p_constant, int p_type)
{
  const auto domain = nodes_[p_source].domain_;
  if (nodes_[p_source].operation_ == Operation::Leaf && domain.low_ == domain.high_)
  {
    // A computed number keeps its origin, whose value may make it undefined.
    if (const auto result = Calculate(p_operation, domain.low_, p_constant, p_type))
    {
      return Constant(*result);
    }
  }
  if (p_type < -kExact && Inside(domain, TypeRange(-kExact)) &&
      (p_operation == Operation::Add || p_operation == Operation::Subtract ||
       p_operation == Operation::SubtractFrom || p_operation == Operation::Multiply))
  {
    // An operation widened before it was evaluated can still fit in the exact type.
    if (const auto range = Forward(p_operation, domain, p_constant);
        range && Inside(*range, TypeRange(-kExact)))
    {
      p_type = -kExact;
    }
  }
  if (!IsExact(p_type))
  {
    return Unfollowed(p_operation, p_source, p_constant, p_type, 0);
  }
  const bool power = p_constant > 0 && !(p_constant & (p_constant - 1));
  if (p_operation == Operation::Subtract)
  {
    p_operation = Operation::Add;
    p_constant = -p_constant;
  }
  else if (p_operation == Operation::Remainder && power && domain.low_ >= 0)
  {
    // Checks that spell one test in two ways agree with each other.
    p_operation = Operation::And;
    --p_constant;
  }
  if (p_operation == Operation::Add)
  {
    if (!p_constant)
    {
      return p_source;
    }
    // A counter adds one many times. Keep one step from where it started. Signed steps
    // in opposite directions can overflow in between.
    const auto &before = nodes_[p_source];
    if (before.operation_ == Operation::Add && !before.other_ && before.type_ == p_type &&
        (p_type > 0 || (before.constant_ < 0) == (p_constant < 0)))
    {
      return Compute(p_operation, before.source_, before.constant_ + p_constant, p_type);
    }
  }
  auto &key = results_[{p_operation, p_source, p_constant, p_type, 0}];
  if (!key)
  {
    Node node{.operation_ = p_operation,
              .source_ = p_source,
              .constant_ = p_constant,
              .type_ = p_type,
              .root_ = nodes_[p_source].root_};
    const auto type = TypeRange(p_type);
    const auto forward = Forward(p_operation, domain, p_constant);
    node.domain_ = forward && (!CanWrap(node) || Inside(*forward, type)) && Overlaps(*forward, type)
                       ? Both(*forward, type)
                       : type;
    key = Insert(std::move(node));
  }
  return key;
}
int Numbers::Combine(Operation p_operation, int p_left, int p_right, int p_type)
{
  if (!IsExact(p_type))
  {
    return Unfollowed(p_operation, p_left, 0, p_type, p_right);
  }
  if (const auto &right = nodes_[p_right];
      right.operation_ == Operation::Leaf && right.domain_.low_ == right.domain_.high_)
  {
    return Compute(p_operation, p_left, right.domain_.low_, p_type);
  }
  auto &key = results_[{p_operation, p_left, 0, p_type, p_right}];
  if (!key)
  {
    Node node{.operation_ = p_operation,
              .source_ = p_left,
              .other_ = p_right,
              .type_ = p_type,
              .domain_ = TypeRange(p_type)};
    if (nodes_[p_left].root_ == nodes_[p_right].root_)
    {
      node.root_ = nodes_[p_left].root_;
    }
    else
    {
      node.sources_ = {p_left, p_right};
    }
    key = Insert(std::move(node));
  }
  return key;
}
Interval Decisions::Span(int p_number) const
{
  return SpanAt(p_number, 0, true);
}
Interval Decisions::SpanAt(int p_number, int p_depth, bool p_text) const
{
  const auto &node = numbers_->At(p_number);
  auto range = node.domain_;
  if (const auto it = ranges_.find(p_number); it != ranges_.end())
  {
    range = Both(range, it->second);
  }
  if (const auto it = truths_.find(p_number);
      it != truths_.end() && IsTruthOperation(node.operation_))
  {
    return {it->second, it->second};
  }
  if (p_depth >= kDepth)
  {
    return range;
  }
  if (node.source_ && !node.other_)
  {
    const auto source = SpanAt(node.source_, p_depth + 1, p_text);
    if (node.operation_ == Operation::Equal && ExcludedValue(node.source_, node.constant_))
    {
      return {0, 0};
    }
    if ((node.operation_ == Operation::Truth || node.operation_ == Operation::Not) &&
        ExcludedValue(node.source_, 0))
    {
      // A range cannot leave out zero in the middle.
      const bool truth = node.operation_ == Operation::Truth;
      return {truth, truth};
    }
    const auto forward = Forward(node.operation_, source, node.constant_);
    if (forward && (!CanWrap(node) || Inside(*forward, TypeRange(node.type_))))
    {
      range = Both(range, *forward);
    }
  }
  std::set<Wide> known;
  if (const auto it = excluded_.find(p_number); it != excluded_.end())
  {
    known = it->second;
  }
  if (p_text)
  {
    RelateText(p_number, p_depth + 1, range, known);
  }
  while (known.contains(range.low_) && range.low_ <= range.high_)
  {
    ++range.low_;
  }
  while (known.contains(range.high_) && range.low_ <= range.high_)
  {
    --range.high_;
  }
  return range;
}
void Decisions::RelateText(int p_number, int p_depth, Interval &p_range,
                           std::set<Wide> &p_excluded) const
{
  const auto &node = numbers_->At(p_number);
  const auto zero = [&](int p_part)
  {
    const auto value = SpanAt(p_part, p_depth, false);
    return !value.low_ && !value.high_;
  };
  const auto same = [](const std::string &p_literal)
  {
    const auto size = static_cast<Wide>(p_literal.size());
    return Interval{size, size};
  };
  if (node.length_)
  {
    // The first zero among the characters ends the text.
    std::set<Wide> nonzero;
    for (const auto &[index, character] : node.text_)
    {
      if (!Matters(character))
      {
        continue;
      }
      if (zero(character))
      {
        p_range.high_ = std::min<Wide>(p_range.high_, index);
      }
      else if (Excludes(character, 0))
      {
        nonzero.insert(index);
        p_excluded.insert(index);
      }
    }
    while (nonzero.contains(p_range.low_))
    {
      ++p_range.low_;
    }
    for (const auto &[literal, result] : node.literals_)
    {
      if (!Matters(result))
      {
        continue;
      }
      if (zero(result))
      {
        p_range = Both(p_range, same(literal));
      }
      else if (literal.empty() && Excludes(result, 0))
      {
        p_excluded.insert(0);
      }
    }
    return;
  }
  for (const auto &[index, length] : node.text_)
  {
    const auto value = SpanAt(length, p_depth, false);
    if (value.low_ == index && value.high_ == index)
    {
      p_range = Both(p_range, {0, 0});
    }
    else if (value.low_ > index)
    {
      p_excluded.insert(0);
    }
  }
  for (const auto &[literal, length] : node.literals_)
  {
    const auto value = SpanAt(length, p_depth, false);
    const auto &others = numbers_->At(length).literals_;
    if (literal.empty() && !value.low_ && !value.high_)
    {
      p_range = Both(p_range, {0, 0});
    }
    else if (Excludes(length, same(literal).low_) ||
             std::ranges::any_of(others, [&](const auto &p_other)
                                 { return p_other.second != p_number && zero(p_other.second); }))
    {
      // One text cannot equal two different literals.
      p_excluded.insert(0);
    }
  }
}
bool Decisions::Excludes(int p_number, Wide p_value) const
{
  return !Contains(SpanAt(p_number, 0, false), p_value) || ExcludedValue(p_number, p_value);
}
// SpanAt already visited the source. Starting a new range walk here would double the
// work at every comparison in a chain of Boolean expressions.
bool Decisions::ExcludedValue(int p_number, Wide p_value) const
{
  for (int depth = 0; depth < kDepth; ++depth)
  {
    if (const auto it = excluded_.find(p_number);
        it != excluded_.end() && it->second.contains(p_value))
    {
      return true;
    }
    const auto &node = numbers_->At(p_number);
    if (node.operation_ != Operation::Add || node.other_ || !node.type_ ||
        !Inside(numbers_->At(node.source_).domain_, TypeRange(node.type_)))
    {
      return false;
    }
    // Only one number gives this sum, even when the addition wraps.
    p_value =
        node.type_ > 0 ? Wrap(p_value - node.constant_, node.type_) : p_value - node.constant_;
    p_number = node.source_;
  }
  return false;
}
std::optional<bool> Decisions::Truth(int p_number) const
{
  const auto range = Span(p_number);
  if (!Contains(range, 0) || Excludes(p_number, 0))
  {
    return true;
  }
  return !range.low_ && !range.high_ ? std::optional(false) : std::nullopt;
}
bool Decisions::Touches(int p_number) const
{
  return truths_.contains(p_number) || ranges_.contains(p_number) || excluded_.contains(p_number);
}
void Decisions::Decide(int p_number, bool p_truth)
{
  possible_[0] = possible_[1] = std::nullopt;
  if (const auto known = Truth(p_number); known && *known != p_truth)
  {
    contradictory_ = true;
    return;
  }
  const auto &node = numbers_->At(p_number);
  if (const auto root = node.root_; !numbers_->At(root).sources_.empty())
  {
    // The check says something about numbers that it cannot be evaluated for.
    Trust(root);
  }
  truths_[p_number] = p_truth;
  roots_.insert(node.root_);
  const Wide constant = node.constant_;
  switch (node.operation_)
  {
  case Operation::Truth:
  case Operation::Not:
    Decide(node.source_, p_truth == (node.operation_ == Operation::Truth));
    return;
  case Operation::Less:
    if (!node.other_)
    {
      Restrict(node.source_,
               p_truth ? Interval{.high_ = constant - 1} : Interval{.low_ = constant});
    }
    return;
  case Operation::Equal:
    if (!node.other_ && p_truth)
    {
      Restrict(node.source_, {constant, constant});
    }
    else if (!node.other_)
    {
      Exclude(node.source_, constant);
    }
    return;
  default:
    p_truth ? Exclude(p_number, 0) : Restrict(p_number, {0, 0});
  }
}
// Carries a range back to what the number was computed from, as long as every number
// outside the new range really gives a result outside the old one.
void Decisions::Restrict(int p_number, const Interval &p_range)
{
  auto wanted = p_range;
  for (int depth = 0; depth < kDepth; ++depth)
  {
    auto &known = ranges_[p_number];
    known = Both(known, wanted);
    const auto range = Span(p_number);
    if (range.low_ > range.high_)
    {
      contradictory_ = true;
      return;
    }
    const auto &node = numbers_->At(p_number);
    if (IsTruthOperation(node.operation_))
    {
      if (range.low_ == range.high_)
      {
        Decide(p_number, range.low_ != 0);
      }
      return;
    }
    if (!node.source_ || node.other_)
    {
      return;
    }
    if (node.operation_ == Operation::And && node.constant_ < 0 && !range.low_ && !range.high_ &&
        Inside(numbers_->At(node.source_).domain_, TypeRange(node.type_)))
    {
      // Clearing all bits selected by a negative mask also clears the sign bit.
      wanted = {0, ~node.constant_};
      p_number = node.source_;
      continue;
    }
    const auto source = Span(node.source_);
    const auto forward = Forward(node.operation_, source, node.constant_);
    const auto undone = Undo(node.operation_, range, node.constant_);
    if (!forward || !undone || (CanWrap(node) && WrapsInto(*forward, node.type_, range)))
    {
      return;
    }
    wanted = *undone;
    p_number = node.source_;
  }
}
void Decisions::Exclude(int p_number, Wide p_value)
{
  for (int depth = 0; depth < kDepth; ++depth)
  {
    excluded_[p_number].insert(p_value);
    const auto range = Span(p_number);
    if (range.low_ > range.high_)
    {
      contradictory_ = true;
      return;
    }
    const auto &node = numbers_->At(p_number);
    if (IsTruthOperation(node.operation_) && (!p_value || p_value == 1))
    {
      Decide(p_number, !p_value);
      return;
    }
    if (!node.source_ || node.other_ || !node.type_ || !Contains(TypeRange(node.type_), p_value) ||
        !Inside(numbers_->At(node.source_).domain_, TypeRange(node.type_)))
    {
      return;
    }
    // One operand gives this result, and no other does.
    if (node.operation_ == Operation::Add)
    {
      p_value -= node.constant_;
    }
    else if (node.operation_ == Operation::SubtractFrom)
    {
      p_value = node.constant_ - p_value;
    }
    else
    {
      return;
    }
    p_value = node.type_ > 0 ? Wrap(p_value, node.type_) : p_value;
    p_number = node.source_;
  }
}
// Lists what has to be computed from a root to check every decision on it, together with
// the given numbers. An operand always has a lower number than its result.
Decisions::Plan Decisions::Prepare(int p_root, const std::vector<int> &p_numbers) const
{
  std::set<int> needed;
  std::vector<int> pending = p_numbers;
  for (const auto &[number, truth] : truths_)
  {
    if (numbers_->At(number).root_ == p_root)
    {
      pending.push_back(number);
    }
  }
  while (!pending.empty())
  {
    const auto number = pending.back();
    pending.pop_back();
    if (number && number != p_root && needed.insert(number).second)
    {
      pending.push_back(numbers_->At(number).source_);
      pending.push_back(numbers_->At(number).other_);
    }
  }
  Plan plan;
  plan.numbers_.push_back(p_root);
  plan.numbers_.insert(plan.numbers_.end(), needed.begin(), needed.end());
  for (const auto number : plan.numbers_)
  {
    const auto &node = numbers_->At(number);
    const auto it = truths_.find(number);
    plan.steps_.push_back({&node, plan.Place(node.source_), plan.Place(node.other_),
                           it == truths_.end() ? std::nullopt : std::optional(it->second)});
  }
  plan.values_.resize(plan.steps_.size());
  return plan;
}
size_t Decisions::Plan::Place(int p_number) const
{
  return std::ranges::lower_bound(numbers_, p_number) - numbers_.begin();
}
std::optional<Wide> Calculate(Operation p_operation, Wide p_left, Wide p_right, int p_type)
{
  if (p_operation == Operation::Multiply && p_type == 64)
  {
    // Two unsigned operands can produce a product wider than signed Wide.
    return static_cast<std::uint64_t>(p_left) * static_cast<std::uint64_t>(p_right);
  }
  const auto result = Apply(p_operation, p_left, p_right);
  const bool wraps = CanWrap(p_operation, p_type) && IsExact(p_type);
  if (!result || (!wraps && !Contains(TypeRange(p_type), *result)))
  {
    return std::nullopt;
  }
  return Wrap(*result, p_type);
}
bool Decisions::Plan::Run(Wide p_value)
{
  values_[0] = p_value;
  for (size_t i = 0; i < steps_.size(); ++i)
  {
    const auto &[node, source, other, truth] = steps_[i];
    auto &value = values_[i];
    if (i)
    {
      const auto left = values_[source];
      const auto right = node->other_ ? values_[other] : std::optional<Wide>(node->constant_);
      value =
          left && right ? Calculate(node->operation_, *left, *right, node->type_) : std::nullopt;
    }
    if (truth && (!value || (*value != 0) != *truth))
    {
      return false;
    }
  }
  return true;
}
std::vector<Decisions::Solution> Decisions::Solve(int p_number, const std::vector<Wide> &p_goals,
                                                  bool p_all) const
{
  const auto root = numbers_->At(p_number).root_;
  auto plan = Prepare(root, {p_number});
  // Work back from each value that a check looks at to the roots that give it.
  auto domain = Both(numbers_->At(root).domain_, Span(root));
  if (numbers_->At(root).length_ && domain.low_ <= INT32_MAX)
  {
    // Only code that asks for a text of more than two gigabytes has to expect one.
    domain.high_ = std::min<Wide>(domain.high_, INT32_MAX);
  }
  std::set<Wide> found;
  std::vector<Wide> seeds{0, 1, -1, domain.low_, domain.high_};
  const auto trace = [&](int p_from, std::set<Wide> p_values)
  {
    while (p_from != root)
    {
      const auto &node = numbers_->At(p_from);
      std::set<Wide> sources;
      for (const auto value : p_values)
      {
        Sources(node, value, seeds, sources);
        if (sources.size() > kCandidates)
        {
          break;
        }
      }
      p_values = std::move(sources);
      p_from = node.source_;
    }
    found.insert(p_values.begin(), p_values.end());
  };
  for (const auto number : plan.numbers_)
  {
    const auto &node = numbers_->At(number);
    const bool compares = node.operation_ == Operation::Less || node.operation_ == Operation::Equal;
    if (compares && !node.other_ && number != root && found.size() < kThresholds)
    {
      const Wide bound = node.constant_;
      seeds.insert(seeds.end(), {bound - 1, bound, bound + 1});
      trace(node.source_, {bound - 1, bound, bound + 1});
    }
    else if (truths_.contains(number) && found.size() < kThresholds)
    {
      trace(number, {0, 1, -1});
    }
  }
  trace(p_number, {p_goals.begin(), p_goals.end()});
  // Checks on a remainder or on some bits hold again a few steps from any value.
  for (int step = 0; step < kEdgeValues; ++step)
  {
    found.insert({Wide{step}, -Wide{step}, domain.low_ + step, domain.high_ - step});
  }
  for (int bits = 7; bits <= 64; ++bits)
  {
    const auto power = Power(bits);
    found.insert({power - 1, power, power + 1, -power, 1 - power});
  }
  const auto result = plan.Place(p_number);
  std::vector<Solution> solutions;
  for (const auto candidate : found)
  {
    if (Contains(domain, candidate) && plan.Run(candidate) && plan.values_[result])
    {
      solutions.emplace_back(candidate, *plan.values_[result]);
      if (!p_all)
      {
        break;
      }
    }
  }
  return solutions;
}
bool Decisions::Matters(int p_number) const
{
  const auto &node = numbers_->At(p_number);
  return roots_.contains(node.root_) || node.source_ || !Contains(node.domain_, 0);
}
bool Decisions::Permits(int p_number, bool p_zero) const
{
  return std::ranges::any_of(Solve(p_number, {0, 1}), [&](const Solution &p_solution)
                             { return (p_solution.second == 0) == p_zero; });
}
// The same, without values that disagree with what is known about the same text.
std::vector<Decisions::Solution>
Decisions::SolveText(int p_number, const std::vector<Wide> &p_goals, bool p_all) const
{
  const auto root = numbers_->At(p_number).root_;
  const auto &node = numbers_->At(root);
  auto goals = p_goals;
  for (const auto &[index, part] : node.text_)
  {
    goals.push_back(index);
  }
  for (const auto &[literal, part] : node.literals_)
  {
    goals.push_back(static_cast<Wide>(literal.size()));
  }
  // A value that disagrees with the text must not hide the others.
  auto solutions = Solve(p_number, node.length_ ? goals : p_goals,
                         p_all || !node.text_.empty() || !node.literals_.empty());
  if (node.length_)
  {
    for (const auto &[index, character] : node.text_)
    {
      if (!Matters(character))
      {
        continue;
      }
      const bool zero = Permits(character, true), nonzero = Permits(character, false);
      std::erase_if(solutions,
                    [&](const Solution &p_solution)
                    {
                      return (p_solution.first == index && !zero) ||
                             (p_solution.first > index && !nonzero);
                    });
    }
    int equal = 0;
    for (const auto &[literal, result] : node.literals_)
    {
      if (!Matters(result))
      {
        continue;
      }
      const auto size = static_cast<Wide>(literal.size());
      const bool same = Permits(result, true), differs = Permits(result, false);
      equal += !differs;
      std::erase_if(solutions,
                    [&](const Solution &p_solution)
                    {
                      return (p_solution.first != size && !differs) ||
                             (!size && !p_solution.first && !same);
                    });
      // Whether a known character can be the one in the literal, or another one. Zero
      // would end the text before the literal does.
      const auto allows = [&](const auto &p_item, bool p_same)
      {
        const auto &[index, character] = p_item;
        const auto letter = index < size ? static_cast<Wide>(literal[index]) : Wide{0};
        return std::ranges::any_of(Solve(character, {letter - 1, letter, letter + 1}),
                                   [&](const Solution &p_solution)
                                   {
                                     const auto value = Wrap(p_solution.second, -8);
                                     return p_same ? value == letter : value && value != letter;
                                   });
      };
      std::set<std::int64_t> settled;
      for (const auto &item : node.text_)
      {
        if (item.first > size || !Matters(item.second))
        {
          continue;
        }
        if (!differs && !allows(item, true))
        {
          return {};
        }
        if (item.first < size && !same && !allows(item, false))
        {
          settled.insert(item.first);
        }
      }
      if (!same && static_cast<Wide>(settled.size()) == size)
      {
        // Every character is the one in the literal, so another length makes the difference.
        std::erase_if(solutions,
                      [&](const Solution &p_solution) { return p_solution.first == size; });
      }
    }
    if (equal > 1)
    {
      return {};
    }
    return solutions;
  }
  for (const auto &[index, length] : node.text_)
  {
    const auto values = Solve(length, {index - 1, index, index + 1});
    const bool ends =
        std::ranges::any_of(values, [&](const auto &p_v) { return p_v.first <= index; });
    const bool goes =
        std::ranges::any_of(values, [&](const auto &p_v) { return p_v.first != index; });
    std::erase_if(solutions,
                  [&](const Solution &p_solution) { return p_solution.first ? !goes : !ends; });
  }
  for (const auto &[literal, length] : node.literals_)
  {
    const auto size = static_cast<Wide>(literal.size());
    const auto values = Solve(length, {size, 1});
    const bool same =
        std::ranges::any_of(values, [&](const auto &p_v) { return p_v.first == size; });
    const bool differs =
        std::ranges::any_of(values, [&](const auto &p_v) { return size || p_v.first; });
    std::erase_if(solutions,
                  [&](const Solution &p_solution) { return p_solution.first ? !differs : !same; });
  }
  return solutions;
}
// Looks for one value of every root in a group whose members are computed from each
// other. The roots are in order, so the operands of each one come before it.
bool Decisions::SolveGroup(const std::vector<int> &p_roots) const
{
  if (p_roots.size() > kGroupLimit)
  {
    return false;
  }
  struct Member
  {
    Plan plan_;
    std::vector<Wide> candidates_{};
    // For a computed member, where its operands are.
    std::pair<size_t, size_t> left_{}, right_{};
    const Numbers::Node *node_{};
  };
  std::vector<int> operands;
  for (const auto root : p_roots)
  {
    const auto &node = numbers_->At(root);
    operands.insert(operands.end(), {node.source_, node.other_});
  }
  std::vector<Member> members;
  const auto find = [&](int p_number)
  {
    const auto root = numbers_->At(p_number).root_;
    const auto member =
        static_cast<size_t>(std::ranges::lower_bound(p_roots, root) - p_roots.begin());
    return std::pair{member, members[member].plan_.Place(p_number)};
  };
  for (const auto root : p_roots)
  {
    std::vector<int> wanted;
    std::ranges::copy_if(operands, std::back_inserter(wanted), [&](int p_number)
                         { return p_number && numbers_->At(p_number).root_ == root; });
    Member member{.plan_ = Prepare(root, wanted), .node_ = &numbers_->At(root)};
    if (member.node_->other_)
    {
      member.left_ = find(member.node_->source_);
      member.right_ = find(member.node_->other_);
    }
    else
    {
      const auto solutions = SolveText(root, {});
      const auto count = solutions.size();
      for (size_t i = 0; i < count; ++i)
      {
        // Values near zero, near both ends and some in between.
        const auto value = solutions[i].first;
        if (i < 6 || i + 6 >= count || i % (count / 8 + 1) == 0 || (value >= -4 && value <= 8))
        {
          member.candidates_.push_back(value);
        }
      }
    }
    members.push_back(std::move(member));
  }
  int budget = kAttempts;
  const auto search = [&](const auto &p_self, size_t p_index) -> bool
  {
    if (p_index == members.size())
    {
      return true;
    }
    auto &member = members[p_index];
    if (member.node_->other_)
    {
      const auto left = members[member.left_.first].plan_.values_[member.left_.second];
      const auto right = members[member.right_.first].plan_.values_[member.right_.second];
      const auto value =
          left && right ? Calculate(member.node_->operation_, *left, *right, member.node_->type_)
                        : std::nullopt;
      return --budget > 0 && value && member.plan_.Run(*value) && p_self(p_self, p_index + 1);
    }
    return std::ranges::any_of(
        member.candidates_, [&](Wide p_value)
        { return --budget > 0 && member.plan_.Run(p_value) && p_self(p_self, p_index + 1); });
  };
  return search(search, 0);
}
bool Decisions::Possible(bool p_strict) const
{
  auto &known = possible_[p_strict];
  if (!known)
  {
    known = Search(p_strict);
  }
  return *known;
}
bool Decisions::Search(bool p_strict) const
{
  if (contradictory_)
  {
    return false;
  }
  auto roots = roots_;
  const auto lengths =
      std::ranges::count_if(roots, [&](int p_root) { return numbers_->At(p_root).length_; });
  // Two texts can be the same one, and an unknown function can return its argument.
  const auto decided = [&](int p_number) { return roots.contains(numbers_->At(p_number).root_); };
  if (p_strict && (lengths > 1 || std::ranges::any_of(roots,
                                                      [&](int p_root)
                                                      {
                                                        const auto &node = numbers_->At(p_root);
                                                        return !node.other_ &&
                                                               std::ranges::any_of(node.sources_,
                                                                                   decided);
                                                      })))
  {
    return false;
  }
  // Parts of one text have to agree through its length, even when nothing asked for it.
  for (const auto root : std::vector<int>(roots.begin(), roots.end()))
  {
    const auto &node = numbers_->At(root);
    for (const auto &[index, length] : node.text_)
    {
      roots.insert(node.length_ ? root : length);
    }
    for (const auto &[literal, length] : node.literals_)
    {
      roots.insert(node.length_ ? root : length);
    }
  }
  // Join the roots that a number was computed from.
  std::map<int, int> parents;
  const auto leader = [&](int p_root)
  {
    parents.try_emplace(p_root, p_root);
    while (parents[p_root] != p_root)
    {
      p_root = parents[p_root];
    }
    return p_root;
  };
  std::vector<int> pending(roots.begin(), roots.end());
  std::set<int> visited;
  while (!pending.empty())
  {
    const auto root = pending.back();
    pending.pop_back();
    if (!visited.insert(root).second)
    {
      continue;
    }
    const auto &node = numbers_->At(root);
    if (node.unsupported_)
    {
      return false;
    }
    const auto first = leader(root);
    for (const auto operand : {node.source_, node.other_})
    {
      if (node.other_)
      {
        const auto source = numbers_->At(operand).root_;
        parents[leader(source)] = leader(first);
        pending.push_back(source);
      }
    }
  }
  std::map<int, std::vector<int>> groups;
  std::vector<int> members;
  std::ranges::transform(parents, std::back_inserter(members),
                         [](const auto &p_item) { return p_item.first; });
  for (const auto root : members)
  {
    groups[leader(root)].push_back(root);
  }
  return std::ranges::all_of(groups,
                             [&](const auto &p_group)
                             {
                               const auto &group = p_group.second;
                               return group.size() > 1
                                          ? SolveGroup(group)
                                          : !SolveText(group.front(), {}, false).empty();
                             });
}
bool Decisions::Reaches(int p_number, Wide p_first, Wide p_end) const
{
  return !contradictory_ &&
         std::ranges::any_of(SolveText(p_number, {p_first - 1, p_first, p_end, p_end + 1}),
                             [&](const Solution &p_solution)
                             { return p_solution.second < p_first || p_solution.second >= p_end; });
}
void Decisions::Trust(int p_number)
{
  if (inputs_.empty())
  {
    return;
  }
  std::vector<int> pending{p_number};
  std::set<int> visited;
  while (!pending.empty())
  {
    const auto number = pending.back();
    pending.pop_back();
    if (!number || !visited.insert(number).second)
    {
      continue;
    }
    if (inputs_.erase(number))
    {
      trusted_.insert(number);
    }
    const auto &node = numbers_->At(number);
    pending.push_back(node.source_);
    pending.push_back(node.other_);
    pending.insert(pending.end(), node.sources_.begin(), node.sources_.end());
  }
}
bool Decisions::Tainted(int p_number) const
{
  return inputs_.contains(numbers_->At(p_number).root_);
}
// A caller may promise a valid raw index. When the function picks an index
// from a comparison, check the choices made here against the local array.
bool Decisions::FromComparison(int p_number) const
{
  const auto root = numbers_->At(p_number).root_;
  if (!numbers_->At(root).parameter_ || trusted_.contains(root))
  {
    return false;
  }
  while (p_number != root)
  {
    const auto &node = numbers_->At(p_number);
    if (node.operation_ == Operation::Equal || node.operation_ == Operation::Less)
    {
      return true;
    }
    p_number = node.source_;
  }
  return false;
}
bool Decisions::Unproven(int p_number) const
{
  const auto origin = numbers_->At(p_number).root_;
  if (inputs_.contains(origin))
  {
    // Solve tries the first and last 70 values. For a larger domain its failure to
    // find an offending input is not evidence of safety.
    const auto domain = Span(origin);
    return domain.high_ - domain.low_ >= 2 * kEdgeValues;
  }
  std::vector<int> pending{p_number};
  std::set<int> visited;
  while (!pending.empty())
  {
    const auto root = numbers_->At(pending.back()).root_;
    pending.pop_back();
    if (!root || !visited.insert(root).second)
    {
      continue;
    }
    const auto &node = numbers_->At(root);
    if (node.unsupported_ || trusted_.contains(root) || inputs_.contains(root))
    {
      return true;
    }
    pending.insert(pending.end(), node.sources_.begin(), node.sources_.end());
  }
  return false;
}
} // namespace cppcatch
