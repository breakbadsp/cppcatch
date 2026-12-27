#include "library.hpp"
#include <algorithm>
#include <map>
#include <string>

namespace cppcatch
{
namespace
{
constexpr ArgumentRule kNone{};
constexpr ArgumentRule kString{ArgumentEffect::ReadString};
constexpr ArgumentRule kRead{ArgumentEffect::Read};
constexpr ArgumentRule kWrite{ArgumentEffect::Write};
constexpr ArgumentRule Reads(int p_count, int p_scale = -1)
{
  return {ArgumentEffect::Read, p_count, p_scale};
}
constexpr ArgumentRule Writes(int p_count, int p_scale = -1)
{
  return {ArgumentEffect::Write, p_count, p_scale};
}
const std::map<std::string_view, LibraryRule> &Rules()
{
  static const std::map<std::string_view, LibraryRule> kRules{
      {"puts", {{kString}}},
      {"fputs", {{kString, kNone}}},
      {"fputws", {{kString, kNone}}},
      {"fputc", {{kNone, kNone}}},
      {"putc", {{kNone, kNone}}},
      {"fputwc", {{kNone, kNone}}},
      {"fgetc", {{kNone}}},
      {"getc", {{kNone}}},
      {"getchar", {{}}},
      {"fflush", {{kNone}}},
      {"fclose", {{kNone}}},
      {"feof", {{kNone}}},
      {"ferror", {{kNone}}},
      {"fopen", {{kString, kString}}},
      {"perror", {{kString}}},
      {"remove", {{kString}}},
      {"rename", {{kString, kString}}},
      {"system", {{kString}}},
      {"getenv", {{kString}}},
      {"rand", {{}}},
      {"clock", {{}}},
      {"time", {{kWrite}}},
      {"fgets", {{Writes(1), kNone, kNone}}},
      {"fgetws", {{Writes(1), kNone, kNone}}},
      {"fread", {{Writes(1, 2), kNone, kNone, kNone}}},
      {"fwrite", {{Reads(1, 2), kNone, kNone, kNone}}},
      {"read", {{kNone, Writes(2), kNone}}},
      {"write", {{kNone, Reads(2), kNone}}},
      {"recv", {{kNone, Writes(2), kNone, kNone}}},
      {"send", {{kNone, Reads(2), kNone, kNone}}},
      {"gets", {{{ArgumentEffect::WriteUnknown}}}},
      {"strcmp", {{kString, kString}}},
      {"strcasecmp", {{kString, kString}}},
      {"strcoll", {{kString, kString}}},
      {"wcscmp", {{kString, kString}}},
      {"strstr", {{kString, kString}}},
      {"strpbrk", {{kString, kString}}},
      {"strspn", {{kString, kString}}},
      {"strcspn", {{kString, kString}}},
      {"wcsstr", {{kString, kString}}},
      {"strchr", {{kString, kNone}}},
      {"strrchr", {{kString, kNone}}},
      {"wcschr", {{kString, kNone}}},
      {"wcsrchr", {{kString, kNone}}},
      // These stop at the first difference, so only the first element is certain.
      {"strncmp", {{kRead, kRead, kNone}}},
      {"strncasecmp", {{kRead, kRead, kNone}}},
      {"wcsncmp", {{kRead, kRead, kNone}}},
      {"memchr", {{kRead, kNone, kNone}}},
      {"strnlen", {{kRead, kNone}}},
      {"memcmp", {{Reads(2), Reads(2), kNone}}},
      {"wmemcmp", {{Reads(2), Reads(2), kNone}}},
      {"atoi", {{kString}, true}},
      {"atol", {{kString}, true}},
      {"atoll", {{kString}, true}},
      {"atof", {{kString}}},
      {"wcstol", {{kString, kWrite, kNone}, true}},
      {"strtol", {{kString, kWrite, kNone}, true}},
      {"strtoll", {{kString, kWrite, kNone}, true}},
      {"strtoul", {{kString, kWrite, kNone}, true}},
      {"strtoull", {{kString, kWrite, kNone}, true}},
      {"strtod", {{kString, kWrite}}},
  };
  return kRules;
}
const std::map<std::string_view, FormatRule> &Formats()
{
  static const std::map<std::string_view, FormatRule> kFormats{
      {"printf", {0}},
      {"wprintf", {0}},
      {"fprintf", {1}},
      {"fwprintf", {1}},
      {"dprintf", {1}},
      {"syslog", {1}},
      {"sprintf", {1, 0}},
      {"snprintf", {2, 0, 1}},
      {"swprintf", {2, 0, 1}},
      {"scanf", {0, -1, -1, true}},
      {"fscanf", {1, -1, -1, true}},
      {"sscanf", {1, -1, -1, true}},
  };
  return kFormats;
}
} // namespace
const LibraryRule *FindLibraryRule(std::string_view p_name)
{
  const auto it = Rules().find(p_name);
  return it == Rules().end() ? nullptr : &it->second;
}
const FormatRule *FindFormatRule(std::string_view p_name)
{
  const auto it = Formats().find(p_name);
  return it == Formats().end() ? nullptr : &it->second;
}
std::optional<FormatSummary> ParseFormat(std::string_view p_format)
{
  FormatSummary summary;
  int longest = 0;
  bool bounded = true;
  const auto digit = [&](size_t p_at)
  { return p_at < p_format.size() && p_format[p_at] >= '0' && p_format[p_at] <= '9'; };
  for (size_t i = 0; i < p_format.size(); ++i)
  {
    if (p_format[i] != '%')
    {
      ++summary.minimum_;
      longest += 1;
      continue;
    }
    if (++i >= p_format.size())
    {
      return std::nullopt;
    }
    if (p_format[i] == '%')
    {
      ++summary.minimum_;
      longest += 1;
      continue;
    }
    const auto start = i;
    while (i < p_format.size() && std::string_view("-+ #0'").contains(p_format[i]))
    {
      ++i;
    }
    int width = 0;
    for (; digit(i); ++i)
    {
      width = std::min(width * 10 + (p_format[i] - '0'), 100000);
    }
    if (i < p_format.size() && (p_format[i] == '*' || p_format[i] == '$'))
    {
      return std::nullopt;
    }
    if (i < p_format.size() && p_format[i] == '.')
    {
      for (++i; digit(i); ++i)
      {
      }
      if (i < p_format.size() && p_format[i] == '*')
      {
        return std::nullopt;
      }
    }
    const bool plain = i == start;
    bool wide = false;
    while (i < p_format.size() && std::string_view("hlLqjzt").contains(p_format[i]))
    {
      wide |= p_format[i++] == 'l';
    }
    if (i >= p_format.size() || !std::string_view("diouxXeEfFgGaAcspn").contains(p_format[i]))
    {
      return std::nullopt;
    }
    const char conversion = p_format[i];
    // A 64-bit number needs 22 octal digits. The sign and an alternate form add more.
    const bool integer = std::string_view("diouxXc").contains(conversion) && plain;
    const bool narrow = !std::string_view("hlLqjzt").contains(p_format[i - 1]);
    bounded &= integer;
    longest += conversion == 'c' ? 1 : narrow ? 11 : 22;
    if (conversion == 's' && plain)
    {
      summary.pieces_.push_back({'s', wide});
      continue;
    }
    if (conversion == 'n')
    {
      summary.pieces_.push_back({'n'});
      continue;
    }
    // Any number prints at least one digit, except zero with a zero precision.
    const bool number = conversion != 's' && (plain || width > 0);
    summary.minimum_ += std::max(width, number ? 1 : 0);
    summary.exact_ = false;
    summary.pieces_.push_back({conversion == 's' ? 'r' : '\0', wide});
  }
  summary.maximum_ = bounded ? longest : -1;
  return summary;
}
std::optional<std::vector<ScanPiece>> ParseScan(std::string_view p_format)
{
  std::vector<ScanPiece> pieces;
  for (size_t i = 0; i < p_format.size(); ++i)
  {
    if (p_format[i] != '%')
    {
      continue;
    }
    if (++i < p_format.size() && p_format[i] == '%')
    {
      continue;
    }
    const bool ignored = i < p_format.size() && p_format[i] == '*';
    i += ignored;
    int width = 0;
    for (; i < p_format.size() && p_format[i] >= '0' && p_format[i] <= '9'; ++i)
    {
      width = std::min(width * 10 + (p_format[i] - '0'), 100000);
    }
    bool wide = false;
    while (i < p_format.size() && std::string_view("hlLqjzt").contains(p_format[i]))
    {
      wide |= p_format[i++] == 'l';
    }
    if (i >= p_format.size() || !std::string_view("diouxXeEfFgGaAcspn[").contains(p_format[i]))
    {
      return std::nullopt;
    }
    const char conversion = p_format[i];
    if (conversion == '[')
    {
      // A bracket right after the opening one, or after ^, belongs to the set.
      i += i + 1 < p_format.size() && p_format[i + 1] == '^';
      i = p_format.find(']', i + 2);
      if (i == std::string_view::npos)
      {
        return std::nullopt;
      }
    }
    if (ignored)
    {
      continue;
    }
    const bool number = std::string_view("diouxX").contains(conversion) && !width;
    const bool string = conversion == 's' || conversion == '[';
    pieces.push_back({number ? 'd' : string && width ? 's' : '\0', width, wide});
  }
  return pieces;
}
} // namespace cppcatch
