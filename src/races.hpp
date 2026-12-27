#pragma once
#include "ir.hpp"
#include <cstdint>
#include <optional>

namespace cppcatch
{
struct Worker
{
  Location launch_;
  int start_{};
  int join_{};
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
  int external_type_{};
  bool reference_{};
  int field_{};
  std::optional<uint64_t> index_{};
  Location call_{};
};
struct ThreadTrace
{
  // Worker zero is the launching thread. Only its operations have a fixed step.
  std::vector<Worker> workers_{{}};
  std::vector<Access> accesses_;
  std::string gap_;
  bool candidate_{};
};
std::vector<Finding> CheckRaces(ThreadTrace &p_trace);
} // namespace cppcatch
