// Checks the number reasoning against definitions that do not share its code: every
// value of a small type, native arithmetic on large types, and every short text.
#include "numbers.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <print>
#include <random>
#include <string>
#include <vector>

using cppcatch::Decisions;
using cppcatch::Numbers;
using cppcatch::Operation;
using cppcatch::Wide;

namespace
{
constexpr int kCompared = 16;
struct Named
{
  Operation operation_{};
  const char *name_{};
};
constexpr Named kOperations[] = {
    {Operation::Add, "+"},         {Operation::Subtract, "-"},  {Operation::Multiply, "*"},
    {Operation::Divide, "/"},      {Operation::Remainder, "%"}, {Operation::And, "&"},
    {Operation::Or, "|"},          {Operation::Xor, "^"},       {Operation::ShiftRight, ">>"},
    {Operation::ShiftLeft, "<<"},  {Operation::Least, "min"},   {Operation::Greatest, "max"},
    {Operation::Less, "<"},        {Operation::Equal, "=="},    {Operation::SubtractFrom, "-+"},
    {Operation::Magnitude, "abs"}, {Operation::Truth, "bool"},  {Operation::Not, "!"}};
class Random
{
public:
  explicit Random(unsigned p_seed) : engine_(p_seed)
  {
  }
  int Pick(int p_low, int p_high)
  {
    return std::uniform_int_distribution(p_low, p_high)(engine_);
  }
  std::uint64_t Bits()
  {
    return std::uniform_int_distribution<std::uint64_t>()(engine_);
  }

private:
  std::mt19937 engine_;
};
using Value = std::optional<long>;
long Low(int p_type)
{
  return p_type > 0 ? 0 : -(1L << (-p_type - 1));
}
long High(int p_type)
{
  return p_type > 0 ? (1L << p_type) - 1 : (1L << (-p_type - 1)) - 1;
}
// A conversion repeats the values of the type in both directions.
long Convert(Wide p_value, int p_type)
{
  const Wide size = High(p_type) - Low(p_type) + 1;
  const Wide away = p_value - Low(p_type);
  return Low(p_type) + static_cast<long>((away % size + size) % size);
}
Value Calculate(Operation p_operation, long p_a, long p_b, int p_type)
{
  long result = 0;
  switch (p_operation)
  {
  case Operation::Add:
    result = p_a + p_b;
    break;
  case Operation::Subtract:
    result = p_a - p_b;
    break;
  case Operation::SubtractFrom:
    result = p_b - p_a;
    break;
  case Operation::Multiply:
    result = p_a * p_b;
    break;
  case Operation::Divide:
  case Operation::Remainder:
    if (!p_b)
    {
      return std::nullopt;
    }
    result = p_operation == Operation::Divide ? p_a / p_b : p_a % p_b;
    break;
  case Operation::And:
    result = p_a & p_b;
    break;
  case Operation::Or:
    result = p_a | p_b;
    break;
  case Operation::Xor:
    result = p_a ^ p_b;
    break;
  case Operation::ShiftLeft:
  case Operation::ShiftRight:
    if (p_b < 0 || p_b > 63)
    {
      return std::nullopt;
    }
    if (p_operation == Operation::ShiftLeft)
    {
      // A left shift repeats the values of its type, also for a signed one.
      return Convert(p_a * (Wide{1} << p_b), p_type);
    }
    result = p_a >> p_b;
    break;
  case Operation::Least:
    result = std::min(p_a, p_b);
    break;
  case Operation::Greatest:
    result = std::max(p_a, p_b);
    break;
  case Operation::Less:
    return p_a < p_b;
  case Operation::Equal:
    return p_a == p_b;
  case Operation::Magnitude:
    result = std::labs(p_a);
    break;
  case Operation::Truth:
    return p_a != 0;
  case Operation::Not:
    return p_a == 0;
  default:
    return std::nullopt;
  }
  if (p_type < 0 && (result < Low(p_type) || result > High(p_type)))
  {
    return std::nullopt;
  }
  return Convert(result, p_type);
}
bool Unary(Operation p_operation)
{
  return p_operation == Operation::Magnitude || p_operation == Operation::Truth ||
         p_operation == Operation::Not;
}
bool Boolean(Operation p_operation)
{
  return p_operation == Operation::Truth || p_operation == Operation::Not ||
         p_operation == Operation::Less || p_operation == Operation::Equal;
}
struct Term
{
  int number_{};
  int type_{};
  // One value for each value of the original number.
  std::vector<Value> values_;
  std::string text_;
};
// Builds random computations and decisions, and compares with every possible value.
class Trial
{
public:
  Trial(unsigned p_seed, bool p_small) : random_(p_seed), small_(p_small)
  {
  }
  bool Run()
  {
    const int bits = small_ ? random_.Pick(3, 6) : random_.Pick(9, 11);
    const int type = random_.Pick(0, 1) ? bits : -bits;
    root_ = numbers_.Fresh();
    numbers_.SetType(root_, type);
    std::vector<Value> values;
    for (long value = Low(type); value <= High(type); ++value)
    {
      values.emplace_back(value);
    }
    left_.assign(values.size(), true);
    terms_.push_back({root_, type, std::move(values), std::format("root of type {}", type)});
    for (int step = 0; step < 12; ++step)
    {
      random_.Pick(0, 2) ? Extend() : Check();
      if (!Agrees())
      {
        return false;
      }
    }
    return true;
  }
  // Values that exist but were not found. A small type leaves no excuse for one.
  int missed_{};
  int found_{};

private:
  const Term &Any()
  {
    return terms_[random_.Pick(0, static_cast<int>(terms_.size()) - 1)];
  }
  void Add(int p_number, int p_type, std::string p_text, const auto &p_value)
  {
    Term term{p_number, p_type, {}, std::move(p_text)};
    for (size_t i = 0; i < left_.size(); ++i)
    {
      term.values_.push_back(p_value(i));
    }
    terms_.push_back(std::move(term));
  }
  void Extend()
  {
    const auto from = Any();
    const auto type = from.type_;
    if (!random_.Pick(0, 3))
    {
      const int bits = random_.Pick(2, small_ ? 7 : 12), to = random_.Pick(0, 1) ? bits : -bits;
      Add(numbers_.Compute(Operation::Cast, from.number_, 0, to), to,
          std::format("cast #{} to {}", from.number_, to), [&](size_t p_i)
          { return from.values_[p_i] ? Value(Convert(*from.values_[p_i], to)) : std::nullopt; });
      return;
    }
    const auto [operation, name] = kOperations[random_.Pick(0, std::size(kOperations) - 1)];
    const int to = Boolean(operation) ? 1 : type;
    const auto other = Any();
    const bool pair = !Unary(operation) && operation != Operation::SubtractFrom &&
                      other.type_ == type && !random_.Pick(0, 3);
    const long constant = Convert(small_ ? random_.Pick(-9, 9) : random_.Pick(-300, 300), type);
    Add(pair ? numbers_.Combine(operation, from.number_, other.number_, to)
             : numbers_.Compute(operation, from.number_, constant, to),
        to,
        std::format("#{} {} {}{}", from.number_, name, pair ? "#" : "",
                    pair ? other.number_ : constant),
        [&](size_t p_i) -> Value
        {
          const auto a = from.values_[p_i];
          const auto b = pair ? other.values_[p_i] : Value(constant);
          return a && b ? Calculate(operation, *a, *b, to) : std::nullopt;
        });
  }
  void Check()
  {
    const auto from = Any();
    const long constant = small_ ? random_.Pick(-9, 9) : random_.Pick(-300, 300);
    const int kind = random_.Pick(0, 2);
    if (kind)
    {
      const auto operation = kind == 1 ? Operation::Less : Operation::Equal;
      Add(numbers_.Compute(operation, from.number_, constant, 1), 1,
          std::format("#{} {} {}", from.number_, kind == 1 ? "<" : "==", constant),
          [&](size_t p_i)
          {
            const auto a = from.values_[p_i];
            return a ? Calculate(operation, *a, constant, 1) : std::nullopt;
          });
    }
    const auto &term = kind ? terms_.back() : from;
    // Only an open question becomes a decision.
    const auto known = decisions_.Truth(term.number_);
    const bool truth = known.value_or(random_.Pick(0, 1) == 1);
    decisions_.Decide(term.number_, truth);
    trace_ += std::format("#{} is {}{}\n", term.number_, truth, known ? " already" : "");
    for (size_t i = 0; i < left_.size(); ++i)
    {
      left_[i] = left_[i] && term.values_[i] && (*term.values_[i] != 0) == truth;
    }
    ++checks_;
  }
  bool Agrees()
  {
    const bool possible = std::ranges::contains(left_, true);
    for (const auto &term : terms_)
    {
      const auto range = decisions_.Span(term.number_);
      const auto truth = decisions_.Truth(term.number_);
      const long first = random_.Pick(-9, 9), end = first + random_.Pick(0, 9);
      bool outside = false;
      for (size_t i = 0; i < left_.size(); ++i)
      {
        const auto value = term.values_[i];
        if (!left_[i] || !value)
        {
          continue;
        }
        outside |= *value < first || *value >= end;
        if (*value < range.low_ || *value > range.high_ || (truth && *truth != (*value != 0)) ||
            decisions_.Excludes(term.number_, *value))
        {
          return Fail(std::format("the range of #{} leaves out {}", term.number_, *value));
        }
      }
      if (!Compare(decisions_.Reaches(term.number_, first, end), outside,
                   std::format("#{} outside {} to {}", term.number_, first, end)))
      {
        return false;
      }
    }
    if (possible && decisions_.Contradictory())
    {
      return Fail("a possible path is contradictory");
    }
    return !checks_ || Compare(decisions_.Possible(true), possible, "path");
  }
  bool Compare(bool p_found, bool p_exists, const std::string &p_what)
  {
    found_ += p_found;
    missed_ += p_exists && !p_found;
    return p_found == p_exists || (!small_ && p_exists)
               ? true
               : Fail(std::format("{}: found {}, exists {}", p_what, p_found, p_exists));
  }
  bool Fail(const std::string &p_problem) const
  {
    for (const auto &term : terms_)
    {
      std::println("#{}: {}", term.number_, term.text_);
    }
    std::print("{}", trace_);
    std::println("{}", p_problem);
    return false;
  }
  Random random_;
  bool small_{};
  Numbers numbers_;
  Decisions decisions_{numbers_};
  int root_{};
  std::vector<Term> terms_;
  std::vector<bool> left_;
  std::string trace_;
  int checks_{};
};
// Takes only decisions that hold for one hidden value, computed by the machine. That
// value must stay possible.
template <typename TNumber> bool Native(unsigned p_seed, int &p_missed)
{
  Random random(p_seed);
  constexpr int kBits = sizeof(TNumber) * 8;
  constexpr int kType = std::is_signed_v<TNumber> ? -kBits : kBits;
  using Unsigned = std::make_unsigned_t<TNumber>;
  const auto any = [&]
  {
    // Small numbers, numbers near the limits and arbitrary ones.
    const auto near = static_cast<Unsigned>(random.Pick(-20, 20));
    const auto top = Unsigned{1} << (kBits - 1);
    return static_cast<TNumber>(random.Pick(0, 2)
                                    ? static_cast<Unsigned>(random.Pick(0, 1) * top + near)
                                    : static_cast<Unsigned>(random.Bits()));
  };
  Numbers numbers;
  Decisions decisions(numbers);
  std::vector<std::pair<int, TNumber>> terms{{numbers.Fresh(), any()}};
  numbers.SetType(terms.front().first, kType);
  for (int step = 0; step < 14; ++step)
  {
    const auto [number, value] = terms[random.Pick(0, static_cast<int>(terms.size()) - 1)];
    const auto wide = any();
    const auto constant = static_cast<std::int64_t>(wide);
    if (Wide{constant} != Wide{wide})
    {
      continue;
    }
    TNumber result{};
    std::optional<Operation> operation;
    const int kind = random.Pick(0, 9);
    if (kind < 3)
    {
      const bool overflow = kind == 0   ? __builtin_add_overflow(value, wide, &result)
                            : kind == 1 ? __builtin_mul_overflow(value, wide, &result)
                                        : __builtin_sub_overflow(wide, value, &result);
      if (!overflow || std::is_unsigned_v<TNumber>)
      {
        operation = kind == 0   ? Operation::Add
                    : kind == 1 ? Operation::Multiply
                                : Operation::SubtractFrom;
      }
    }
    else if (kind == 3)
    {
      result = value & wide;
      operation = Operation::And;
    }
    else if (kind == 4 && wide && (std::is_unsigned_v<TNumber> || constant != -1))
    {
      result = value % wide;
      operation = Operation::Remainder;
    }
    if (operation)
    {
      terms.emplace_back(numbers.Compute(*operation, number, constant, kType), result);
      continue;
    }
    // The same number in a type of the same size and the other sign.
    const auto other = static_cast<std::make_signed_t<TNumber>>(value);
    const bool cast = kind == 5;
    const auto checked = cast ? numbers.Compute(Operation::Cast, number, 0,
                                                std::is_signed_v<TNumber> ? kBits : -kBits)
                              : number;
    const Wide actual = !cast                       ? Wide{value}
                        : std::is_signed_v<TNumber> ? Wide{static_cast<Unsigned>(value)}
                                                    : Wide{other};
    const auto question =
        numbers.Compute(kind % 2 ? Operation::Less : Operation::Equal, checked, constant, 1);
    const bool truth = kind % 2 ? actual < constant : actual == constant;
    if (const auto known = decisions.Truth(question); known && *known != truth)
    {
      std::println("a check on a {}-bit number has the wrong answer", kBits);
      return false;
    }
    decisions.Decide(question, truth);
    for (const auto &[each, expected] : terms)
    {
      const auto range = decisions.Span(each);
      if (range.low_ > expected || range.high_ < expected || decisions.Excludes(each, expected) ||
          decisions.Contradictory())
      {
        std::println("a {}-bit number loses its value {}", kBits, expected);
        return false;
      }
    }
    p_missed += !decisions.Possible(true);
  }
  return true;
}
// The same for 128 bits. Only checks are followed there, not arithmetic.
template <typename TNumber> bool Huge(unsigned p_seed)
{
  Random random(p_seed);
  constexpr int kType = TNumber(-1) < TNumber(0) ? -128 : 128;
  const auto constant = [&]
  {
    const auto bits = static_cast<std::int64_t>(random.Bits());
    return random.Pick(0, 1) ? bits : random.Pick(-20, 20);
  };
  const auto clip = [](TNumber p_value)
  {
    constexpr auto kTop = static_cast<TNumber>(cppcatch::kUnlimited);
    return static_cast<Wide>(kType < 0 && p_value < -kTop ? -kTop : std::min(p_value, kTop));
  };
  Numbers numbers;
  Decisions decisions(numbers);
  const auto start = constant();
  std::vector<std::pair<int, TNumber>> terms;
  const auto origin = numbers.Fresh();
  numbers.SetType(origin, -64);
  terms.emplace_back(numbers.Compute(Operation::Cast, origin, 0, kType),
                     static_cast<TNumber>(start));
  for (int step = 0; step < 14; ++step)
  {
    const auto [number, value] = terms[random.Pick(0, static_cast<int>(terms.size()) - 1)];
    const auto other = constant();
    const int kind = random.Pick(0, 5);
    TNumber result{};
    if (kind < 3 && (kType < 0 || other >= 0))
    {
      const auto operand = static_cast<TNumber>(other);
      const bool overflow = kind == 0   ? __builtin_add_overflow(value, operand, &result)
                            : kind == 1 ? __builtin_mul_overflow(value, operand, &result)
                                        : __builtin_sub_overflow(operand, value, &result);
      if (!overflow || kType > 0)
      {
        terms.emplace_back(numbers.Compute(kind == 0   ? Operation::Add
                                           : kind == 1 ? Operation::Multiply
                                                       : Operation::SubtractFrom,
                                           number, other, kType),
                           result);
      }
      continue;
    }
    if (kType > 0 && other < 0)
    {
      continue;
    }
    const bool less = kind % 2;
    const auto question =
        numbers.Compute(less ? Operation::Less : Operation::Equal, number, other, 1);
    const bool truth =
        less ? value < static_cast<TNumber>(other) : value == static_cast<TNumber>(other);
    if (const auto known = decisions.Truth(question); known && *known != truth)
    {
      std::println("a check on a 128-bit number has the wrong answer");
      return false;
    }
    decisions.Decide(question, truth);
    // Only the absence of undefined behavior matters here. A miss is allowed.
    static_cast<void>(decisions.Possible(true));
    for (const auto &[each, expected] : terms)
    {
      const auto range = decisions.Span(each);
      if (range.low_ > clip(expected) || range.high_ < clip(expected) || decisions.Contradictory())
      {
        std::println("a 128-bit number loses its value");
        return false;
      }
    }
  }
  return true;
}
// Asks about the characters and the length of a text, and compares with every text of
// up to four characters.
bool Texts(unsigned p_seed)
{
  Random random(p_seed);
  constexpr int kSize = 4, kLetters = 3;
  static const std::string kLiterals[] = {"", "\1", "\2\1"};
  std::vector<std::array<int, kSize>> left;
  for (int code = 0; code < 81; ++code)
  {
    left.push_back({code % 3, code / 3 % 3, code / 9 % 3, code / 27});
  }
  const auto measure = [](const auto &p_text)
  { return static_cast<int>(std::ranges::find(p_text, 0) - p_text.begin()); };
  Numbers numbers;
  Decisions decisions(numbers);
  const auto length = numbers.Length({0, kSize});
  std::vector<int> characters;
  for (int i = 0; i < kSize; ++i)
  {
    characters.push_back(numbers.Fresh({0, kLetters - 1}));
    numbers.Describe(length, i, characters.back());
  }
  for (int step = 0; step < 6; ++step)
  {
    // A character, the length, or whether the text equals a literal.
    const int item = random.Pick(0, kSize + 3);
    const auto literal = kLiterals[std::max(0, item - kSize - 1)];
    const auto number = item < kSize    ? characters[item]
                        : item == kSize ? length
                                        : numbers.Match(length, literal);
    const bool less = item <= kSize && random.Pick(0, 1);
    const int constant = item > kSize ? 0 : random.Pick(0, item < kSize ? 2 : 4);
    const auto question =
        numbers.Compute(less ? Operation::Less : Operation::Equal, number, constant, 1);
    const auto known = decisions.Truth(question);
    const bool truth = known.value_or(random.Pick(0, 1) == 1);
    decisions.Decide(question, truth);
    const auto get = [&](const auto &p_text)
    {
      if (item > kSize)
      {
        const auto size = static_cast<int>(literal.size());
        return static_cast<int>(measure(p_text) != size ||
                                !std::equal(literal.begin(), literal.end(), p_text.begin()));
      }
      return item < kSize ? p_text[item] : measure(p_text);
    };
    std::erase_if(left, [&](const auto &p_text)
                  { return (less ? get(p_text) < constant : get(p_text) == constant) != truth; });
    if (decisions.Possible(true) != !left.empty() || (decisions.Contradictory() && !left.empty()))
    {
      std::println("{} texts are left, but the path is {}", left.size(),
                   left.empty() ? "possible" : "impossible");
      return false;
    }
    const auto range = decisions.Span(length);
    if (std::ranges::any_of(
            left, [&](const auto &p_text)
            { return measure(p_text) < range.low_ || measure(p_text) > range.high_; }))
    {
      std::println("the range of a length leaves out a possible one");
      return false;
    }
  }
  return true;
}
// Relates up to three unknown numbers, and compares with every combination.
bool Groups(unsigned p_seed, int &p_missed)
{
  Random random(p_seed);
  const int type = random.Pick(0, 1) ? 3 : -3;
  std::vector<std::array<long, 3>> left;
  for (long code = 0; code < 512; ++code)
  {
    left.push_back({Low(type) + code % 8, Low(type) + code / 8 % 8, Low(type) + code / 64});
  }
  std::vector<Term> terms;
  Numbers numbers;
  Decisions decisions(numbers);
  for (size_t i = 0; i < 3; ++i)
  {
    Term term{numbers.Fresh(), type, {}, {}};
    numbers.SetType(term.number_, type);
    std::ranges::transform(left, std::back_inserter(term.values_),
                           [&](const auto &p_item) { return Value(p_item[i]); });
    terms.push_back(std::move(term));
  }
  std::vector<bool> possible(left.size(), true);
  for (int step = 0; step < 7; ++step)
  {
    const auto a = terms[random.Pick(0, static_cast<int>(terms.size()) - 1)];
    const auto b = terms[random.Pick(0, static_cast<int>(terms.size()) - 1)];
    const auto constant = random.Pick(-3, 4);
    const bool pair = random.Pick(0, 2), asks = random.Pick(0, 1);
    const auto operation = !asks               ? Operation::Add
                           : random.Pick(0, 1) ? Operation::Less
                                               : Operation::Equal;
    const int to = asks ? 1 : type;
    if ((pair && a.type_ != b.type_) || (!asks && a.type_ != type))
    {
      continue;
    }
    Term term{pair ? numbers.Combine(operation, a.number_, b.number_, to)
                   : numbers.Compute(operation, a.number_, constant, to),
              to,
              {},
              {}};
    for (size_t i = 0; i < left.size(); ++i)
    {
      const auto right = pair ? b.values_[i] : Value(constant);
      term.values_.push_back(a.values_[i] && right ? Calculate(operation, *a.values_[i], *right, to)
                                                   : std::nullopt);
    }
    if (asks)
    {
      const bool truth = decisions.Truth(term.number_).value_or(random.Pick(0, 1) == 1);
      decisions.Decide(term.number_, truth);
      for (size_t i = 0; i < left.size(); ++i)
      {
        possible[i] = possible[i] && term.values_[i] && (*term.values_[i] != 0) == truth;
      }
      const bool exists = std::ranges::contains(possible, true), found = decisions.Possible(true);
      if ((found || decisions.Contradictory()) && found != exists)
      {
        std::println("a group of numbers is {}", exists ? "possible" : "impossible");
        return false;
      }
      p_missed += exists && !found;
    }
    terms.push_back(std::move(term));
  }
  return true;
}
} // namespace
// A first trial as the second argument lets several processes share the work.
int main(int argc, char **argv)
{
  const unsigned trials = argc > 1 ? std::atoi(argv[1]) : 3000;
  const unsigned first = argc > 2 ? std::atoi(argv[2]) : 0;
  int missed = 0, found = 0, native = 0, groups = 0;
  for (unsigned seed = first; seed < first + trials; ++seed)
  {
    Trial small(seed, true), large(seed, false);
    const bool agrees = small.Run() && (seed % kCompared || large.Run()) && Texts(seed) &&
                        Groups(seed, groups) && Huge<Wide>(seed) && Huge<unsigned __int128>(seed) &&
                        Native<std::int32_t>(seed, native) && Native<std::uint32_t>(seed, native) &&
                        Native<std::int64_t>(seed, native) && Native<std::uint64_t>(seed, native);
    if (!agrees)
    {
      std::println("numbers disagreement in trial {}", seed);
      return 1;
    }
    missed += large.missed_;
    found += large.found_;
  }
  std::println("{} trials agree; larger types: {} values found, {} missed; native: {} missed; "
               "groups: {} missed",
               trials, found, missed, native, groups);
}
