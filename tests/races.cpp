#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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
} // partial:missing thread definition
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
struct Tally
{
  int count{};
  int other{};
  void Bump()
  {
    ++count;
  }
  void Nested()
  {
    Bump();
  }
  int Read()
  {
    return count;
  }
};
struct Safe
{
  std::mutex m;
  int count = 0;
  void Bump()
  {
    std::lock_guard guard(m);
    ++count;
  }
};
void Assign(int &x, int value)
{
  x = value;
}
void AssignTwice(int &x)
{
  Assign(x, 1);
  Assign(x, 2);
}
void AssignLocked(std::mutex &m, int &x)
{
  std::lock_guard guard(m);
  AssignTwice(x);
}
void HelperOverlap()
{
  int x = 0;
  std::jthread worker([&] { AssignTwice(x); });
  Assign(x, 3);
} // CC010
void HelperJoined()
{
  int x = 0;
  std::jthread worker([&] { AssignTwice(x); });
  worker.join();
  Assign(x, 3);
} // ok
void HelperOtherObject()
{
  int x = 0, y = 0;
  std::jthread worker([&] { AssignTwice(x); });
  AssignTwice(y);
} // ok
void HelperCommonLock()
{
  std::mutex m;
  int x = 0;
  std::jthread worker([&] { AssignLocked(m, x); });
  AssignLocked(m, x);
} // ok
void HelperOtherLock()
{
  std::mutex m, n;
  int x = 0;
  std::jthread worker([&] { AssignLocked(m, x); });
  AssignLocked(n, x);
} // CC010
void HelperCallerLock()
{
  std::mutex m;
  int x = 0;
  std::jthread worker(
      [&]
      {
        std::lock_guard guard(m);
        AssignTwice(x);
      });
  AssignLocked(m, x);
} // ok
std::mutex gate;
void ReleaseAround(int &x)
{
  gate.unlock();
  ++x;
  gate.lock();
}
// The parameter keeps this out of the TSan run, where the lock usually orders both writes.
void HelperReleasesLock(int start)
{
  int x = start;
  std::jthread worker(
      [&]
      {
        gate.lock();
        ReleaseAround(x);
        gate.unlock();
      });
  std::lock_guard guard(gate);
  ++x;
} // CC010
void HelperLocals()
{
  int x = 0;
  std::jthread worker(
      [&]
      {
        int y = 0;
        AssignTwice(y);
      });
  int y = 0;
  AssignTwice(y);
  ++x;
} // ok
void HelperArgumentRead()
{
  int x = 0, y = 0;
  std::jthread worker([&] { ++x; });
  Assign(y, x);
} // CC010
void ReadLocked(const long &value)
{
  std::lock_guard guard(gate);
  long copy = value;
}
void ConvertedBeforeLock()
{
  int x = 0;
  std::jthread worker(
      [&]
      {
        std::lock_guard guard(gate);
        ++x;
      });
  ReadLocked(x);
} // CC010
void CountCalls()
{
  static int calls = 0;
  ++calls;
}
void HelperStatic()
{
  std::jthread worker([] { CountCalls(); });
  CountCalls();
} // CC010
void MethodOverlap()
{
  Tally t;
  std::jthread worker([&] { t.Nested(); });
  int copy = t.Read();
} // CC010
void MethodOtherObject()
{
  Tally t, u;
  std::jthread worker([&] { t.Nested(); });
  int copy = u.Read();
} // ok
void MethodOtherField()
{
  Tally t;
  std::jthread worker([&] { t.Nested(); });
  ++t.other;
} // ok
void MethodPointer()
{
  Tally t;
  Tally *p = &t;
  std::jthread worker([&] { p->Nested(); });
  ++t.count;
} // CC010
void MethodLocked()
{
  Safe s;
  std::jthread worker([&] { s.Bump(); });
  s.Bump();
} // ok
void MethodLockBypassed()
{
  Safe s;
  std::jthread worker([&] { s.Bump(); });
  ++s.count;
} // CC010
void MethodDistinctOwners()
{
  Safe s, t;
  std::jthread worker([&] { s.Bump(); });
  t.Bump();
} // ok
void PointerField()
{
  Tally t;
  Tally *p = &t;
  std::jthread worker([&] { ++p->count; });
  ++t.count;
} // CC010
void PointerOtherField()
{
  Tally t;
  Tally *p = &t;
  std::jthread worker([&] { ++p->count; });
  ++t.other;
} // ok
void AggregateRead()
{
  Tally t;
  std::jthread worker([&] { ++t.other; });
  Tally copy = t;
} // CC010
void AggregateJoined()
{
  Tally t;
  std::jthread worker([&] { ++t.other; });
  worker.join();
  Tally copy = t;
} // ok
void AggregateOtherObject()
{
  Tally t, u;
  std::jthread worker([&] { ++t.other; });
  Tally copy = u;
} // ok
constexpr int kLast = 1;
void ElementOverlap()
{
  int values[2]{};
  std::jthread worker([&] { ++values[kLast]; });
  ++values[1];
} // CC010
void ElementJoined()
{
  int values[2]{};
  std::jthread worker([&] { ++values[1]; });
  worker.join();
  ++values[1];
} // ok
void ElementDistinct()
{
  int values[2]{};
  std::jthread worker([&] { AssignTwice(values[0]); });
  AssignTwice(values[1]);
} // ok
void ElementReference()
{
  int values[2]{};
  int &last = values[1];
  std::jthread worker([&] { ++last; });
  ++values[1];
} // CC010
void ElementOtherReference()
{
  int values[2]{};
  int &last = values[1];
  std::jthread worker([&] { ++last; });
  ++values[0];
} // ok
void ElementParameters(int (&p)[2], int (&q)[2])
{
  std::jthread worker([&] { ++p[0]; });
  ++q[1];
} // ok
void ElementMayAlias(int (&p)[2], int &q)
{
  std::jthread worker([&] { ++p[0]; });
  ++q;
} // partial:unresolved data identity
void ElementUnknown(int i)
{
  int values[2]{};
  std::jthread worker([&] { ++values[i]; });
  ++values[0];
} // partial:unresolved array element
void CastRead()
{
  int x = 0;
  std::jthread worker([&] { ++x; });
  int copy = static_cast<const int &>(x);
} // CC010
void CommaOrder()
{
  int x = 0;
  std::jthread worker([&] { gate.lock(), ++x, gate.unlock(); });
  std::lock_guard guard(gate);
  ++x;
} // ok
struct Linked
{
  int first = 1;
  int second = first;
  void Build()
  {
    std::jthread worker([this] { ++first; });
    Linked local;
  } // partial:unresolved memory access
};
int &shared_name = shared;
void NamedGlobal()
{
  std::jthread worker([] { ++shared_name; });
  ++shared;
} // partial:unresolved data identity
void Forever(int &x)
{
  ++x;
  Forever(x);
}
void RecursiveHelper()
{
  int x = 0;
  std::jthread worker([&] { Forever(x); });
  ++x;
} // partial:recursive thread helper
void HoldGate()
{
  gate.lock();
}
void HelperKeepsLock()
{
  int x = 0;
  std::jthread worker(
      [&]
      {
        HoldGate();
        ++x;
        gate.unlock();
      });
  ++x;
} // partial:unbalanced helper lock
void MaybeWrite(int &x, bool skip)
{
  if (skip)
  {
    return;
  }
  ++x;
}
void HelperBranch()
{
  int x = 0;
  std::jthread worker([&] { MaybeWrite(x, false); });
  ++x;
} // partial:thread control flow
struct Buffer
{
  int size{};
  int data[2]{};
};
void AggregateArrayField()
{
  Buffer b;
  std::jthread worker([&] { ++b.size; });
  Buffer copy = b;
} // partial:unsupported aggregate field
struct Base
{
  int x{};
  virtual void Bump()
  {
    ++x;
  }
};
void VirtualMethod(Base &b)
{
  std::jthread worker([&] { b.Bump(); });
  ++b.x;
} // partial:unresolved helper receiver
void MethodJoined()
{
  Tally t;
  std::jthread worker([&] { t.Nested(); });
  worker.join();
  t.Nested();
} // ok
void FieldReference()
{
  Tally t;
  int &count = t.count;
  std::jthread worker([&] { ++count; });
  t.Bump();
} // CC010
void FieldOtherReference()
{
  Tally t;
  int &other = t.other;
  std::jthread worker([&] { ++other; });
  t.Bump();
} // ok
void ElementBinding()
{
  int values[2]{};
  auto &[first, last] = values;
  std::jthread worker([&] { ++values[1]; });
  AssignTwice(last);
} // CC010
void WorkerCopy()
{
  int x = 0;
  std::jthread worker(
      [x]
      {
        int y = 0;
        Assign(y, x);
      });
  AssignTwice(x);
} // ok
void Store(int *slot, int value)
{
  *slot = value;
}
void Forward(int *slot)
{
  Store(slot, 1);
}
void PointerArgument()
{
  int x = 0;
  std::jthread worker([&] { Forward(&x); });
  Store(&x, 2);
} // CC010
void PointerArgumentJoined()
{
  int x = 0;
  std::jthread worker([&] { Forward(&x); });
  worker.join();
  Store(&x, 2);
} // ok
void PointerArgumentOther()
{
  int x = 0, y = 0;
  std::jthread worker([&] { Forward(&x); });
  Forward(&y);
} // ok
void PointerArgumentElement()
{
  int values[2]{};
  int *last = &values[1];
  std::jthread worker([&] { Forward(last); });
  Store(&values[0], 2);
} // ok
void PointerArgumentUnknown(int *slot)
{
  int x = 0;
  std::jthread worker([&] { ++x; });
  Store(slot, 2);
} // partial:unresolved helper argument
class Dial
{
public:
  void Set(int value)
  {
    level_ = value;
  }
  int Level() const
  {
    return level_;
  }
  int Limit() const
  {
    return limit_;
  }

private:
  int level_ = 1;
  int limit_ = 9;
};
void PrivateField()
{
  Dial dial;
  std::jthread worker([&] { dial.Set(2); });
  int level = dial.Level();
} // CC010
void PrivateOtherField()
{
  Dial dial;
  std::jthread worker([&] { dial.Set(2); });
  int limit = dial.Limit();
} // ok
void PrivateFieldCopy()
{
  Dial dial;
  std::jthread worker([&] { dial.Set(2); });
  Dial copy = dial;
} // CC010
// Clang does not capture a reference with a constant initializer.
void UncapturedReference()
{
  int &alias = shared;
  std::jthread worker([&] { ++alias; });
  ++shared;
} // CC010
void UncapturedReferenceHelper()
{
  int &alias = shared;
  std::jthread worker([&] { AssignTwice(alias); });
  AssignTwice(alias);
} // CC010
Tally tallies;
void UncapturedReferenceMethod()
{
  Tally &alias = tallies;
  std::jthread worker([&] { alias.Bump(); });
  alias.Bump();
} // CC010
void UncapturedReferenceField()
{
  int &alias = tallies.count;
  std::jthread worker([&] { ++alias; });
  ++tallies.count;
} // CC010
void UncapturedReferenceOtherField()
{
  int &alias = tallies.count;
  std::jthread worker([&] { ++alias; });
  ++tallies.other;
} // ok
int shared_values[2];
void UncapturedReferenceElement()
{
  int &alias = shared_values[0];
  std::jthread worker([&] { ++alias; });
  ++shared_values[0];
} // CC010
void UncapturedReferenceArray()
{
  int (&alias)[2] = shared_values;
  std::jthread worker([&] { ++alias[0]; });
  ++shared_values[1];
} // ok
void ReferenceCopy()
{
  int x = 0;
  int &alias = x;
  std::jthread worker([alias] { int copy = alias; });
  ++x;
} // ok
void TemporaryShared()
{
  int &&value = 0;
  std::jthread worker([&] { ++value; });
  ++value;
} // CC010
thread_local int &thread_name = shared;
void ThreadLocalReference()
{
  std::jthread worker([] { ++thread_name; });
  ++shared;
} // partial:unresolved memory access
void WriteExtern()
{
  extern int &shared_name;
  ++shared_name;
}
void ExternReferenceHelper()
{
  std::jthread worker([] { WriteExtern(); });
  ++shared;
} // partial:unresolved data identity
void ExternReference()
{
  extern int &shared_name;
  std::jthread worker([] { ++shared_name; });
  worker.join();
  ++shared_name;
} // ok
struct Part
{
  int value;
  void Bump()
  {
    ++value;
  }
};
struct Left : Part
{
};
struct Right : Part
{
};
struct Both : Left, Right
{
  void Run()
  {
    std::jthread worker([this] { Left::Bump(); });
    Right::Bump();
  } // partial:unresolved helper receiver
};
void InheritedField()
{
  Left part{};
  std::jthread worker([&] { ++part.value; });
  part.Bump();
} // CC010
void RepeatedBase()
{
  Both both{};
  std::jthread worker([&] { both.Left::value = 1; });
  both.Right::value = 2;
} // partial:unresolved memory access
void RepeatedBaseHelper()
{
  Both both{};
  std::jthread worker([&] { AssignTwice(both.Left::value); });
  AssignTwice(both.Right::value);
} // partial:unresolved helper argument
void RepeatedBaseReference()
{
  Both both{};
  Left &left = both;
  Right &right = both;
  std::jthread worker([&] { ++left.value; });
  ++right.value;
} // partial:unresolved memory access
struct Snapshot
{
  int value = shared;
};
void InitializerReadsGlobal()
{
  std::jthread worker([] { ++shared; });
  Snapshot copy;
} // CC010
void InitializerAfterJoin()
{
  std::jthread worker([] { ++shared; });
  worker.join();
  Snapshot copy;
} // ok
void BumpTally(Tally &tally)
{
  tally.Bump();
}
void WorkersShareHelper()
{
  Tally t;
  std::jthread first([&] { BumpTally(t); });
  std::jthread second([&] { BumpTally(t); });
} // CC010
void WorkersSplitHelper()
{
  Tally t, u;
  std::jthread first([&] { BumpTally(t); });
  std::jthread second([&] { BumpTally(u); });
} // ok
void WorkersInSequence()
{
  Tally t;
  {
    std::jthread first([&] { BumpTally(t); });
  }
  std::jthread second([&] { BumpTally(t); });
} // ok
void WorkerFunctionCallsHelper()
{
  int x = 0;
  std::jthread worker(AssignTwice, std::ref(x));
  int copy = x;
} // CC010
void WorkerFunctionOtherObject()
{
  int x = 0, y = 0;
  std::jthread worker(AssignTwice, std::ref(x));
  AssignTwice(y);
} // ok
void ReadBoth(const int &a, const int &b)
{
  int sum = a + b;
}
void HelperReadsOnly()
{
  int x = 0;
  std::jthread worker([&] { ReadBoth(x, x); });
  ReadBoth(x, 1);
} // ok
void HelperReadsWritten()
{
  int x = 0, y = 0;
  std::jthread worker([&] { ReadBoth(y, x); });
  ++x;
} // CC010
void PointerToField()
{
  Tally t;
  int *count = &t.count;
  std::jthread worker([&] { Store(count, 1); });
  t.Bump();
} // CC010
void PointerToOtherField()
{
  Tally t;
  int *other = &t.other;
  std::jthread worker([&] { Store(other, 1); });
  t.Bump();
} // ok
void ListInitializerReadsGlobal()
{
  std::jthread worker([] { ++shared; });
  Snapshot copy{};
} // CC010
void LocalClassReference()
{
  int &alias = shared;
  struct Writer
  {
    int unused{};
    void Run()
    {
      ++alias;
    }
  };
  Writer writer;
  std::jthread worker([&] { writer.Run(); });
  ++shared;
} // partial:unresolved memory access
void LockedFieldReference()
{
  Safe s;
  int &count = s.count;
  std::jthread worker([&] { s.Bump(); });
  std::lock_guard guard(s.m);
  ++count;
} // ok
void WorkersShareLockedObject()
{
  Safe s;
  std::jthread first([&] { s.Bump(); });
  std::jthread second([&] { s.Bump(); });
  first.join();
  second.join();
  int copy = s.count;
} // ok
void CopyBesideReference()
{
  int x = 0;
  int &alias = x;
  std::jthread worker([x, &alias] { alias = x + 1; });
  ++x;
} // CC010
void CopyBesideReferenceHelper()
{
  int x = 0;
  int &alias = x;
  std::jthread worker([=, &alias] { Assign(alias, x); });
  ++x;
} // CC010
void ReferenceToCopy()
{
  int x = 0;
  std::jthread worker(
      [x]() mutable
      {
        int &own = x;
        AssignTwice(own);
      });
  ++x;
} // ok
// A by-copy capture of this reference still names the global inside the worker.
void CopiedGlobalReference()
{
  int &alias = shared;
  std::jthread worker([alias] { int copy = alias; });
  ++shared;
} // CC010
void CopiedGlobalReferenceHelper()
{
  int &alias = shared;
  std::jthread worker([alias] { ReadBoth(alias, 1); });
  ++shared;
} // CC010
void InitCaptureOfReference()
{
  int &alias = shared;
  std::jthread worker([copy = alias] { ReadBoth(copy, 1); });
  ++shared;
} // ok
void ReferenceToWorkerLocal()
{
  int x = 0;
  std::jthread worker(
      [&]
      {
        int y = 0;
        int &own = y;
        ++own;
        ++x;
      });
  ++x;
} // CC010
void ReferenceToWorkerLocalSafe()
{
  int x = 0;
  std::jthread worker(
      [&]
      {
        int y = 0;
        const int &own = y;
        ReadBoth(own, y);
      });
  ++x;
} // ok
void BumpValue(int value)
{
  int &own = value;
  ++own;
  ++shared;
}
void ReferenceToWorkerParameter()
{
  std::jthread worker(BumpValue, 1);
  ++shared;
} // CC010
void ReferenceToHelperParameter()
{
  std::jthread worker([] { BumpValue(1); });
  worker.join();
  BumpValue(2);
} // ok
struct Progress
{
  int done{};
  int pending{};
};
void SharedCopyRace()
{
  auto state = std::make_shared<Progress>();
  auto alias = state;
  std::jthread worker([&] { ++alias->done; });
  ++state->done;
} // CC010
void SeparateManagedFields()
{
  auto state = std::make_shared<Progress>();
  auto alias = state;
  std::jthread worker([&] { ++alias->done; });
  ++state->pending;
} // ok
void SharedCaptureRace()
{
  auto state = std::make_shared<int>(1);
  std::jthread worker([state] { ++*state; });
  ++*state;
} // CC010
void SharedCaptureJoined()
{
  auto state = std::make_shared<int>(1);
  std::jthread worker([copy = state] { ++*copy; });
  worker.join();
  ++*state;
} // ok
void SharedGuard()
{
  auto state = std::make_shared<int>(1);
  std::mutex mutex;
  std::jthread worker(
      [state, &mutex]
      {
        std::lock_guard lock(mutex);
        ++*state;
      });
  std::lock_guard lock(mutex);
  ++*state;
} // ok
void DifferentAllocations()
{
  auto first = std::make_shared<int>(1);
  auto second = std::make_shared<int>(1);
  std::jthread worker([&] { ++*first; });
  ++*second;
} // ok
void UniqueBorrowRace()
{
  auto state = std::make_unique<Progress>();
  auto *raw = state.get();
  std::jthread worker([raw] { ++raw->done; });
  ++state->done;
} // CC010
void UniqueBorrowJoined()
{
  auto state = std::make_unique<Progress>();
  auto *raw = state.get();
  std::jthread worker([raw] { ++raw->done; });
  worker.join();
  ++state->done;
} // ok
void CopiedHandleNotCopiedValue()
{
  auto state = std::make_shared<int>(1);
  auto &value = *state;
  std::jthread worker([copy = state] { ++*copy; });
  ++value;
} // CC010
void ResetDuringWorker()
{
  auto state = std::make_shared<int>(1);
  std::jthread worker([&] { ++*state; });
  state.reset();
} // partial:unknown synchronization
void ReplaceDuringWorker()
{
  auto state = std::make_unique<int>();
  std::jthread worker([&] { ++*state; });
  state = std::make_unique<int>();
} // partial:unsupported thread effect
void UnknownAllocation(std::shared_ptr<int> p_state)
{
  std::jthread worker([&] { ++*p_state; });
  ++*p_state;
} // partial:unresolved memory access
void AliasConstructor()
{
  auto state = std::make_shared<Progress>();
  std::shared_ptr<int> alias(state, &state->done);
  std::jthread worker([&] { ++*alias; });
  ++state->done;
} // partial:unresolved smart pointer
struct CustomAccess
{
  int value{}, other{};
  int *modify()
  {
    ++other;
    return &value;
  }
  int *get()
  {
    return &value;
  }
  int &operator*()
  {
    return value;
  }
};
void UserDefinedGet()
{
  auto owner = std::make_shared<CustomAccess>();
  auto &object = *owner;
  auto *raw = object.get();
  std::jthread worker([&] { ++*raw; });
  ++owner->value;
} // CC010
void UserDefinedStar()
{
  auto owner = std::make_shared<CustomAccess>();
  auto &object = *owner;
  std::jthread worker([&] { ++*object; });
  ++owner->value;
} // CC010
void AccessorDifferentField()
{
  auto owner = std::make_shared<CustomAccess>();
  auto &object = *owner;
  auto *raw = object.get();
  std::jthread worker([&] { ++*raw; });
  ++owner->other;
} // ok
void AccessorJoined()
{
  auto owner = std::make_shared<CustomAccess>();
  auto &object = *owner;
  std::jthread worker([&] { ++*object; });
  worker.join();
  ++owner->value;
} // ok
void AccessorWithEffects()
{
  auto owner = std::make_shared<CustomAccess>();
  auto &object = *owner;
  std::jthread worker([&] { ++owner->other; });
  auto *raw = object.modify();
  ++*raw;
} // partial:unsupported helper result
void EnabledWorker()
{
  int x{};
  bool ready = true;
  std::jthread worker(
      [&]
      {
        if (ready)
        {
          ++x;
        }
      });
  ++x;
} // CC010
void DisabledWorker()
{
  int x{};
  bool ready = false;
  std::jthread worker(
      [&]
      {
        if (ready)
        {
          ++x;
        }
      });
  ++x;
} // ok
void JoinedBranch()
{
  int x{};
  bool ready = true;
  std::jthread worker(
      [&]
      {
        if (ready)
        {
          ++x;
        }
      });
  worker.join();
  ++x;
} // ok
void ElseWorker()
{
  int x{}, y{};
  std::jthread worker(
      [&]
      {
        if (false)
        {
          ++y;
        }
        else
        {
          ++x;
        }
      });
  ++x;
} // CC010
void SkippedArm()
{
  int x{}, y{};
  std::jthread worker(
      [&]
      {
        if (false)
        {
          ++y;
        }
        else
        {
          ++x;
        }
      });
  ++y;
} // ok
void FlagChanged()
{
  int x{};
  bool ready = false;
  ready = true;
  std::jthread worker(
      [&]
      {
        if (ready)
        {
          ++x;
        }
      });
  ++x;
} // partial:thread control flow
void CountedWorker()
{
  int x{};
  std::jthread worker(
      [&]
      {
        for (int i = 0; i < 2; ++i)
        {
          ++x;
        }
      });
  ++x;
} // CC010
void EmptyLoop()
{
  int x{};
  std::jthread worker(
      [&]
      {
        for (int i = 2; i < 2; ++i)
        {
          ++x;
        }
      });
  ++x;
} // ok
void LaterIteration()
{
  int values[3]{};
  std::jthread worker(
      [&]
      {
        for (int i = 0; i < 2; ++i)
        {
          ++values[i];
        }
      });
  ++values[1];
} // CC010
void OutsideIterations()
{
  int values[3]{};
  std::jthread worker(
      [&]
      {
        for (int i = 0; i < 2; ++i)
        {
          ++values[i];
        }
      });
  ++values[2];
} // ok
void GuardedIterations()
{
  int x{};
  std::mutex mutex;
  std::jthread worker(
      [&]
      {
        for (int i = 0; i < 2; ++i)
        {
          std::lock_guard lock(mutex);
          ++x;
        }
      });
  std::lock_guard lock(mutex);
  ++x;
} // ok
void MutatedCounter()
{
  int x{};
  std::jthread worker(
      [&]
      {
        for (int i = 0; i < 4; ++i)
        {
          ++i;
          ++x;
        }
      });
  ++x;
} // partial:thread control flow
void ChangedAfterLaunch()
{
  int x{};
  bool ready = false;
  std::jthread worker(
      [&]
      {
        if (ready)
        {
          ++x;
        }
      });
  ready = true;
  ++x;
} // partial:thread control flow
void JoinedIterations()
{
  int x{};
  std::jthread worker(
      [&]
      {
        for (int i = 1; i < 3; i++)
        {
          ++x;
        }
      });
  worker.join();
  ++x;
} // ok
void OffsetIterations()
{
  int values[3]{};
  std::jthread worker(
      [&]
      {
        for (int i = 1; i < 3; i++)
        {
          ++values[i];
        }
      });
  ++values[0];
} // ok
void ParentIterations()
{
  int values[3]{};
  std::jthread worker([&] { ++values[2]; });
  for (int i = 1; i < 3; ++i)
  {
    ++values[i];
  }
} // CC010
void OverBudgetLoop()
{
  int x{};
  std::jthread worker(
      [&]
      {
        for (int i = 0; i < 65; ++i)
        {
          ++x;
        }
      });
  ++x;
} // partial:thread control flow
void ArrayElementAlias()
{
  std::array<int, 3> items{};
  auto &alias = items[1];
  std::jthread worker([&] { ++alias; });
  ++items[1];
} // CC010
void SeparateArrayElements()
{
  std::array<int, 3> items{};
  auto &alias = items[1];
  std::jthread worker([&] { ++alias; });
  ++items[2];
} // ok
void JoinedArrayRead()
{
  std::array<int, 3> items{};
  std::jthread worker([&] { ++items[0]; });
  worker.join();
  int seen = items[0];
} // ok
void IteratedArray()
{
  std::array<int, 3> items{};
  std::jthread worker(
      [&]
      {
        for (int i = 1; i < 3; ++i)
        {
          ++items[i];
        }
      });
  ++items[2];
} // CC010
void UnknownArrayPosition(int p_index)
{
  std::array<int, 3> items{};
  std::jthread worker([&] { ++items[p_index]; });
  ++items[0];
} // partial:unresolved array element
void VectorElementRace()
{
  std::vector<int> values(2);
  std::jthread worker([&] { ++values[1]; });
  int seen = values[1];
} // CC010
void VectorElementAlias()
{
  std::vector<long> values(3, 4);
  auto *second = &values[1];
  std::jthread worker([second] { ++*second; });
  ++values[1];
} // CC010
void VectorElementJoined()
{
  std::vector<int> values(2);
  std::jthread worker([&] { ++values[1]; });
  worker.join();
  ++values[1];
} // ok
void VectorElementGuard()
{
  std::vector<int> values(2);
  std::mutex mutex;
  std::jthread worker(
      [&]
      {
        std::lock_guard guard(mutex);
        ++values[0];
      });
  std::lock_guard guard(mutex);
  ++values[0];
} // ok
void DistinctVectors()
{
  std::vector<int> first(2), second(2);
  std::jthread worker([&] { ++first[0]; });
  ++second[0];
} // ok
void PackedVector()
{
  std::vector<bool> bits(8);
  std::jthread worker([&] { bits[1] = true; });
  bits[2] = true;
} // partial:unsupported thread container
void ChangingVector()
{
  std::vector<int> values(2);
  std::jthread worker([&] { ++values[1]; });
  values.resize(5);
} // partial:unknown synchronization
struct CounterCell
{
  int count{};
  void Increment()
  {
    ++count;
  }
};
struct Counters
{
  CounterCell active;
  CounterCell retired;
  void Update()
  {
    active.Increment();
  }
};
void NestedCounterRace()
{
  Counters counters;
  std::jthread worker([&] { counters.Update(); });
  ++counters.active.count;
} // CC010
void NestedCounterSiblings()
{
  Counters counters;
  std::jthread worker([&] { counters.Update(); });
  ++counters.retired.count;
} // ok
void NestedCounterAlias()
{
  Counters counters;
  auto &target = counters.active;
  std::jthread worker([&] { target.Increment(); });
  counters.active.Increment();
} // CC010
void NestedCounterJoined()
{
  Counters counters;
  std::jthread worker([&] { counters.Update(); });
  worker.join();
  ++counters.active.count;
} // ok
struct LockedCounter
{
  std::mutex mutex;
  int count{};
  void Increase()
  {
    std::lock_guard guard(mutex);
    ++count;
  }
};
struct CounterPair
{
  LockedCounter left;
  LockedCounter right;
};
void NestedSameLock()
{
  CounterPair pair;
  std::jthread worker([&] { pair.left.Increase(); });
  std::lock_guard guard(pair.left.mutex);
  ++pair.left.count;
} // ok
void NestedDifferentLocks()
{
  CounterPair pair;
  std::jthread worker([&] { pair.left.Increase(); });
  std::lock_guard guard(pair.right.mutex);
  ++pair.left.count;
} // CC010
int &SequenceNumber()
{
  static int sequence = 0;
  return sequence;
}
void StaticReferenceRace()
{
  std::jthread worker([] { ++SequenceNumber(); });
  int seen = SequenceNumber();
} // CC010
void StaticReferenceJoined()
{
  std::jthread worker([] { ++SequenceNumber(); });
  worker.join();
  int seen = SequenceNumber();
} // ok
struct Instrumented
{
  std::atomic<int> hits{0};
  int value{};
};
void UnprotectedWithRelaxedCounter()
{
  Instrumented data;
  std::jthread worker(
      [&]
      {
        data.hits.fetch_add(1, std::memory_order_relaxed);
        ++data.value;
      });
  ++data.value;
} // CC010
void OnlyRelaxedCounterShared()
{
  Instrumented data;
  std::jthread worker(
      [&]
      {
        data.hits.fetch_add(1, std::memory_order_relaxed);
        ++data.value;
      });
  data.hits.fetch_add(1, std::memory_order_relaxed);
} // ok
void RelaxedArgumentRead()
{
  int input{};
  std::atomic<int> hits{0};
  std::jthread worker([&] { hits.fetch_add(input, std::memory_order_relaxed); });
  ++input;
} // CC010
void SynchronizingCounter()
{
  int input{};
  std::atomic<int> hits{0};
  std::jthread worker(
      [&]
      {
        hits.fetch_add(1, std::memory_order_release);
        ++input;
      });
  ++input;
} // partial:mixed atomic synchronization
void FillWhileReading()
{
  std::vector<int> data(3);
  std::jthread worker(
      [&]
      {
        for (std::size_t i = 0; i < data.size(); ++i)
        {
          data[i] = static_cast<int>(i);
        }
      });
  int value = data[2];
} // CC010
void ReadByValueDuringWrite()
{
  std::vector<int> data(3);
  std::jthread worker([&] { ++data[2]; });
  int total{};
  for (const auto value : data)
  {
    total += value;
  }
} // CC010
void WriteThroughIteration()
{
  std::array<int, 3> data{};
  std::jthread worker(
      [&]
      {
        for (auto &value : data)
        {
          ++value;
        }
      });
  int value = data[1];
} // CC010
void CopyAndRead()
{
  std::vector<int> data(2);
  std::jthread worker(
      [&]
      {
        for (auto value : data)
        {
          ++value;
        }
      });
  int first = data[0];
} // ok
void LockDuringIteration()
{
  std::vector<int> data(2);
  std::mutex mutex;
  std::jthread worker(
      [&]
      {
        for (auto &value : data)
        {
          std::lock_guard held(mutex);
          ++value;
        }
      });
  std::lock_guard held(mutex);
  int first = data[0];
} // ok
void GuardAfterCopy()
{
  std::vector<int> data(2);
  std::mutex mutex;
  std::jthread worker(
      [&]
      {
        for (auto value : data)
        {
          std::lock_guard held(mutex);
          ++value;
        }
      });
  std::lock_guard held(mutex);
  ++data[0];
} // CC010
void OverBudgetRange()
{
  std::vector<int> data(65);
  std::jthread worker(
      [&]
      {
        for (auto &value : data)
        {
          ++value;
        }
      });
  ++data[0];
} // partial:thread control flow
void SharedCondition()
{
  int value{}, warnings{};
  const int limit = 4;
  std::jthread worker(
      [&]
      {
        if (limit > 1)
        {
          value = limit;
        }
      });
  if (value < limit)
  {
    ++warnings;
  }
} // CC010
void JoinedCondition()
{
  int value{}, warnings{};
  std::jthread worker([&] { ++value; });
  worker.join();
  if (value < 4)
  {
    ++warnings;
  }
} // ok
void SkippedComparison()
{
  int value{};
  const int limit = 4;
  std::jthread worker(
      [&]
      {
        if (limit > 4)
        {
          ++value;
        }
      });
  ++value;
} // ok
void ConditionalConflict(int p_count)
{
  int value{};
  std::jthread worker(
      [&]
      {
        if (p_count > 1)
        {
          ++value;
        }
      });
  ++value;
} // partial:thread control flow
void InsertAndSize()
{
  std::map<std::string, int> counts;
  counts["existing"] = 2;
  std::jthread worker([&] { counts["new"] = 3; });
  auto n = counts.size();
} // CC010
void UpdateAndSize()
{
  std::map<std::string, int> counts;
  counts["existing"] = 2;
  std::jthread worker([&] { counts["existing"] = 3; });
  auto n = counts.size();
} // ok
void LockedInsertAndSize()
{
  std::map<std::string, int> counts;
  std::mutex mutex;
  std::jthread worker(
      [&]
      {
        std::lock_guard lock(mutex);
        counts["new"] = 3;
      });
  std::lock_guard lock(mutex);
  auto n = counts.size();
} // ok
void MapElementRace()
{
  std::map<std::string, int> counts;
  counts["a"] = 1;
  std::jthread worker([&] { ++counts["a"]; });
  ++counts["a"];
} // CC010
void MapDistinctElements()
{
  std::map<std::string, int> counts;
  counts["a"] = 1;
  counts["b"] = 1;
  std::jthread worker([&] { ++counts["a"]; });
  ++counts["b"];
} // ok
void MapUnknownKey(const std::string &p_key)
{
  std::map<std::string, int> counts;
  std::jthread worker([&] { ++counts[p_key]; });
  auto n = counts.size();
} // partial:unknown map key
void MapWorkerReadsBeforeLock()
{
  std::map<std::string, int> counts;
  std::mutex mutex;
  std::jthread worker(
      [&]
      {
        auto n = counts.size();
        std::lock_guard lock(mutex);
        ++counts["x"];
      });
  std::lock_guard lock(mutex);
  ++counts["x"];
} // CC010
void MapParentReadsAfterLock()
{
  std::map<std::string, int> counts;
  std::mutex mutex;
  std::jthread worker(
      [&]
      {
        std::lock_guard lock(mutex);
        ++counts["x"];
      });
  {
    std::lock_guard lock(mutex);
    ++counts["x"];
  }
  auto n = counts.size();
} // ok
void MapAfterJoin()
{
  std::map<std::string, int> counts;
  std::mutex mutex;
  std::jthread worker(
      [&]
      {
        std::lock_guard lock(mutex);
        ++counts["x"];
      });
  worker.join();
  std::lock_guard lock(mutex);
  ++counts["x"];
  auto n = counts.size();
} // ok
std::atomic<int> counters[2]{};
void RelaxedReceiverRead()
{
  int index{};
  std::jthread worker([&] { counters[index].fetch_add(1, std::memory_order_relaxed); });
  index = 1;
} // CC010
void RelaxedReceiverJoined()
{
  int index{};
  std::jthread worker([&] { counters[index].fetch_add(1, std::memory_order_relaxed); });
  worker.join();
  index = 1;
} // ok
void UnorderedInsertionAndSize()
{
  std::map<std::string, int> counts;
  std::mutex a, b;
  b.lock();
  std::jthread first(
      [&]
      {
        std::scoped_lock lock(a, b);
        ++counts["x"];
      });
  std::jthread second(
      [&]
      {
        std::lock_guard lock(a);
        ++counts["x"];
      });
  auto n = counts.size();
  b.unlock();
} // CC010
void JoinedMapLookup()
{
  std::map<std::string, int> counts;
  std::mutex mutex;
  std::jthread first(
      [&]
      {
        std::lock_guard lock(mutex);
        ++counts["x"];
      });
  std::jthread second(
      [&]
      {
        std::lock_guard lock(mutex);
        ++counts["x"];
      });
  second.join();
  auto n = counts.size();
} // ok
void LookupBeforeReaderLaunch()
{
  std::map<std::string, int> counts;
  std::mutex mutex;
  std::jthread first(
      [&]
      {
        std::lock_guard lock(mutex);
        ++counts["x"];
      });
  {
    std::lock_guard lock(mutex);
    ++counts["x"];
  }
  std::jthread reader([&] { auto n = counts.size(); });
} // ok
int Touch(std::map<std::string, int> &p_counts, std::mutex &p_mutex)
{
  std::lock_guard lock(p_mutex);
  ++p_counts["x"];
  return 0;
}
std::size_t SizeBeforeLookup()
{
  std::map<std::string, int> counts;
  std::mutex mutex;
  std::jthread worker([&] { Touch(counts, mutex); });
  return counts.size() << Touch(counts, mutex);
} // CC010
int SizeAfterLookup()
{
  std::map<std::string, int> counts;
  std::mutex mutex;
  std::jthread worker([&] { Touch(counts, mutex); });
  return Touch(counts, mutex) >> counts.size();
} // ok
std::size_t UnorderedLookup()
{
  std::map<std::string, int> counts;
  std::mutex mutex;
  std::jthread worker([&] { Touch(counts, mutex); });
  return counts.size() + Touch(counts, mutex);
} // partial:unordered map evaluation
std::size_t Combine(int p_offset, std::size_t p_size)
{
  return p_size + p_offset;
}
std::size_t UnorderedArguments()
{
  std::map<std::string, int> counts;
  std::mutex mutex;
  std::jthread worker([&] { Touch(counts, mutex); });
  return Combine(Touch(counts, mutex), counts.size());
} // partial:unordered map evaluation
void UnorderedWorkerArguments()
{
  std::map<std::string, int> counts;
  std::mutex mutex;
  std::jthread worker([&] { Touch(counts, mutex); });
  std::jthread reader(Combine, Touch(counts, mutex), counts.size());
} // partial:unordered map evaluation
void OrderedWorkerArguments()
{
  std::map<std::string, int> counts;
  std::mutex mutex;
  std::jthread worker([&] { Touch(counts, mutex); });
  std::jthread reader{Combine, Touch(counts, mutex), counts.size()};
} // ok
