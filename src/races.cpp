#include "races.hpp"
#include <algorithm>
#include <format>

namespace cppcatch
{
namespace
{
bool Concurrent(const ThreadTrace &p_trace, const Access &p_a, const Access &p_b)
{
  if (p_a.worker_ == p_b.worker_)
  {
    return false;
  }
  const auto &a = p_trace.workers_[p_a.worker_];
  const auto &b = p_trace.workers_[p_b.worker_];
  const int start_a = p_a.worker_ ? a.start_ : p_a.step_;
  const int end_a = p_a.worker_ ? a.join_ : p_a.step_;
  const int start_b = p_b.worker_ ? b.start_ : p_b.step_;
  const int end_b = p_b.worker_ ? b.join_ : p_b.step_;
  return start_a < end_b && start_b < end_a;
}
} // namespace
std::vector<Finding> CheckRaces(ThreadTrace &p_trace)
{
  std::vector<Finding> findings;
  if (!p_trace.gap_.empty())
  {
    return findings;
  }
  // A caller can bind two references to the same scalar, global or subobject.
  std::map<int, std::vector<const Access *>> external;
  for (const auto &access : p_trace.accesses_)
  {
    if (!access.external_type_)
    {
      continue;
    }
    auto &group = external[access.external_type_];
    for (const auto *other : group)
    {
      if (other->object_ != access.object_ && (other->reference_ || access.reference_) &&
          (!other->field_ || !access.field_ || other->field_ == access.field_) &&
          (!other->index_ || !access.index_ || other->index_ == access.index_) &&
          (other->write_ || access.write_) && Concurrent(p_trace, *other, access) &&
          std::ranges::none_of(other->locks_,
                               [&](int p_id) { return access.locks_.contains(p_id); }))
      {
        p_trace.gap_ = "unresolved data identity";
        return {};
      }
    }
    group.push_back(&access);
  }
  std::map<int, std::vector<const Access *>> prior;
  std::set<int> reported;
  for (const auto &access : p_trace.accesses_)
  {
    if (reported.contains(access.object_))
    {
      continue;
    }
    auto &earlier = prior[access.object_];
    for (const auto *other : earlier)
    {
      if ((!other->write_ && !access.write_) || !Concurrent(p_trace, *other, access) ||
          std::ranges::any_of(other->locks_,
                              [&](int p_id) { return access.locks_.contains(p_id); }))
      {
        continue;
      }
      Finding finding{access.call_.line_ ? access.call_ : access.at_,
                      10,
                      std::format("possible data race on '{}' during {}", access.name_,
                                  access.write_ ? "write" : "read"),
                      {}};
      finding.notes_.push_back(
          {other->at_, other->write_ ? "conflicting write here" : "conflicting read here"});
      if (access.call_.line_)
      {
        finding.notes_.push_back(
            {access.at_, access.write_ ? "write in helper" : "read in helper"});
      }
      if (other->call_.line_)
      {
        finding.notes_.push_back({other->call_, "conflicting helper called here"});
      }
      for (const int id : {other->worker_, access.worker_})
      {
        if (id)
        {
          finding.notes_.push_back(
              {p_trace.workers_[id].launch_, "concurrent worker launched here"});
        }
      }
      findings.push_back(std::move(finding));
      reported.insert(access.object_);
      break;
    }
    earlier.push_back(&access);
  }
  return findings;
}
} // namespace cppcatch
