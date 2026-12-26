#include <atomic>
#include <mutex>
#include <thread>

void SiblingWrites()
{
  int x = 0;
  std::thread a([&] { ++x; });
  std::thread b([&] { x = 2; });
  a.join();
  b.join();
} // CC010
int ParentRead()
{
  int x = 0;
  std::jthread t([&x] { x = 1; });
  return x;
} // CC010
int Joined()
{
  int x = 0;
  std::thread t([&x] { ++x; });
  t.join();
  return x;
} // ok
int Scoped()
{
  int x = 0;
  {
    std::jthread a([&] { ++x; });
  }
  std::jthread b([&] { x = 2; });
  b.join();
  return x;
} // ok
void Guarded()
{
  std::mutex m;
  int x = 0;
  std::jthread a(
      [&]
      {
        std::lock_guard lock(m);
        ++x;
      });
  std::jthread b(
      [&]
      {
        std::scoped_lock lock(m);
        x = 2;
      });
} // ok
void DifferentLocks()
{
  std::mutex m, n;
  int x = 0;
  std::jthread a(
      [&]
      {
        std::lock_guard lock(m);
        ++x;
      });
  std::jthread b(
      [&]
      {
        std::lock_guard lock(n);
        ++x;
      });
} // CC010
void ManualGuard()
{
  std::mutex m;
  int x = 0;
  std::jthread a(
      [&]
      {
        m.lock();
        ++x;
        m.unlock();
      });
  std::unique_lock lock(m);
  ++x;
} // ok
void AfterUnlock()
{
  std::mutex m;
  int x = 0;
  std::jthread a(
      [&]
      {
        m.lock();
        m.unlock();
        ++x;
      });
  std::lock_guard lock(m);
  ++x;
} // CC010
void Copies()
{
  int x = 0;
  std::thread a([x]() mutable { ++x; });
  ++x;
  a.join();
} // ok
void AtomicOnly()
{
  std::atomic<int> x{0};
  std::jthread a([&] { ++x; });
  ++x;
} // ok
void ReadOnly()
{
  int x = 0;
  std::jthread a([&] { int y = x; });
  std::jthread b([&] { int z = x; });
} // ok
struct Pair
{
  int x, y;
};
void SeparateFields()
{
  Pair p{};
  std::jthread a([&] { ++p.x; });
  ++p.y;
} // ok
void SameField()
{
  Pair p{};
  std::jthread a([&] { ++p.x; });
  p.x = 4;
} // CC010
void Inc(int &x)
{
  ++x;
}
void WorkerReference()
{
  int x = 0;
  std::thread a(Inc, std::ref(x));
  ++x;
  a.join();
} // CC010
int shared;
void Global()
{
  std::jthread a([] { ++shared; });
  shared = 2;
} // CC010
thread_local int per_thread;
void ThreadLocal()
{
  std::jthread a([] { ++per_thread; });
  ++per_thread;
} // ok
void UnknownBranch(bool choice)
{
  int x = 0;
  std::jthread a(
      [&]
      {
        if (choice)
        {
          ++x;
        }
      });
  ++x;
} // partial:thread control flow
void UnknownSync();
void Opaque()
{
  int x = 0;
  std::jthread a(
      [&]
      {
        UnknownSync();
        ++x;
      });
  ++x;
} // partial:unsupported thread effect
void Named()
{
  int x = 0;
  auto run = [&] { ++x; };
  std::thread a(run);
  std::thread b(run);
  a.join();
  b.join();
} // CC010
void AliasGuard()
{
  std::mutex m;
  auto &alias = m;
  int x = 0;
  std::jthread a(
      [&]
      {
        std::lock_guard guard(alias);
        ++x;
      });
  std::lock_guard guard(m);
  ++x;
} // ok
void PointerAlias()
{
  int x = 0;
  int *p = &x;
  std::jthread a([p] { ++*p; });
  ++x;
} // CC010
void DistinctPointers()
{
  int x = 0, y = 0;
  int *p = &x;
  std::jthread a([p] { ++*p; });
  ++y;
} // ok
void SequentialWorkers()
{
  int x = 0;
  std::thread a([&] { ++x; });
  a.join();
  std::thread b([&] { ++x; });
  b.join();
} // ok
void OverlappingRef()
{
  int x = 0;
  auto &alias = x;
  std::jthread a([&] { ++alias; });
  ++x;
} // CC010
void MixedAtomics()
{
  std::atomic<int> flag{0};
  int x = 0;
  std::jthread a(
      [&]
      {
        ++x;
        ++flag;
      });
  ++x;
} // partial:mixed atomic synchronization
void WritePointer(int *p)
{
  ++*p;
}
void PointerWorker()
{
  int x = 0;
  std::thread a(WritePointer, &x);
  ++x;
  a.join();
} // CC010
void PrivateMutex()
{
  int x = 0;
  auto run = [&]
  {
    std::mutex m;
    std::lock_guard lock(m);
    ++x;
  };
  std::jthread a(run);
  std::jthread b(run);
} // CC010
void UnknownMutexes(std::mutex &m, std::mutex &n)
{
  int x = 0;
  std::jthread a(
      [&]
      {
        std::lock_guard guard(m);
        ++x;
      });
  std::lock_guard guard(n);
  ++x;
} // partial:unresolved lock identity
