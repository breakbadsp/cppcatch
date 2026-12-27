// Compares ByteText with a plain array that stores one fact per byte.
#include "text.hpp"
#include <array>
#include <cstdlib>
#include <print>
#include <random>

using cppcatch::ByteText;

namespace
{
constexpr int kBytes = 12;
struct Fact
{
  // 0 unknown, 1 zero, 2 part of a nonzero character.
  int kind_{};
  int width_{};
  // Position of this byte in its character.
  int part_{};
  // Which write put the character here. Halves of two characters are not one.
  int write_{};
  bool operator==(const Fact &) const = default;
};
using Model = std::array<Fact, kBytes>;
// A character is known only while all of its bytes are.
void Repair(Model &p_model)
{
  for (int i = 0; i < kBytes; ++i)
  {
    const auto fact = p_model[i];
    if (fact.kind_ != 2)
    {
      continue;
    }
    const int begin = i - fact.part_;
    bool whole = begin >= 0 && begin + fact.width_ <= kBytes;
    for (int k = 0; whole && k < fact.width_; ++k)
    {
      whole = p_model[begin + k] == Fact{2, fact.width_, k, fact.write_};
    }
    if (!whole)
    {
      p_model[i] = {};
    }
  }
}
void Set(Model &p_model, int p_begin, int p_end, int p_kind, int p_width, int p_write)
{
  for (int i = p_begin; i < p_end; ++i)
  {
    p_model[i] = p_kind == 2 ? Fact{2, p_width, (i - p_begin) % p_width, p_write} : Fact{p_kind};
  }
  // Two passes, because dropping one byte can break the character before it.
  Repair(p_model);
  Repair(p_model);
}
void Check(const ByteText &p_text, const Model &p_model, int p_run)
{
  for (const int width : {1, 2, 4})
  {
    for (int offset = 0; offset < kBytes; ++offset)
    {
      int count = 0;
      bool exact = false, end = false;
      for (int at = offset;; at += width, ++count)
      {
        if (at + width > kBytes)
        {
          end = count > 0;
          break;
        }
        bool zero = true;
        for (int k = 0; k < width; ++k)
        {
          zero &= p_model[at + k].kind_ == 1;
        }
        exact = zero;
        if (zero || p_model[at] != Fact{2, width, 0, p_model[at].write_})
        {
          break;
        }
      }
      const auto length = p_text.Length(offset, width, kBytes);
      if (length.minimum_ != count || length.exact_ != exact || length.unterminated_ != end)
      {
        std::println(stderr, "run {} offset {} width {}: {} {} {} instead of {} {} {}", p_run,
                     offset, width, length.minimum_, length.exact_, length.unterminated_, count,
                     exact, end);
        std::exit(1);
      }
    }
  }
}
} // namespace
int main()
{
  std::mt19937 random(7);
  const auto pick = [&](int p_limit)
  { return static_cast<int>(random() % static_cast<unsigned>(p_limit)); };
  for (int run = 0; run < 20000; ++run)
  {
    ByteText text;
    Model model{};
    for (int step = 0; step < 8; ++step)
    {
      const int begin = pick(kBytes);
      const int size = pick(kBytes - begin + 1);
      const int width = 1 << pick(3);
      switch (pick(4))
      {
      case 0:
        text.Forget(begin, begin + size);
        Set(model, begin, begin + size, 0, 0, step);
        break;
      case 1:
        text.Zero(begin, begin + size);
        Set(model, begin, begin + size, 1, 0, step);
        break;
      case 2:
        text.Characters(begin, size / width, width);
        Set(model, begin, begin + size / width * width, 2, width, step);
        break;
      default:
      {
        const int from = pick(kBytes - size + 1);
        const auto old = model;
        text.CopyFrom(ByteText(text), from, begin, size);
        for (int i = 0; i < size; ++i)
        {
          model[begin + i] = old[from + i];
          if (model[begin + i].kind_ == 2)
          {
            model[begin + i].write_ = step;
          }
        }
        Repair(model);
        Repair(model);
        break;
      }
      }
      Check(text, model, run);
    }
  }
}
