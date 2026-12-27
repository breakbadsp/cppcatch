#include "text.hpp"
#include <algorithm>
#include <iterator>
#include <utility>
#include <vector>

namespace cppcatch
{
void ByteText::Forget(std::int64_t p_begin, std::int64_t p_end)
{
  if (p_begin >= p_end || ranges_.empty())
  {
    return;
  }
  auto item = ranges_.lower_bound(p_begin);
  if (item != ranges_.begin() && std::prev(item)->second.end_ > p_begin)
  {
    --item;
  }
  while (item != ranges_.end() && item->first < p_end)
  {
    const auto [begin, range] = *item;
    item = ranges_.erase(item);
    // A character that loses one byte is no longer known.
    const std::int64_t unit = std::max(1, range.width_);
    if (begin < p_begin)
    {
      const auto kept = begin + (p_begin - begin) / unit * unit;
      if (kept > begin)
      {
        ranges_.emplace(begin, Range{kept, range.width_});
      }
    }
    if (range.end_ > p_end)
    {
      const auto rest = begin + (p_end - begin + unit - 1) / unit * unit;
      if (rest < range.end_)
      {
        ranges_.emplace(rest, Range{range.end_, range.width_});
      }
      return;
    }
  }
}
void ByteText::Insert(std::int64_t p_begin, std::int64_t p_end, int p_width)
{
  if (p_begin >= p_end)
  {
    return;
  }
  Forget(p_begin, p_end);
  auto next = ranges_.lower_bound(p_begin);
  // A value that spans two ranges is known only when they are one range.
  if (next != ranges_.end() && next->first == p_end && next->second.width_ == p_width)
  {
    p_end = next->second.end_;
    next = ranges_.erase(next);
  }
  if (next != ranges_.begin())
  {
    auto &[end, width] = std::prev(next)->second;
    // Filling a buffer one element at a time must not grow the map.
    if (end == p_begin && width == p_width)
    {
      end = p_end;
      return;
    }
  }
  ranges_.emplace(p_begin, Range{p_end, p_width});
}
void ByteText::Zero(std::int64_t p_begin, std::int64_t p_end)
{
  Insert(p_begin, p_end, 0);
}
void ByteText::Characters(std::int64_t p_begin, std::int64_t p_count, int p_width)
{
  Insert(p_begin, p_begin + p_count * p_width, p_width);
}
void ByteText::CopyFrom(const ByteText &p_source, std::int64_t p_from, std::int64_t p_to,
                        std::int64_t p_bytes)
{
  // Collect first, because the source and destination can be the same block.
  std::vector<std::pair<std::int64_t, Range>> pieces;
  for (const auto &[begin, range] : p_source.ranges_)
  {
    const std::int64_t unit = std::max(1, range.width_);
    auto first = std::max(begin, p_from);
    first = begin + (first - begin + unit - 1) / unit * unit;
    auto last = std::min(range.end_, p_from + p_bytes);
    last = begin + std::max<std::int64_t>(0, last - begin) / unit * unit;
    if (first < last)
    {
      pieces.push_back({first - p_from + p_to, {last - p_from + p_to, range.width_}});
    }
  }
  Forget(p_to, p_to + p_bytes);
  for (const auto &[begin, range] : pieces)
  {
    Insert(begin, range.end_, range.width_);
  }
}
TextLength ByteText::Length(std::int64_t p_offset, int p_width,
                            std::optional<std::int64_t> p_block_bytes) const
{
  auto position = p_offset;
  const auto count = [&] { return (position - p_offset) / p_width; };
  while (true)
  {
    if (p_block_bytes && position >= 0 && position + p_width > *p_block_bytes)
    {
      return {count(), false, position > p_offset};
    }
    auto item = ranges_.upper_bound(position);
    if (item == ranges_.begin())
    {
      return {count()};
    }
    --item;
    const auto &[begin, range] = *item;
    if (range.end_ < position + p_width)
    {
      return {count()};
    }
    if (!range.width_)
    {
      return {count(), true};
    }
    if (range.width_ != p_width || (position - begin) % p_width)
    {
      return {count()};
    }
    position = range.end_;
  }
}
std::optional<bool> ByteText::IsZero(std::int64_t p_offset, std::int64_t p_bytes) const
{
  auto item = ranges_.upper_bound(p_offset);
  if (p_bytes <= 0 || item == ranges_.begin())
  {
    return std::nullopt;
  }
  --item;
  const auto &[begin, range] = *item;
  if (range.end_ < p_offset + p_bytes)
  {
    return std::nullopt;
  }
  if (!range.width_)
  {
    return true;
  }
  if (range.width_ == p_bytes && (p_offset - begin) % p_bytes == 0)
  {
    return false;
  }
  return std::nullopt;
}
} // namespace cppcatch
