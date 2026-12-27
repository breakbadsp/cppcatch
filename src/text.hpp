#pragma once
#include <cstdint>
#include <map>
#include <optional>

namespace cppcatch
{
struct TextLength
{
  // Every element before this index is known to be nonzero.
  std::int64_t minimum_{};
  bool exact_{};
  // The scan reached the end of the block without a terminator.
  bool unterminated_{};
};
// Records which bytes of a block hold zero and which hold nonzero characters.
// Everything else is unknown, so a length derived from it is proven.
class ByteText final
{
public:
  void Clear()
  {
    ranges_.clear();
  }
  [[nodiscard]] bool Empty() const
  {
    return ranges_.empty();
  }
  void Forget(std::int64_t p_begin, std::int64_t p_end);
  void Zero(std::int64_t p_begin, std::int64_t p_end);
  void Characters(std::int64_t p_begin, std::int64_t p_count, int p_width);
  void CopyFrom(const ByteText &p_source, std::int64_t p_from, std::int64_t p_to,
                std::int64_t p_bytes);
  [[nodiscard]] TextLength Length(std::int64_t p_offset, int p_width,
                                  std::optional<std::int64_t> p_block_bytes) const;

  // True for zero, false for a nonzero element, nothing if either is possible.
  [[nodiscard]] std::optional<bool> IsZero(std::int64_t p_offset, std::int64_t p_bytes) const;

private:
  struct Range
  {
    std::int64_t end_{};
    // Zero bytes have no width. Characters keep theirs, because one nonzero
    // byte of a wide character says nothing about the others.
    int width_{};
  };
  void Insert(std::int64_t p_begin, std::int64_t p_end, int p_width);
  std::map<std::int64_t, Range> ranges_;
};
} // namespace cppcatch
