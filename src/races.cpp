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
// Only globals have negative, program-wide IDs. A positive ID in a summary
// must be rebound to the actual argument before comparing any accesses.
std::string Apply(ThreadTrace &p_trace, const ThreadCall &p_call, const ThreadTrace &p_body)
{
  if (p_body.candidate_)
  {
    return "unsupported thread launch";
  }
  if (!p_body.gap_.empty())
  {
    return p_body.gap_;
  }
  if (p_trace.accesses_.size() + p_body.accesses_.size() > kMaxAccesses)
  {
    return "access limit";
  }
  for (const auto &effect : p_body.accesses_)
  {
    Access access = effect;
    if (effect.object_ > 0)
    {
      const auto param = p_body.parameters_.find(effect.object_);
      if (param == p_body.parameters_.end() || param->second >= p_call.arguments_.size())
      {
        return "unresolved helper object";
      }
      access = p_call.arguments_[param->second];
      if (!access.object_)
      {
        continue; // Private argument copy.
      }
      access.at_ = effect.at_;
      access.write_ = effect.write_;
      access.conditional_ = effect.conditional_;
    }
    if (access.write_ && p_trace.flags_.contains(access.object_))
    {
      return "thread control flow";
    }
    access.worker_ = p_call.worker_;
    access.call_ = p_call.at_;
    access.step_ = p_call.step_;
    access.locks_ = p_call.locks_;
    for (const int lock : effect.locks_)
    {
      int id = lock;
      if (lock > 0)
      {
        const auto param = p_body.parameters_.find(lock);
        if (param == p_body.parameters_.end() || param->second >= p_call.arguments_.size())
        {
          return "unresolved lock identity";
        }
        id = p_call.arguments_[param->second].object_;
      }
      if (lock < 0)
      {
        if (const auto name = p_body.lock_names_.find(lock); name != p_body.lock_names_.end())
        {
          p_trace.lock_names_.try_emplace(id, name->second);
        }
      }
      if (!id || !access.locks_.insert(id).second)
      {
        return "unresolved lock identity";
      }
    }
    p_trace.accesses_.push_back(std::move(access));
  }
  return {};
}
std::string LinkCalls(ThreadTrace &p_trace, const ThreadTraces &p_traces,
                      const std::set<int> &p_ambiguous, size_t &p_remaining, unsigned p_depth)
{
  if (p_depth >= 8 || p_trace.calls_.size() > p_remaining)
  {
    return "thread call limit";
  }
  p_remaining -= p_trace.calls_.size();
  for (const auto &call : p_trace.calls_)
  {
    if (p_ambiguous.contains(call.function_))
    {
      return "ambiguous thread definition";
    }
    const auto body = p_traces.find(call.function_);
    if (body == p_traces.end())
    {
      return "missing thread definition";
    }
    const auto &summary = body->second;
    if (summary.calls_.empty() || summary.candidate_ || !summary.gap_.empty())
    {
      if (const auto gap = Apply(p_trace, call, summary); !gap.empty())
      {
        return gap;
      }
      continue;
    }
    // Bind inner calls before replacing this frame's symbolic parameters.
    auto nested = summary;
    if (const auto gap = LinkCalls(nested, p_traces, p_ambiguous, p_remaining, p_depth + 1);
        !gap.empty())
    {
      return gap;
    }
    if (const auto gap = Apply(p_trace, call, nested); !gap.empty())
    {
      return gap;
    }
  }
  std::ranges::stable_sort(p_trace.accesses_, {}, &Access::step_);
  return {};
}
} // namespace
std::vector<Finding> CheckRaces(ThreadTrace &p_trace, const ThreadTraces &p_traces,
                                const std::set<int> &p_ambiguous)
{
  if (p_trace.gap_.empty() && !p_trace.calls_.empty())
  {
    size_t remaining = kMaxAccesses;
    p_trace.gap_ = LinkCalls(p_trace, p_traces, p_ambiguous, remaining, 0);
  }
  std::vector<Finding> findings;
  if (!p_trace.gap_.empty())
  {
    return findings;
  }
  // A caller can bind two references to the same scalar, global or subobject.
  std::map<std::string, std::vector<const Access *>> external;
  for (const auto &access : p_trace.accesses_)
  {
    if (access.external_type_.empty())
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
  // A locked lookup either inserts or observes an earlier insertion. A
  // competing lookup under the same lock cannot insert concurrently with
  // a later size read ordered after that lookup, whichever took the lock first.
  std::map<std::pair<int, size_t>, std::vector<const Access *>> insertions;
  const auto may_write = [&](const Access &p_writer, const Access &p_other)
  {
    if (!p_writer.insertion_)
    {
      return p_writer.write_;
    }
    const auto &lookups = insertions.at({p_writer.object_, *p_writer.insertion_});
    return std::ranges::none_of(lookups,
                                [&](const Access *p_lookup)
                                {
                                  // A join or a subsequent launch carries the lookup's ordering to
                                  // another worker. No worker has more than one candidate per key.
                                  return p_lookup->step_ < p_other.step_ &&
                                         !Concurrent(p_trace, *p_lookup, p_other) &&
                                         std::ranges::any_of(
                                             p_lookup->locks_, [&](int p_lock)
                                             { return p_writer.locks_.contains(p_lock); });
                                });
  };
  std::set<int> reported;
  for (const auto &access : p_trace.accesses_)
  {
    if (reported.contains(access.object_))
    {
      continue;
    }
    if (access.insertion_)
    {
      insertions[{access.object_, *access.insertion_}].push_back(&access);
    }
    auto &earlier = prior[access.object_];
    for (const auto *other : earlier)
    {
      if ((!may_write(*other, access) && !may_write(access, *other)) ||
          !Concurrent(p_trace, *other, access) ||
          std::ranges::any_of(other->locks_,
                              [&](int p_id) { return access.locks_.contains(p_id); }))
      {
        continue;
      }
      if (access.conditional_ || other->conditional_)
      {
        p_trace.gap_ = "thread control flow";
        return {};
      }
      Finding finding{access.call_.line_ ? access.call_ : access.at_,
                      kRaceRule,
                      std::format("possible data race on '{}' during {}", access.name_,
                                  access.write_ ? "write" : "read"),
                      {}};
      finding.notes_.push_back(
          {other->at_, other->write_ ? "conflicting write here" : "conflicting read here"});
      if (access.call_.line_)
      {
        finding.notes_.push_back({access.at_, access.write_ ? "write here" : "read here"});
      }
      if (other->call_.line_)
      {
        finding.notes_.push_back({other->call_, "conflicting access reached from here"});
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
