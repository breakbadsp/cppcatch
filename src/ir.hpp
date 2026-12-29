#pragma once
#include <map>
#include <set>
#include <string>
#include <vector>

namespace cppcatch
{
using Slot = int;
// Bound per-element initialization in both lowering and execution.
inline constexpr unsigned kListedElements = 64;
struct Location
{
  std::string file_;
  unsigned line_{}, column_{};
  auto operator<=>(const Location &) const = default;
};
enum class Kind
{
  Plain = 0,
  Raw,
  Unique,
  Vector,
  Shared,
  Weak,
  Borrow,
  String,
  Reference
};
enum class Family
{
  None = 0,
  Scalar,
  Array,
  C,
  Stack,
  Static,
  Managed,
  External
};
enum class Op
{
  Unknown = 0,
  Constant,
  Null,
  Allocate,
  Resize,
  Local,
  Copy,
  Move,
  Borrow,
  Offset,
  Use,
  Release,
  Destroy,
  Drop,
  Reset,
  Detach,
  Swap,
  Escape,
  Opaque,
  Call,
  Branch,
  Jump,
  Return,
  Test,
  Add,
  EndObject,
  Gap,
  Field,
  CopyFields,
  Bind,
  Store,
  Load,
  FieldAddress,
  IndirectOwner,
  Terminate,
  StackAllocate,
  Multiply,
  Convert,
  Compound,
  Clobber,
  Complement,
  Length,
  Construct,
  Text,
  Fill,
  CopyText,
  Format,
  Read,
  Alias,
  // Forms a view and says how long it is.
  View,
  // A new string of the same length as its source.
  SameLength,
  // Compares a text with a literal. Zero means equal.
  Match,
  Expired,
  LockWeak,
  Vector
};
struct Instruction
{
  Op op_{};
  Location at_{};
  Slot out_{}, a_{}, b_{};
  int number_{};
  int bytes_{};
  int length_{-1};
  int maximum_{-1};
  bool heap_destructor_{};
  Slot extent_{};
  Kind kind_{};
  Family family_{};
  std::string text_{};
  std::vector<Slot> args_{};
  std::vector<Slot> mutable_scalars_{};
  std::vector<Slot> mutable_pointers_{};
  // Arguments passed by value to a parameter that points to a complete object type.
  std::vector<Slot> pointees_{};
  // Numbers that a format prints.
  std::vector<Slot> numbers_{};
  // Identifies the callee, so that two results of one function can be related.
  int origin_{};
  // Integer types of the first and second operand: the width in bits, negative
  // when signed. For an access, the second operand is the index.
  int domain_{}, right_domain_{};
};
// An array that outlives a call. Every function that names it sees one object.
struct SharedArray
{
  Slot slot_{};
  int id_{};
  int bytes_{};
  Location at_{};
};
struct Parameter
{
  Slot slot_{};
  Kind kind_{};
  bool by_reference_{};
};
struct Function
{
  std::string name_;
  Location at_;
  Kind result_{};
  std::vector<Parameter> parameters_{};
  std::vector<Instruction> code_{};
  Slot slots_{};
  bool root_{};
  std::map<Slot, int> globals_;
  std::vector<SharedArray> arrays_;
  // The source file that holds the body, or zero for one from a header.
  int unit_{};
  std::map<Slot, std::string> names_{};
  bool boolean_result_{};
  bool has_receiver_{};
};
using Program = std::map<int, Function>;
struct Note
{
  Location at_;
  std::string text_;
  auto operator<=>(const Note &) const = default;
};
struct EvidenceEvent
{
  Location at_;
  std::string function_, action_, symbol_;
  int target_{}, group_{};
  std::vector<std::string> aliases_{};
  std::string receiver_{};
  auto operator<=>(const EvidenceEvent &) const = default;
};
struct EvidencePath
{
  std::vector<Note> guards_;
  std::vector<EvidenceEvent> events_;
  bool truncated_{};
  auto operator<=>(const EvidencePath &) const = default;
};
inline constexpr int kRaceRule = 10;
// Opens the history of an object that the analyzed function did not create.
inline constexpr char kUnknownOrigin[] = "object of unknown origin";
struct Finding
{
  Location at_;
  int rule_{};
  std::string message_;
  std::vector<Note> notes_;
  auto operator<=>(const Finding &) const = default;
};
struct Report
{
  std::vector<Finding> findings_;
  std::set<std::string> gaps_;
  std::vector<std::string> events_;
  bool skipped_{};
  std::vector<EvidencePath> paths_{};
  bool truncated_{};
};
Report Analyze(const Program &p_program, int p_entry, bool p_trace = false,
               bool p_evidence = false);
} // namespace cppcatch
