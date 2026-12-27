#pragma once
#include <optional>
#include <string_view>
#include <vector>

namespace cppcatch
{
enum class ArgumentEffect
{
  None = 0,
  ReadString,
  Read,
  Write,
  // The amount written depends on data the call receives.
  WriteUnknown,
  // One number stored from outside the program.
  Input,
  // Receives a pointer into the first argument.
  End
};
// How the result relates to the first argument.
enum class LibraryResult
{
  Unrelated = 0,
  // The argument itself, or null.
  Same,
  // Some position inside it, or null.
  Inside
};
struct ArgumentRule
{
  ArgumentEffect effect_{};
  // Positions of the arguments whose product is the element count. Without one,
  // a single element is accessed.
  int count_{-1}, scale_{-1};
};
// What a C library call may do to the memory its arguments point to. None of
// these functions keeps or releases a pointer it receives.
struct LibraryRule
{
  std::vector<ArgumentRule> arguments_;
  bool input_result_{};
  LibraryResult result_{};
};
struct FormatRule
{
  int format_{}, destination_{-1}, limit_{-1};
  bool scan_{};
};
struct FormatPiece
{
  // 's' for a whole string argument, 'r' for a string that is padded or cut,
  // 'n' for a stored count, 'd' and 'u' for a decimal number without padding,
  // 'c' for one character, 0 for anything else.
  char kind_{};
  bool wide_{};
};
struct FormatSummary
{
  // Characters that are always written, apart from complete strings.
  int minimum_{};
  // The most characters the conversions can write, or -1 without a limit.
  int maximum_{};
  // Only literal text, complete strings and decimal numbers, so the total is
  // their sum. The minimum counts one digit for each number.
  bool exact_{true};
  // One entry per variadic argument.
  std::vector<FormatPiece> pieces_;
};
struct ScanPiece
{
  // 'd' for a number of any size, 's' for a string of at most `width_`
  // characters, 'c' for exactly that many without a terminator, 'u' for a string
  // of any length, 0 for a value limited by the text itself.
  char kind_{};
  int width_{};
  bool wide_{};
};
const LibraryRule *FindLibraryRule(std::string_view p_name);
const FormatRule *FindFormatRule(std::string_view p_name);
// Returns nothing for a conversion it does not understand.
std::optional<FormatSummary> ParseFormat(std::string_view p_format);
// One entry per argument that receives a value.
std::optional<std::vector<ScanPiece>> ParseScan(std::string_view p_format);
} // namespace cppcatch
