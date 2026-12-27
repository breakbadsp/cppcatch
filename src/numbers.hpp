#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
namespace cppcatch
{
// Holds every 64-bit number, signed or not, and what one operation makes of it.
using Wide = __int128;
inline constexpr Wide kUnlimited = Wide{1} << 100;
struct Interval
{
  Wide low_{-kUnlimited};
  Wide high_{kUnlimited};
};
Interval Both(const Interval &p_left, const Interval &p_right);
bool Inside(const Interval &p_inner, const Interval &p_outer);
// A type is a number of bits, negative when signed. Zero has no limits.
Interval TypeRange(int p_type);
enum class Operation
{
  // An unknown number that was not computed from others.
  Leaf = 0,
  Add,
  Subtract,
  // The constant minus the source.
  SubtractFrom,
  Multiply,
  Divide,
  Remainder,
  ShiftLeft,
  ShiftRight,
  And,
  Or,
  Xor,
  Least,
  Greatest,
  Magnitude,
  Cast,
  Truth,
  Not,
  Less,
  Equal,
  // A result that nothing is known about, except what it was computed from.
  Derived
};
// Reads a compound assignment such as "+=".
std::optional<Operation> ParseOperation(const std::string &p_text);
// The result in its type, or nothing for an undefined one such as a signed overflow.
std::optional<Wide> Calculate(Operation p_operation, Wide p_left, Wide p_right, int p_type);
// Every unknown number of an analysis and how it was computed. A definition does not
// depend on the path, so all paths share one collection that only grows.
class Numbers
{
public:
  struct Node
  {
    Operation operation_{};
    int source_{};
    Wide constant_{};
    // The second operand, instead of the constant.
    int other_{};
    int type_{};
    // The number that alone decides the value of this one.
    int root_{};
    // What the type and the origin allow, as opposed to a decision.
    Interval domain_{};
    // For a derived number, everything it was computed from.
    std::vector<int> sources_{};
    // For a text length, its known characters by index. For a character, the lengths
    // that it belongs to, by its index there.
    std::vector<std::pair<std::int64_t, int>> text_{};
    // The literals that this text was compared with, or for the result of such a
    // comparison, its literal and the length of the text.
    std::vector<std::pair<std::string, int>> literals_{};
    bool length_{};
    // A check on an operation whose semantics are unavailable cannot justify a finding.
    bool unsupported_{};
    bool parameter_{};
  };
  int Fresh(const Interval &p_domain = {});
  int Parameter();
  // A known number that does not fit in 64 bits with a sign.
  int Constant(Wide p_value);
  // The number of characters in a text.
  int Length(const Interval &p_domain);
  // Relates a length to a character that was read from the same terminated text.
  void Describe(int p_length, std::int64_t p_index, int p_character);
  // The result of comparing a text with a literal. Zero means equal.
  int Match(int p_length, const std::string &p_literal);
  // The first use of an unknown number tells its type.
  void SetType(int p_number, int p_type);
  // The same operation on the same numbers always gives the same number.
  int Compute(Operation p_operation, int p_source, Wide p_constant, int p_type);
  int Combine(Operation p_operation, int p_left, int p_right, int p_type);
  int Derive(std::vector<int> p_sources);
  int Unsupported(std::vector<int> p_sources);
  [[nodiscard]] const Node &At(int p_number) const
  {
    return nodes_[p_number];
  }
  // Whether the number is always zero or one.
  [[nodiscard]] bool IsTruth(int p_number) const;

private:
  int Insert(Node p_node);
  // The same operation gives the same number here too, but nothing more is known.
  int Unfollowed(Operation p_operation, int p_left, Wide p_constant, int p_type, int p_right);
  std::vector<Node> nodes_{Node{}};
  std::map<std::pair<int, std::string>, int> matches_;
  std::map<Wide, int> constants_;
  std::map<std::tuple<Operation, int, Wide, int, int>, int> results_;
};
// What the decisions on one path say about the unknown numbers.
//
// A range rules out a branch, so it must hold for every value that the number can have
// on the path, and it ignores what it cannot express. A report needs the opposite: a
// value for which every decision holds, and none of them is ignored.
class Decisions
{
public:
  explicit Decisions(const Numbers &p_numbers) : numbers_(&p_numbers)
  {
  }
  [[nodiscard]] Interval Span(int p_number) const;
  // Whether the number is nonzero, if the decisions settle that.
  [[nodiscard]] std::optional<bool> Truth(int p_number) const;
  [[nodiscard]] bool Excludes(int p_number, Wide p_value) const;
  void Decide(int p_number, bool p_truth);
  [[nodiscard]] bool Touches(int p_number) const;
  // The decisions contradict each other, so nothing can reach this point.
  [[nodiscard]] bool Contradictory() const
  {
    return contradictory_;
  }
  // Whether some value of every unknown number agrees with all decisions. A strict
  // answer also refuses numbers that may depend on each other in an unknown way.
  [[nodiscard]] bool Possible(bool p_strict) const;
  // Whether such a value also puts this number outside the given range.
  [[nodiscard]] bool Reaches(int p_number, Wide p_first, Wide p_end) const;
  // Numbers from outside the program, until something unknown has checked them.
  void AddInput(int p_number)
  {
    inputs_.insert(p_number);
  }
  void Trust(int p_number);
  [[nodiscard]] bool Tainted(int p_number) const;
  [[nodiscard]] bool FromComparison(int p_number) const;
  // Whether it depends on such a number in a way, or after a check, that is not followed.
  [[nodiscard]] bool Unproven(int p_number) const;

private:
  // A value of a root that agrees with every decision, and what another number is then.
  using Solution = std::pair<Wide, Wide>;
  struct Step
  {
    const Numbers::Node *node_{};
    size_t source_{}, other_{};
    std::optional<bool> truth_{};
  };
  // The computations that follow from the value of a root, which comes first.
  struct Plan
  {
    [[nodiscard]] size_t Place(int p_number) const;
    // Whether every decision agrees with this value of the root.
    bool Run(Wide p_value);
    std::vector<int> numbers_;
    std::vector<Step> steps_;
    std::vector<std::optional<Wide>> values_;
  };
  [[nodiscard]] Plan Prepare(int p_root, const std::vector<int> &p_numbers) const;
  [[nodiscard]] Interval SpanAt(int p_number, int p_depth, bool p_text) const;
  // What a text says about its length, or the length about a part of the text.
  void RelateText(int p_number, int p_depth, Interval &p_range, std::set<Wide> &p_excluded) const;
  // Whether a part of a text can say anything here. Other paths may have read more.
  [[nodiscard]] bool Matters(int p_number) const;
  [[nodiscard]] bool Permits(int p_number, bool p_zero) const;
  [[nodiscard]] bool ExcludedValue(int p_number, Wide p_value) const;
  void Restrict(int p_number, const Interval &p_range);
  void Exclude(int p_number, Wide p_value);
  [[nodiscard]] std::vector<Solution> Solve(int p_number, const std::vector<Wide> &p_goals,
                                            bool p_all = true) const;
  [[nodiscard]] std::vector<Solution> SolveText(int p_number, const std::vector<Wide> &p_goals,
                                                bool p_all = true) const;
  [[nodiscard]] bool Search(bool p_strict) const;
  [[nodiscard]] bool SolveGroup(const std::vector<int> &p_roots) const;
  const Numbers *numbers_;
  bool contradictory_{};
  // The last answers of Possible, loose and strict, until the next decision.
  mutable std::optional<bool> possible_[2];
  std::map<int, bool> truths_;
  // The roots of all numbers that were decided on.
  std::set<int> roots_;
  std::map<int, Interval> ranges_;
  std::map<int, std::set<Wide>> excluded_;
  std::set<int> inputs_;
  std::set<int> trusted_;
};
} // namespace cppcatch
