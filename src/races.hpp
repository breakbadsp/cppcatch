#pragma once
#include "ir.hpp"
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace cppcatch
{
struct Worker
{
  Location launch_;
  int start_{};
  int join_{};
  Location join_at_{};
};
struct Access
{
  Location at_;
  std::string name_;
  int object_{};
  int worker_{};
  int step_{};
  bool write_{};
  std::set<int> locks_;
  std::string external_type_{};
  bool reference_{};
  int field_{};
  std::optional<uint64_t> index_{};
  Location call_{};
  bool conditional_{};
  std::optional<size_t> insertion_{}; // Key for a possible map structure write.
};
inline constexpr size_t kMaxAccesses = 1024;
struct ThreadCall
{
  int function_{};
  Location at_;
  int worker_{};
  int step_{};
  std::set<int> locks_;
  std::vector<Access> arguments_;
};
struct ThreadTrace
{
  // Worker zero is the launching thread. Only its operations have a fixed step.
  std::vector<Worker> workers_{{}};
  std::vector<Access> accesses_;
  std::vector<ThreadCall> calls_;
  std::map<int, std::string> lock_names_;
  std::set<int> callees_;
  std::set<int> flags_;
  std::map<int, unsigned> parameters_;
  std::string gap_;
  bool candidate_{};
};
using ThreadTraces = std::map<int, ThreadTrace>;
std::vector<Finding> CheckRaces(ThreadTrace &p_trace, const ThreadTraces &p_traces,
                                const std::set<int> &p_ambiguous);
} // namespace cppcatch
