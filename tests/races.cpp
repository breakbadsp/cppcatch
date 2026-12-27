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
int &ReturnReference()
{
  std::jthread worker([] { ++shared; });
  return shared;
} // ok
void ConvertedSnapshot()
{
  int x = 0;
  const long &snapshot = x;
  std::jthread worker([&] { ++x; });
  long copy = snapshot;
} // ok
void SnapshotDuringWrite()
{
  int x = 0;
  std::jthread worker([&] { ++x; });
  const long &snapshot = x;
} // CC010
void DiscardedLvalue()
{
  int x = 0;
  std::jthread worker([&] { ++x; });
  static_cast<void>(x);
} // ok
void BindDuringWrite()
{
  int x = 0;
  std::jthread worker([&] { ++x; });
  int &ref = x;
} // ok
void ReadDuringWrite()
{
  int x = 0;
  std::jthread worker([&] { ++x; });
  int copy = x;
} // CC010
void AtomicInitializer()
{
  int x = 0;
  std::jthread worker([&] { ++x; });
  std::atomic<int> copy{x};
} // CC010
void ClosureInitializer()
{
  int x = 0;
  std::jthread worker([&] { ++x; });
  auto copy = [x] { return x; };
} // CC010
void ClosureAlias()
{
  int x = 0;
  std::jthread worker([&] { ++x; });
  auto alias = [&x] { return x; };
} // ok
void BindingWrite()
{
  Pair p{};
  auto &[x, y] = p;
  std::jthread worker([&] { ++p.x; });
  ++x;
} // CC010
void OtherBinding()
{
  Pair p{};
  auto &[x, y] = p;
  std::jthread worker([&] { ++p.x; });
  ++y;
} // ok
void ParentTls()
{
  int &alias = per_thread;
  std::jthread worker([&] { ++alias; });
  ++alias;
} // CC010
void SingleParameter(int &x)
{
  std::jthread worker([&] { ++x; });
  ++x;
} // CC010
void AliasedParameters(int &p, int &q)
{
  std::jthread worker([&] { ++p; });
  ++q;
} // partial:unresolved data identity
void JoinedParameters(int &p, int &q)
{
  std::jthread worker([&] { ++p; });
  worker.join();
  ++q;
} // ok
void GlobalAlias(int &p)
{
  std::jthread worker([] { ++shared; });
  ++p;
} // partial:unresolved data identity
struct Counter
{
  int count;
  void PossibleSelf(Counter &other)
  {
    std::jthread worker([this] { ++count; });
    ++other.count;
  } // partial:unresolved data identity
};
struct IncrementAtExit
{
  ~IncrementAtExit()
  {
    ++shared;
  }
};
void UnknownDestructor()
{
  std::jthread worker([] { ++shared; });
  IncrementAtExit bump;
} // partial:unmodeled thread destructor
void InitializeOnce()
{
  static int once = ++shared;
}
void StaticInitialization()
{
  std::thread a(InitializeOnce);
  std::thread b(InitializeOnce);
  a.join();
  b.join();
} // partial:dynamic static initialization
void StaticWrites()
{
  auto increment = []
  {
    static int count = 0;
    ++count;
  };
  std::thread a(increment);
  std::thread b(increment);
  a.join();
  b.join();
} // CC010
void LocalTemporary()
{
  int &&value = 0;
  value = 1;
}
void DistinctWorkerTemporaries()
{
  std::jthread a(LocalTemporary);
  std::jthread b(LocalTemporary);
} // ok
void ReadPair(Pair p)
{
  int value = p.x;
}
void WorkerRecordCopy()
{
  Pair p{};
  std::jthread writer([&] { ++p.x; });
  std::jthread reader(ReadPair, p);
} // partial:worker record copy
struct SharedCounter
{
  int x;
  void Run();
  void Separate();
};
SharedCounter counter;
void SharedCounter::Run()
{
  std::jthread worker([this] { ++x; });
  ++counter.x;
} // partial:unresolved data identity
void SharedCounter::Separate()
{
  std::jthread worker([this] { ++x; });
  worker.join();
  ++counter.x;
} // ok
void ReadScalar(int x)
{
  int copy = x;
}
void ScalarWorkerCopy()
{
  int x = 0;
  std::jthread worker([&] { ++x; });
  std::jthread observer(ReadScalar, x);
} // CC010
void JoinedScalarCopy()
{
  int x = 0;
  std::jthread worker([&] { ++x; });
  worker.join();
  std::jthread observer(ReadScalar, x);
} // ok
void SameObject()
{
  std::jthread worker([] { ++counter.x; });
  ++counter.x;
} // CC010
