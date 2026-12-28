#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <vector>
void Observe(int);
void ScalarLeak()
{
  int *p = new int{1};
  Observe(*p);
} // partial:external scalar call+CC006
void ScalarSafe()
{
  int *p = new int{1};
  Observe(*p);
  delete p;
} // partial:external scalar call
void CountedLoop()
{
  auto *p = new int[100];
  for (int i = 0; i < 100; ++i)
  {
    p[i] = i;
  }
  delete[] p;
  p[0] = 1;
} // CC001
void LongLoop()
{
  auto *p = new int[200];
  for (int i = 0; i < 200; ++i)
  {
    p[i] = i;
  }
  delete[] p;
} // skipped:loop or control-flow limit
void ReallocateBytes()
{
  auto *p = static_cast<int *>(std::realloc(nullptr, 100 * sizeof(int)));
  if (!p)
  {
    std::exit(1);
  }
  delete[] p;
} // CC005
void CorrectBytes()
{
  auto *p = static_cast<int *>(std::realloc(nullptr, sizeof(int) * 100));
  if (!p)
  {
    std::exit(1);
  }
  std::free(p);
} // ok
void StackFree()
{
  void *p = __builtin_alloca(12);
  std::free(p);
} // CC004
void *StackReturn()
{
  return __builtin_alloca(16);
} // CC002
int StackLive()
{
  int *p;
  {
    p = static_cast<int *>(__builtin_alloca(sizeof(int)));
    *p = 42;
  }
  return *p;
} // ok
void Duplicate()
{
  auto p = strdup("value");
  delete[] p;
} // CC005
void DuplicateSafe()
{
  std::free(strdup("value"));
} // ok
int LambdaRead()
{
  auto p = std::make_unique<int>(5);
  auto r = p.get();
  auto read = [r]() { return *r; };
  p.reset();
  return read();
} // CC001
int LambdaRetains()
{
  auto p = std::make_shared<int>(5);
  auto r = p.get();
  auto read = [p, r]() { return *r; };
  p.reset();
  return read();
} // ok
int LambdaReference()
{
  auto p = std::make_unique<int>(5);
  auto r = p.get();
  auto drop = [&p]() { p.reset(); };
  drop();
  return *r;
} // CC001
int LambdaImmediate()
{
  auto p = std::make_unique<int>(5);
  return [](int *r) { return *r; }(p.get());
} // ok
auto EscapeLambda(int *p)
{
  return [p]() { return *p; };
} // skipped:escaping closure
struct Wrapper
{
  int *ptr;
  explicit Wrapper(int *p) : ptr(p)
  {
  } // ok
  ~Wrapper()
  {
    delete ptr;
  } // ok
};
void WrapperSafe()
{
  Wrapper value(new int(42));
} // ok
int WrapperStale()
{
  int *p = new int(42);
  {
    Wrapper value(p);
  }
  return *p;
} // CC001
struct Plain
{
  int *ptr;
  explicit Plain(int *p) : ptr(p)
  {
  } // ok
};
void WrapperLeak()
{
  Plain value(new int(42));
} // CC006
struct Box
{
  std::unique_ptr<int> owner;
  void Clear(bool clear = true)
  {
    if (clear)
    {
      owner.reset();
    }
  } // ok
};
int MethodReset()
{
  Box b;
  b.owner = std::make_unique<int>(4);
  int *p = b.owner.get();
  b.Clear();
  return *p;
} // CC001
int MethodKeeps()
{
  Box b;
  b.owner = std::make_unique<int>(4);
  int *p = b.owner.get();
  b.Clear(false);
  return *p;
} // ok
int *Fill(Box &box)
{
  box.owner = std::make_unique<int>(5);
  return box.owner.get();
} // ok
int PassedReference()
{
  Box b;
  int *p = Fill(b);
  b.owner.reset();
  return *p;
} // CC001
int CaptureAddress()
{
  const int *p;
  int n = 3;
  {
    auto f = [n]() { return &n; };
    p = f();
  }
  return *p;
} // CC001
int ReferenceAddress()
{
  const int *p;
  int n = 3;
  {
    auto f = [&n]() { return &n; };
    p = f();
  }
  return *p;
} // ok
int CaptureTemporary()
{
  int n = 3;
  auto p = [n]() { return &n; }();
  return *p;
} // CC001
int MoveCapture()
{
  auto p = std::make_unique<int>(3);
  auto r = p.get();
  {
    auto f = [q = std::move(p)]() { return *q; };
    f();
  }
  return *r;
} // CC001
void SaveHandle(std::uintptr_t);
void CastThroughLocal()
{
  int *p = new int{5};
  auto handle = reinterpret_cast<std::uintptr_t>(p);
  SaveHandle(handle);
} // skipped:pointer converted to integer
struct DelegatingWrapper
{
  int *ptr;
  explicit DelegatingWrapper(int *p) : ptr(p)
  {
  } // ok
  void Clear()
  {
    delete ptr;
    ptr = nullptr;
  } // ok
  ~DelegatingWrapper()
  {
    Clear();
  } // ok
};
int DelegatedCleanup()
{
  int *p = new int(3);
  {
    DelegatingWrapper w(p);
  }
  return *p;
} // CC001
int PointerReceiver()
{
  auto *box = new Box{};
  box->owner = std::make_unique<int>(1);
  auto *p = box->owner.get();
  box->Clear();
  int n = *p;
  delete box;
  return n;
} // CC001
struct RawHolder
{
  int *ptr;
  void Set(int *p)
  {
    ptr = p;
  } // ok
};
void SetPtr(RawHolder &out, int *p)
{
  out.ptr = p;
} // ok
void StaticThroughMethod()
{
  static RawHolder h;
  h.Set(new int(1));
} // ok
void StaticThroughHelper()
{
  static RawHolder h;
  SetPtr(h, new int(1));
} // ok
struct Node
{
  Node *next;
  int *data;
};
void NestedStore(Node &out)
{
  out.next = new Node{nullptr, new int(1)};
} // ok
Node *ReturnCycle()
{
  auto *p = new Node{nullptr, new int(1)};
  p->next = p;
  return p;
} // ok
void LostChild()
{
  auto *p = new Node{nullptr, new int(1)};
  delete p;
} // CC006
struct OwnerBox
{
  std::unique_ptr<int> owner;
  std::unique_ptr<int> &Owner()
  {
    return owner;
  } // ok
};
int RefReturnReset()
{
  OwnerBox b;
  int *q = new int(5);
  b.Owner().reset(q);
  return *q;
} // ok
int RefReturnStale()
{
  OwnerBox b;
  int *q = new int(5);
  b.Owner().reset(q);
  b.owner.reset();
  return *q;
} // CC001
int LambdaOwnerReference()
{
  std::unique_ptr<int> owner;
  int *q = new int(5);
  [&owner]() -> std::unique_ptr<int> & { return owner; }().reset(q);
  return *q;
} // ok
int LambdaOwnerMutation()
{
  auto owner = std::make_shared<int>(5);
  int *q = owner.get();
  auto get = [&owner]() -> std::shared_ptr<int> & { return owner; };
  get().reset();
  return *q;
} // CC001
int CaptureRefToHeap()
{
  int *p = new int(7);
  int &r = *p;
  auto f = [&r]() { return r; };
  delete p;
  return f();
} // CC001
int CaptureRefAddress()
{
  const int *out;
  {
    int n = 3;
    int &r = n;
    auto f = [&r]() { return &r; };
    out = f();
  }
  return *out;
} // CC001
int UnusedRef()
{
  int *p = new int(7);
  int &r = *p;
  delete p;
  auto f = [&r]() { return 0; };
  return f();
} // ok
int CopyOfReference()
{
  int *p = new int(7);
  int &r = *p;
  auto f = [r]() { return r; };
  delete p;
  return f();
} // ok
struct Util
{
  static void Free(int *p)
  {
    delete p;
  } // ok
};
int StaticMethodCall()
{
  int *p = new int(1);
  Util::Free(p);
  return *p;
} // CC001
int StaticThroughInstance()
{
  Util u;
  int *p = new int(1);
  u.Free(p);
  return *p;
} // CC001
struct Reader
{
  int x;
  int Get() const
  {
    return x;
  } // ok
};
int BugAfterGet(Reader *box)
{
  int *p = new int(1);
  delete p;
  int v = box->Get();
  return *p + v;
} // CC001
int SequencedClosure()
{
  auto p = std::make_unique<int>(5);
  auto *r = p.get();
  int x = [q = std::move(p)](int *v)
  {
    delete v;
    return *q;
  }(new int(2));
  return *r + x;
} // CC001
template <typename T> struct TemplateWrapper
{
  T *ptr;
  explicit TemplateWrapper(T *p) : ptr(p)
  {
  }
  void Clear()
  {
    delete ptr;
    ptr = nullptr;
  }
  ~TemplateWrapper()
  {
    Clear();
  }
};
int TemplateCleanup()
{
  int *p = new int(3);
  {
    TemplateWrapper<int> w(p);
  }
  return *p;
} // CC001
struct PointerField
{
  int *value;
  int *&Ref()
  {
    return value;
  } // ok
};
int WriteReturnedReference()
{
  PointerField b{};
  int *p = new int(9);
  b.Ref() = p;
  delete b.value;
  return *p;
} // CC001
std::unique_ptr<int> &ForwardOwner(std::unique_ptr<int> &owner)
{
  return owner;
} // ok
int ForwardedOwner()
{
  auto owner = std::make_unique<int>(2);
  auto p = owner.get();
  ForwardOwner(owner).reset();
  return *p;
} // CC001
// The far access can skip the sanitizer redzone entirely.
int WrappedFarOutside()
{
  int data[4]{};
  unsigned char index = 0;
  --index;
  return data[index];
} // CC009
const char *ArrayReturn()
{
  const char *values[] = {"first"};
  return values[0];
} // ok
void PointerElements()
{
  auto **table = new int *[2];
  table[0] = new int;
  delete table[0];
  delete[] table;
} // ok
void DoubleElement()
{
  auto **table = new int *[2];
  table[1] = new int;
  delete table[1];
  delete table[1];
  delete[] table;
} // CC003
struct Entry
{
  int *ptr;
};
void RecordElements()
{
  Entry rows[2];
  rows[0].ptr = new int;
  rows[1].ptr = new int;
  delete rows[0].ptr;
  delete rows[1].ptr;
} // ok
void OwnerElements()
{
  std::unique_ptr<int> values[1];
  values[0] = std::make_unique<int>(1);
} // ok
int DeadElement()
{
  int *r;
  {
    std::unique_ptr<int> values[1];
    values[0] = std::make_unique<int>(1);
    r = values[0].get();
  }
  return *r;
} // CC001
Entry MakeEntry()
{
  return Entry{new int(1)};
} // partial:record returned by value
Entry CopyEntry()
{
  Entry e{new int(1)};
  return e;
} // partial:record returned by value
void HeapWrapper()
{
  auto w = std::make_unique<Wrapper>(new int(42));
} // partial:opaque call
struct CleanupBox
{
  int *p;
  ~CleanupBox()
  {
    delete p;
  } // ok
};
void HeapCleanup()
{
  auto *b = new CleanupBox{new int};
  delete b;
} // partial:heap destructor
int *published;
void ReplacePublished()
{
  published = new int(2);
} // ok
int GlobalRefresh()
{
  published = new int(1);
  delete published;
  ReplacePublished();
  return *published;
} // ok
void ReleasePublished()
{
  delete published;
} // ok
int GlobalStale()
{
  published = new int;
  ReleasePublished();
  return *published;
} // CC001
void RegisterAddress(int **);
void RefreshAddress();
int ExternalRefresh()
{
  int *p = nullptr;
  RegisterAddress(&p);
  p = new int;
  delete p;
  RefreshAddress();
  return *p;
} // partial:opaque call
void Invert()
{
  auto p = new int;
  int m = ~0;
  if (m)
  {
    delete p;
  }
} // ok
void WrapSubtract()
{
  auto p = new int;
  unsigned n = 0;
  if (n - 1 > 5)
  {
    delete p;
  }
} // ok
void WrapAdd()
{
  unsigned n = 0xffffffffu;
  int values[2]{};
  values[n + 1] = 3;
} // ok
void AdoptedCleanup()
{
  std::unique_ptr<CleanupBox> holder(new CleanupBox{new int(3)});
} // partial:heap destructor
void InitializedTable()
{
  auto **table = new int *[1]{new int};
  delete table[0];
  delete[] table;
} // ok
int CopyLiveElement()
{
  Entry rows[2];
  rows[0].ptr = new int;
  rows[1].ptr = new int(3);
  delete rows[0].ptr;
  Entry e = rows[1];
  int v = *e.ptr;
  delete rows[1].ptr;
  return v;
} // ok
int CopyDeadElement()
{
  Entry rows[2];
  rows[0].ptr = nullptr;
  rows[1].ptr = new int;
  delete rows[1].ptr;
  Entry e = rows[1];
  return *e.ptr;
} // CC001
int **publishedSlot;
int GlobalAddressRefresh()
{
  int *p = nullptr;
  publishedSlot = &p;
  p = new int;
  delete p;
  RefreshAddress();
  return *p;
} // partial:opaque call
Entry *publishedEntry;
int GlobalFieldRefresh()
{
  Entry e{new int};
  publishedEntry = &e;
  delete e.ptr;
  RefreshAddress();
  return *e.ptr;
} // partial:opaque call
int OldAliasAfterRefresh()
{
  int *p = new int;
  int *old = p;
  publishedSlot = &p;
  delete p;
  RefreshAddress();
  return *old;
} // partial:opaque call+CC001
void ReplaceFirst()
{
  auto **t = new int *[1];
  t[0] = new int;
  delete t[0];
  *t = new int(2);
  int v = *t[0];
  delete t[0];
  delete[] t;
} // ok
void ReplaceSecond()
{
  auto **t = new int *[2];
  t[1] = new int;
  delete t[1];
  *(t + 1) = new int(2);
  delete t[1];
  delete[] t;
} // ok
int ReadIndirect()
{
  auto **t = new int *[2];
  t[1] = new int;
  delete t[1];
  const int value = **(t + 1);
  delete[] t;
  return value;
} // CC001
int ReplaceBytes(int *p)
{
  auto **t = new int *[1];
  t[0] = new int;
  delete t[0];
  std::memcpy(t, &p, sizeof p);
  int v = *t[0];
  delete[] t;
  return v;
} // ok
int Names(char **names)
{
  int *p = new int;
  delete p;
  char *n = names[0];
  return *p;
} // partial:unknown element read+CC001
int IndexedNames(int i)
{
  int *p = new int;
  delete p;
  char *names[2]{};
  char *n = names[i];
  return *p;
} // partial:unknown element read+CC001
int IndexedRow(int i)
{
  int *p = new int;
  delete p;
  Entry rows[2]{};
  int *q = rows[i].ptr;
  return *p;
} // partial:unknown element read+CC001
void CopyByLength()
{
  char source[] = "abc";
  char dest[4]{};
  for (std::size_t i = 0; i < std::strlen(source); ++i)
  {
    dest[i] = source[i];
  }
} // ok
void CopyByLengthOverrun()
{
  char source[] = "abc";
  char dest[2]{};
  for (std::size_t i = 0; i < std::strlen(source); ++i)
  {
    dest[i] = source[i];
  }
} // CC009
void ShiftedSwitchUnsigned(unsigned key)
{
  auto *p = new int;
  switch (key)
  {
  case 1:
    delete p;
    p = nullptr;
  }
  key = key + 1;
  switch (key)
  {
  case 2:
    break;
  default:
    delete p;
  }
} // ok
int CopyStalePointer()
{
  auto **t = new int *[1];
  t[0] = nullptr;
  auto *p = new int;
  std::memcpy(t, &p, sizeof p);
  delete p;
  const int value = *t[0];
  delete[] t;
  return value;
} // CC001
int CopyBesideDeadPointer(int *p)
{
  auto **t = new int *[2];
  t[0] = new int;
  t[1] = nullptr;
  delete t[0];
  std::memmove(t + 1, &p, sizeof p);
  const int value = *t[0];
  delete[] t;
  return value;
} // CC001
int EmptyWrite(int *p)
{
  auto **t = new int *[1];
  t[0] = new int;
  delete t[0];
  std::memcpy(t, &p, 0);
  const int value = *t[0];
  delete[] t;
  return value;
} // CC001
void CopyThroughPointer()
{
  auto **t = new int *[1];
  *t = new int;
  delete t[0];
  delete[] t;
} // ok
void ReleaseEntry(Entry e)
{
  delete e.ptr;
} // ok
void ReleaseSecond()
{
  Entry rows[2];
  rows[0].ptr = new int;
  rows[1].ptr = new int;
  ReleaseEntry(rows[1]);
  delete rows[0].ptr;
} // ok
int UnknownLengthGuard()
{
  char source[] = "abc";
  char dest[2]{};
  source[1] = 0;
  if (std::strlen(source) > 2)
  {
    return dest[2];
  }
  return 0;
} // ok
int UnknownSourceGuard(const char *source)
{
  char dest[2]{};
  if (std::strlen(source) > 2)
  {
    return dest[2];
  }
  return 0;
} // partial:unknown string length
void UnknownWrite(int i)
{
  Entry rows[2];
  rows[i].ptr = nullptr;
} // skipped:symbolic element address
int ReplaceRow()
{
  Entry rows[2];
  rows[1].ptr = new int(5);
  Entry snapshot = rows[1];
  rows[1].ptr = nullptr;
  int value = *snapshot.ptr;
  delete snapshot.ptr;
  return value;
} // ok
int ReadReplacedPointer()
{
  auto **t = new int *[1];
  t[0] = new int;
  delete t[0];
  auto *p = new int(7);
  std::memcpy(t, &p, sizeof p);
  int value = **t;
  delete t[0];
  delete[] t;
  return value;
} // ok

// A plain aggregate copy preserves the pointee even after the source slot changes.
int *ReleasedEntry()
{
  Entry entry{new int(3)};
  const Entry copy = entry;
  delete entry.ptr;
  entry.ptr = nullptr;
  return copy.ptr;
} // CC002
void DeleteReturnedAlias()
{
  auto *alias = ReleasedEntry();
  const auto copy = alias;
  delete alias;
  delete copy;
} // CC003
void ReplaceReturnedAlias()
{
  auto *alias = ReleasedEntry();
  alias = new int(4);
  delete alias;
} // ok
int ReadReturnedField()
{
  Entry result{ReleasedEntry()};
  return *result.ptr;
} // CC001
int ReadLiveField()
{
  Entry entry{new int(3)};
  Entry result{entry};
  const int value = *result.ptr;
  delete entry.ptr;
  return value;
} // ok

// Distinct paths must keep the release correlated with the caller's guard.
int *MaybeRelease(bool p_release)
{
  auto *values = new int[2]{};
  if (p_release)
  {
    delete[] values;
  }
  return values;
} // CC002
void DeleteTwice(bool p_release)
{
  auto *values = MaybeRelease(p_release);
  delete[] values;
} // CC003
void DeleteOnce(bool p_release)
{
  auto *values = MaybeRelease(p_release);
  if (!p_release)
  {
    delete[] values;
  }
} // ok
void IgnoreReleasedResult()
{
  ReleasedEntry();
} // ok
void ReplaceExternally(int *&);
int *UnknownResult()
{
  auto *value = new int(1);
  delete value;
  ReplaceExternally(value);
  return value;
} // partial:opaque call
void UnknownReturn()
{
  delete UnknownResult();
} // partial:opaque call

// Neither an inactive pointer read nor a legal active read has union lifetime tracking yet.
union PointerChoice
{
  int *first;
  int *second;
};
void ReadInactivePointer()
{
  PointerChoice choice;
  choice.first = new int(3);
  delete choice.second;
} // skipped:unsupported field layout
void ReadActivePointer()
{
  PointerChoice choice;
  choice.first = new int(3);
  delete choice.first;
} // skipped:unsupported field layout

// Visible output parameters update the selected slot without reviving its other aliases.
void ResetPointer(int *&p_value)
{
  p_value = new int(7);
} // ok
void ResetThroughAddress()
{
  auto *value = ReleasedEntry();
  auto **address = &value;
  ResetPointer(*address);
  delete value;
} // ok
void ResetWithOldAlias()
{
  auto *value = ReleasedEntry();
  const auto old = value;
  ResetPointer(value);
  delete value;
  delete old;
} // CC003
void ResetSelected(bool p_first)
{
  auto *a = ReleasedEntry();
  auto *b = ReleasedEntry();
  ResetPointer(p_first ? a : b);
  if (p_first)
  {
    delete a;
  }
  else
  {
    delete b;
  }
} // ok
void ResetOther(bool p_first)
{
  auto *a = ReleasedEntry();
  auto *b = ReleasedEntry();
  ResetPointer(p_first ? a : b);
  delete (p_first ? b : a);
} // CC003

// A nested helper can forward a dangling borrow after an owner's cleanup.
int *ExpiredOwner()
{
  auto owner = std::make_unique<int>(4);
  return owner.get();
} // CC002
int *ForwardExpired()
{
  return ExpiredOwner();
} // CC002
int ReadForwarded()
{
  return *ForwardExpired();
} // CC001
int *TransferOwner()
{
  auto owner = std::make_unique<int>(4);
  return owner.release();
} // ok
int *ForwardLive()
{
  return TransferOwner();
} // ok
int ReadForwardedLive()
{
  auto *value = ForwardLive();
  const int result = *value;
  delete value;
  return result;
} // ok

// Only the slot exposed through the callback can be rebound. Its old alias is still stale.
void CallbackAlias(void (*p_callback)(int *&))
{
  auto *value = ReleasedEntry();
  const auto old = value;
  auto **address = &value;
  int *&slot = *address;
  p_callback(slot);
  delete value;
  *old = 4;
} // partial:opaque call+CC001

// Lambdas must update the caller's pointer through an address or a conditional lvalue.
void LambdaReplace()
{
  auto *value = ReleasedEntry();
  auto **address = &value;
  auto reset = [](int *&p_slot) { p_slot = new int(2); };
  reset(*address);
  delete value;
} // ok
void LambdaKeepAlias()
{
  auto *value = ReleasedEntry();
  auto **address = &value;
  const auto old = value;
  auto reset = [](int *&p_slot) { p_slot = new int(2); };
  reset(*address);
  delete value;
  *old = 3;
} // CC001
void LambdaSelected(bool p_first)
{
  auto *a = ReleasedEntry();
  auto *b = ReleasedEntry();
  auto reset = [](int *&p_slot) { p_slot = new int(2); };
  reset(p_first ? a : b);
  delete (p_first ? a : b);
} // ok
void LambdaOther(bool p_first)
{
  auto *a = ReleasedEntry();
  auto *b = ReleasedEntry();
  auto reset = [](int *&p_slot) { p_slot = new int(2); };
  reset(p_first ? a : b);
  delete (p_first ? a : b);
  *(p_first ? b : a) = 1;
} // CC001

// An unknown raw pointer slot must not hide an independent second release.
void UnknownPointerSlot(int **p_address)
{
  int *&slot = *p_address;
  auto *value = new int(1);
  delete value;
  slot = nullptr;
  delete value;
} // partial:indirect load+CC003
struct Inner
{
  int id;
  char name[8];
  int *ref;
};
struct Outer
{
  int id;
  Inner inner;
  int *ptr;
  char tail[1];
};
void MemberTextTooLong(Outer *o)
{
  std::strcpy(o->inner.name, "abcdefgh");
} // CC009
void MemberTextFits(Outer *o)
{
  std::strcpy(o->inner.name, "abcdefg");
} // ok
void TrailingStorage(Outer *o)
{
  std::strcpy(o->tail, "longer than one");
} // ok
void UseParameterAfterDelete(Outer *o)
{
  delete o;
  o->id = 1;
} // CC001
void ReplaceParameterMember(Outer *o)
{
  delete o->ptr;
  o->ptr = nullptr;
  delete o->ptr;
} // ok
void ReleaseThroughCopy(Outer *o)
{
  Outer *copy = o;
  std::free(o);
  std::free(copy);
} // CC003
void AssignedRecord()
{
  Outer a{}, b{};
  a.ptr = new int(1);
  b = a;
  delete b.ptr;
  *a.ptr = 2;
} // CC001
void SeparateNestedMembers(Outer *o)
{
  delete o->inner.ref;
  o->ptr = new int(1);
  *o->ptr = 2;
} // ok
struct Entity
{
  Entity *next;
  int value;
};
void ReleaseList(Entity *e)
{
  while (e)
  {
    Entity *next = e->next;
    delete e;
    e = next;
  }
} // partial:loop unrolling
void ReleaseListBeforeNext(Entity *e)
{
  while (e)
  {
    delete e;
    e = e->next;
  }
} // partial:loop unrolling+CC001
void ExpiredThenReleased()
{
  int *p = nullptr;
  {
    int local = 1;
    p = &local;
  }
  delete p;
} // CC004
void RebuildInPlace()
{
  alignas(Entity) char storage[2 * sizeof(Entity)];
  auto *first = new (storage) Entity;
  auto *second = new (storage + sizeof(Entity)) Entity;
  first->~Entity();
  second->value = 1;
  first = new (storage) Entity;
  first->value = 2;
} // ok
int ReadDestroyedInPlace()
{
  alignas(Entity) char storage[sizeof(Entity)];
  auto *entity = new (storage) Entity{nullptr, 1};
  entity->~Entity();
  return entity->value;
} // CC001
void DeletePlaced()
{
  alignas(Entity) char storage[sizeof(Entity)];
  auto *entity = new (storage) Entity;
  delete entity;
} // CC004
void RawStorage()
{
  void *storage = ::operator new(sizeof(Entity));
  auto *entity = new (storage) Entity;
  entity->~Entity();
  ::operator delete(storage);
} // ok
void Report(const char *);
bool Ready();
void LeakBesideCall()
{
  auto *p = new int(1);
  Report("done");
} // partial:opaque call+CC006
void LeakOnEarlyReturn()
{
  auto *p = new int(1);
  if (!Ready())
  {
    return;
  }
  delete p;
} // partial:opaque call+CC006
void MatchingAnswers()
{
  int *p = nullptr;
  if (Ready())
  {
    p = new int(1);
  }
  Report("between");
  if (Ready())
  {
    delete p;
  }
} // partial:opaque call
int mode;
void MatchingGlobal()
{
  int *p = nullptr;
  if (mode > 2)
  {
    p = new int(1);
  }
  Report("between");
  if (mode > 2)
  {
    delete p;
  }
} // partial:opaque call
void PassReleased()
{
  auto *text = new char[4]{};
  delete[] text;
  Report(text);
} // partial:opaque call+CC001
void Track(const void *);
void PassReleasedKey()
{
  auto *text = new char[4]{};
  delete[] text;
  Track(text);
} // partial:opaque call
void LocalThrow()
{
  try
  {
    auto *p = new int(1);
    throw 7;
    delete p;
  }
  catch (const char *)
  {
  }
  catch (int code)
  {
    code = 0;
  }
} // CC006
void LocalThrowReleased()
{
  int *p = nullptr;
  try
  {
    p = new int(1);
    throw 7;
  }
  catch (int)
  {
    delete p;
  }
} // ok
void InlineOrHeap()
{
  char local[8];
  char *target = local;
  if (Ready())
  {
    target = new char[16];
  }
  if (target != local)
  {
    delete[] target;
  }
} // partial:opaque call
void ReadFlagTwice(int *flags)
{
  int a[2]{};
  if (flags[0] == 1 && flags[0] != 1)
  {
    a[2] = 1;
  }
} // ok
int KnownElements()
{
  int values[3] = {4, 5, 6};
  int a[4]{};
  values[1] = 3;
  return a[values[1]];
} // ok
int KnownElementOutside()
{
  int values[3] = {3, 4, 5};
  int a[4]{};
  return a[values[1]];
} // CC009
struct Seat
{
  int row, number;
};
struct Ticket
{
  int *seat;
  char code[4];
};
struct Pair
{
  int *ends[2];
};
int SeatPastEnd()
{
  Seat seats[2] = {{1, 2}, {3, 4}};
  if (seats[1].number == 4)
  {
    return seats[2].row;
  }
  return 0;
} // CC009
int SeatNeverPastEnd()
{
  Seat seats[2] = {{1, 2}, {3, 4}};
  if (seats[1].number != 4)
  {
    return seats[2].row;
  }
  return 0;
} // ok
int ReadReleasedTicket()
{
  Ticket tickets[2] = {{new int(1), "abc"}, {new int(2), "x"}};
  delete tickets[0].seat;
  const int value = *tickets[0].seat;
  delete tickets[1].seat;
  return value;
} // CC001
int ReadOtherTicket()
{
  Ticket tickets[2] = {{new int(1), "abc"}, {new int(2), "x"}};
  delete tickets[0].seat;
  const int value = *tickets[1].seat;
  delete tickets[1].seat;
  return value;
} // ok
void ForgetPairEnd()
{
  Pair pair{{new int, new int}};
  delete pair.ends[0];
} // CC006
void ReleasePair()
{
  Pair pair{{new int, new int}};
  delete pair.ends[0];
  delete pair.ends[1];
} // ok
int GridPastEnd()
{
  int grid[2][3] = {{1, 2, 3}, {4, 5, 6}};
  return grid[1][3];
} // CC009
void ReleaseLocalElement()
{
  int value = 0;
  int *items[1] = {&value};
  delete items[0];
} // CC004
void CopyListedName()
{
  const char *names[] = {"ab", "cde"};
  char dest[3];
  __builtin_strcpy(dest, names[1]);
} // CC009
void CopyShortName()
{
  const char *names[] = {"ab", "cde"};
  char dest[3];
  __builtin_strcpy(dest, names[0]);
} // ok
int IndexCheckedInput()
{
  static const int data[4] = {1, 2, 3, 4};
  const char *text = std::getenv("INDEX");
  if (!text)
  {
    return 0;
  }
  int index = std::atoi(text);
  if (index < 0 || index >= 4)
  {
    return 0;
  }
  return data[index];
} // ok
int IndexMaskedInput()
{
  static const int data[4] = {1, 2, 3, 4};
  const char *text = std::getenv("INDEX");
  return text ? data[std::atoi(text) & 3] : 0;
} // ok
int IndexCheckedCopy()
{
  static const int data[4] = {1, 2, 3, 4};
  const char *text = std::getenv("INDEX");
  if (!text)
  {
    return 0;
  }
  int index = std::atoi(text);
  unsigned copy = static_cast<unsigned>(index);
  return copy < 4 ? data[index] : 0;
} // ok
int IndexHalfCheckedInput()
{
  static const int data[4] = {1, 2, 3, 4};
  const char *text = std::getenv("INDEX");
  if (!text)
  {
    return 0;
  }
  int index = std::atoi(text);
  return index < 4 ? data[index] : 0;
} // CC009
int IndexOffByOneInput()
{
  static const int data[4] = {1, 2, 3, 4};
  const char *text = std::getenv("INDEX");
  if (!text)
  {
    return 0;
  }
  unsigned index = std::strtoul(text, nullptr, 10);
  return index <= 4 ? data[index] : 0;
} // CC009
struct Part
{
  int value;
  ~Part()
  {
    value = 0;
  } // ok
};
struct Assembly
{
  Part first;
  Part second;
};
int UseSiblingOfDeadPart(Assembly *p_assembly)
{
  p_assembly->first.~Part();
  int value = p_assembly->second.value;
  new (&p_assembly->first) Part{3};
  return value;
} // ok
int UseDeadPart(Assembly *p_assembly)
{
  p_assembly->first.~Part();
  int value = p_assembly->first.value;
  new (&p_assembly->first) Part{3};
  return value;
} // CC001
int UseReplacedPart(Assembly *p_assembly)
{
  p_assembly->first.~Part();
  new (&p_assembly->first) Part{3};
  return p_assembly->first.value;
} // ok
struct PartSlot
{
  alignas(Part) unsigned char storage[sizeof(Part)];
  bool filled = false;
  void Fill()
  {
    new (storage) Part{1};
    filled = true;
  } // ok
  void Reset()
  {
    if (filled)
    {
      reinterpret_cast<Part *>(storage)->~Part();
      filled = false;
    }
  } // ok
};
void ResetSlotTwice()
{
  PartSlot slot;
  slot.Fill();
  slot.Reset();
  slot.Reset();
} // ok
void ReleaseThroughStoredEnd()
{
  char *text = static_cast<char *>(std::malloc(8));
  if (!text)
  {
    return;
  }
  std::strcpy(text, "12");
  char *end = nullptr;
  long value = std::strtol(text, &end, 10);
  *end = static_cast<char>(value);
  std::free(text);
  *end = 0;
} // CC001
void ReleaseInHandler(int p_count)
{
  int *value = new int(1);
  delete value;
  try
  {
    int *more = new int[p_count];
    delete[] more;
  }
  catch (const std::bad_alloc &)
  {
    *value = 2;
  }
} // partial:exception handler
struct Link
{
  int payload;
  int node;
};
void ReleaseContainer()
{
  Link *link = new Link{1, 2};
  int *node = &link->node;
  Link *owner = reinterpret_cast<Link *>(reinterpret_cast<char *>(node) - offsetof(Link, node));
  delete owner;
} // ok
void ReleaseOnFlag(unsigned p_flags)
{
  int *value = nullptr;
  if (p_flags & 1)
  {
    value = new int(1);
  }
  if (p_flags & 1)
  {
    delete value;
  }
} // ok
void LeakOnOtherFlag(unsigned p_flags)
{
  int *value = nullptr;
  if (p_flags & 1)
  {
    value = new int(1);
  }
  if (p_flags & 2)
  {
    delete value;
  }
} // CC006
void KeepSizeThroughCast(int p_count)
{
  int *value = p_count > 0 ? new int(1) : nullptr;
  std::size_t count = p_count;
  if (p_count > 0 && count > 0)
  {
    delete value;
  }
} // ok
void EndAtPrintedLength(int p_value)
{
  char text[8];
  int length = std::snprintf(text, sizeof text, "%d-%d", p_value, p_value);
  if (length < static_cast<int>(sizeof text))
  {
    text[length] = 0;
  }
} // ok
void EndPastPrintedLength(int p_value)
{
  char text[8];
  int length = std::snprintf(text, sizeof text, "%d-%d", p_value, p_value);
  text[length] = 0;
} // CC009
void GrowWhenFull(int p_count, int p_capacity)
{
  int *data = new int[4]{};
  if (p_count == p_capacity)
  {
    delete[] data;
    data = new int[16]{};
  }
  data[8] = 1;
  delete[] data;
} // partial:symbolic comparison
int CopyThroughSmallBuffer(const char *p_text)
{
  char local[8];
  char *buffer = local;
  std::size_t length = std::strlen(p_text);
  if (length >= sizeof local)
  {
    buffer = static_cast<char *>(std::malloc(length + 1));
    if (!buffer)
    {
      return 0;
    }
  }
  std::memcpy(buffer, p_text, length + 1);
  int first = buffer[0];
  if (length >= sizeof local)
  {
    std::free(buffer);
  }
  return first;
} // partial:unknown string length
void ReleaseOnSameSize(const std::string &p_text)
{
  int *value = nullptr;
  if (p_text.size() > 3)
  {
    value = new int(1);
  }
  if (p_text.size() > 3)
  {
    delete value;
  }
} // ok
void LeakOnLongText(const std::string &p_text)
{
  int *value = new int(1);
  if (p_text.size() > 3)
  {
    return;
  }
  delete value;
} // CC006
int IndexCheckedQuotient(const char *p_text)
{
  int data[64] = {};
  unsigned index = std::strtoul(p_text, nullptr, 10);
  return index / 8 < 8 ? data[index] : 0;
} // ok
int IndexLooseQuotient(const char *p_text)
{
  int data[63] = {};
  unsigned index = std::strtoul(p_text, nullptr, 10);
  return index / 8 < 8 ? data[index] : 0;
} // CC009
int IndexCheckedMask(const char *p_text)
{
  int data[128] = {};
  int index = std::atoi(p_text);
  return index & ~0x7f ? 0 : data[index];
} // ok
int IndexCheckedBytes(const char *p_text)
{
  int data[8] = {};
  int count = std::atoi(p_text);
  if (count <= 0 || count * sizeof(int) > sizeof data)
  {
    return 0;
  }
  return data[count - 1];
} // ok
int IndexComputedBeforeCheck(const char *p_text)
{
  int data[4] = {};
  int index = std::atoi(p_text);
  int row = index / 8;
  int last = index * 3;
  if (index < 0 || index >= 32)
  {
    return 0;
  }
  return data[row] + (index < 2 ? data[last] : 0);
} // ok
int IndexWrappedCheck(const char *p_text)
{
  int data[4] = {};
  std::size_t index = std::strtoul(p_text, nullptr, 10);
  return index + 1 < 5 ? data[index] : 0;
} // CC009
int IndexMagnitude(const char *p_text)
{
  int data[4] = {};
  int index = std::atoi(p_text);
  return std::abs(index) < 4 ? data[index] : 0;
} // CC009
void ReleaseOnShiftedFlag(unsigned p_flags)
{
  int *value = nullptr;
  if (p_flags & 4)
  {
    value = new int(1);
  }
  if ((p_flags >> 2) & 1)
  {
    delete value;
  }
} // partial:related conditions
// Each defect below has a control that differs only in the fact the finding needs.
void ViewReplaced(std::string_view p_text)
{
  int *value = new int(1);
  if (!p_text.empty())
  {
    delete value;
  }
  p_text = std::string_view();
  if (p_text.empty())
  {
    delete value;
  }
} // CC003
void ViewKept(std::string_view p_text)
{
  int *value = new int(1);
  if (!p_text.empty())
  {
    delete value;
  }
  const std::string_view copy = p_text;
  if (copy.empty())
  {
    delete value;
  }
} // ok
void ViewCutShorter(std::string_view p_text)
{
  int *value = new int(1);
  if (p_text.size() > 3)
  {
    delete value;
  }
  p_text = p_text.substr(0, 2);
  if (p_text.size() <= 3)
  {
    delete value;
  }
} // CC003
void ViewCutNotEmpty(std::string_view p_text)
{
  int *value = new int(1);
  if (p_text.empty())
  {
    delete value;
  }
  p_text = p_text.substr(0, 4);
  if (!p_text.empty())
  {
    delete value;
  }
} // ok
void MovedText(std::string &p_text)
{
  int *value = new int(1);
  if (!p_text.empty())
  {
    delete value;
  }
  const std::string taken = std::move(p_text);
  if (p_text.empty())
  {
    delete value;
  }
} // partial:related conditions+CC003
void MovedTextTarget(std::string &p_text)
{
  int *value = new int(1);
  if (!p_text.empty())
  {
    delete value;
  }
  const std::string taken = std::move(p_text);
  if (taken.empty())
  {
    delete value;
  }
} // ok
int UnsignedDifference(const char *p_text)
{
  int data[4] = {};
  const unsigned index = std::strtoul(p_text, nullptr, 10);
  return 3 - index < 9 ? data[index] : 0;
} // CC009
int UnsignedDifferenceSafe(const char *p_text)
{
  int data[4] = {};
  const unsigned index = std::strtoul(p_text, nullptr, 10);
  return 3 - index < 4 ? data[index] : 0;
} // ok
int UnsignedProduct(const char *p_text)
{
  int data[4] = {};
  const unsigned index = std::strtoul(p_text, nullptr, 10);
  return index * 4 < 16 ? data[index] : 0;
} // CC009
int UnsignedProductSafe(const char *p_text)
{
  int data[4] = {};
  const unsigned index = std::strtoul(p_text, nullptr, 10);
  return index < 100 && index * 4 < 16 ? data[index] : 0;
} // ok
void WideDifference(std::size_t p_count)
{
  int *value = new int(1);
  if (p_count <= 10)
  {
    delete value;
    return;
  }
  if (10 - p_count > 100)
  {
    delete value;
  }
  delete value;
} // CC003
void WideDifferenceSafe(std::size_t p_count)
{
  int *value = new int(1);
  if (10 - p_count <= 10)
  {
    delete value;
  }
  if (p_count > 10)
  {
    delete value;
  }
} // partial:related conditions
void NegativeAsSize(int p_count)
{
  int *value = new int(1);
  if (p_count >= 0)
  {
    delete value;
    return;
  }
  if (static_cast<std::size_t>(p_count) > 100)
  {
    delete value;
  }
  delete value;
} // CC003
void NegativeAsSizeSafe(int p_count)
{
  int *value = new int(1);
  if (static_cast<std::size_t>(p_count) <= INT32_MAX)
  {
    delete value;
  }
  if (p_count < 0)
  {
    delete value;
  }
} // partial:related conditions
int EvenIndex(const char *p_text)
{
  int data[4] = {};
  const int index = std::atoi(p_text);
  return index % 2 == 0 ? data[index] : 0;
} // CC009
int EvenIndexSafe(const char *p_text)
{
  int data[4] = {};
  const int index = std::atoi(p_text);
  return index % 2 == 0 && index >= 0 && index < 4 ? data[index] : 0;
} // ok
struct Label
{
  char text_[8];
  int count_;
};
void ReplacedRecord()
{
  Label small{"ab", 1};
  const Label large{"abcdefg", 1};
  small = large;
  char copy[4];
  std::strcpy(copy, small.text_);
} // CC009
void ReplacedRecordSafe()
{
  Label large{"abcdefg", 1};
  const Label small{"ab", 1};
  large = small;
  char copy[4];
  std::strcpy(copy, large.text_);
} // ok
int MagnitudeBelow(const char *p_text)
{
  int data[4] = {};
  const int index = std::atoi(p_text);
  return index >= 0 && index <= 5 && std::abs(index) >= 1 ? data[index - 1] : 0;
} // CC009
int MagnitudeBelowSafe(const char *p_text)
{
  int data[4] = {};
  const int index = std::atoi(p_text);
  return index >= 0 && index <= 4 && std::abs(index) >= 1 ? data[index - 1] : 0;
} // ok
void TextAndLength(const char *p_text)
{
  int *value = new int(1);
  if (*p_text)
  {
    delete value;
  }
  if (std::strlen(p_text) != 1)
  {
    delete value;
  }
} // partial:unknown string length+CC003
void TextOrLength(const char *p_text)
{
  int *value = new int(1);
  if (!*p_text)
  {
    delete value;
  }
  if (std::strlen(p_text) > 0)
  {
    delete value;
  }
} // partial:unknown string length
void MaskAndRemainder(unsigned p_flags)
{
  int *value = new int(1);
  if (p_flags % 4 != 0)
  {
    delete value;
    return;
  }
  if (!(p_flags & 1))
  {
    delete value;
  }
  delete value;
} // CC003
void MaskOrRemainder(unsigned p_flags)
{
  int *value = new int(1);
  if (p_flags % 4 == 0)
  {
    delete value;
  }
  if (p_flags & 3)
  {
    delete value;
  }
} // ok
void EmptyOrLiteral(const std::string &p_text)
{
  int *value = new int(1);
  if (!p_text.empty())
  {
    delete value;
  }
  if (p_text == "a")
  {
    *value = 2;
  }
  if (p_text.empty())
  {
    delete value;
  }
} // CC001
void EmptyOrEqual(const std::string &p_text)
{
  int *value = new int(1);
  if (!p_text.empty())
  {
    delete value;
  }
  if (p_text == "")
  {
    delete value;
  }
} // ok
void OddOnlyPositive(int p_number)
{
  int *value = new int(1);
  if (p_number % 2 == 0)
  {
    delete value;
  }
  if (p_number % 2 == 1)
  {
    delete value;
  }
} // CC006
void OddEitherSign(int p_number)
{
  int *value = new int(1);
  if (p_number % 2 == 0)
  {
    delete value;
  }
  if (p_number % 2 == 1 || p_number % 2 == -1)
  {
    delete value;
  }
} // ok
struct Turns
{
  unsigned count_ : 2;
};
void NarrowCounterWraps()
{
  int *value = new int(1);
  Turns turns{3};
  ++turns.count_;
  delete value;
  if (turns.count_ == 0)
  {
    delete value;
  }
} // CC003
void NarrowCounterFits()
{
  int *value = new int(1);
  Turns turns{2};
  ++turns.count_;
  delete value;
  if (turns.count_ == 0)
  {
    delete value;
  }
} // ok
void PointersCopied()
{
  int *from[2] = {new int(1), new int(2)};
  int *to[2];
  std::memcpy(to, from, sizeof(from));
  delete to[0];
  delete to[1];
  delete from[1];
} // CC003
void PointersCopiedSafe()
{
  int *from[2] = {new int(1), new int(2)};
  int *to[2];
  std::memcpy(to, from, sizeof(from));
  delete to[0];
  delete to[1];
} // ok
void InputOffset(const char *p_text)
{
  int data[4] = {};
  const int index = std::atoi(p_text);
  if (index < 4)
  {
    *(data + index) = 1;
  }
} // CC009
void InputOffsetSafe(const char *p_text)
{
  int data[4] = {};
  const int index = std::atoi(p_text);
  if (index >= 0 && index < 4)
  {
    *(data + index) = 1;
  }
} // ok
void InputOffsetBack(const char *p_text)
{
  int data[4] = {};
  int *last = data + 3;
  const int index = std::atoi(p_text);
  if (index >= 0 && index <= 4)
  {
    last -= index;
    *last = 1;
  }
} // CC009
void InputOffsetBackSafe(const char *p_text)
{
  int data[4] = {};
  int *last = data + 3;
  const int index = std::atoi(p_text);
  if (index >= 0 && index < 4)
  {
    last -= index;
    *last = 1;
  }
} // ok
void InputSize(const char *p_text)
{
  char data[16];
  const int size = std::atoi(p_text);
  if (size <= 16)
  {
    std::memset(data, 1, size);
  }
} // CC009
void InputSizeSafe(const char *p_text)
{
  char data[16];
  const int size = std::atoi(p_text);
  if (size >= 0 && size <= 16)
  {
    std::memset(data, 1, size);
  }
} // ok
void InputPadding(const char *p_text)
{
  char data[16];
  const unsigned size = std::strtoul(p_text, nullptr, 10);
  if (size <= 17)
  {
    std::strncpy(data, "a", size);
  }
} // CC009
void InputPaddingSafe(const char *p_text)
{
  char data[16];
  const unsigned size = std::strtoul(p_text, nullptr, 10);
  if (size <= 16)
  {
    std::strncpy(data, "a", size);
  }
} // ok
void InputLoop(const char *p_text)
{
  int data[4] = {};
  const int count = std::atoi(p_text);
  if (count > 0 && count <= 4)
  {
    for (int i = 0; i <= count; ++i)
    {
      data[i] = 1;
    }
  }
} // CC009
void InputLoopSafe(const char *p_text)
{
  int data[4] = {};
  const int count = std::atoi(p_text);
  if (count > 0 && count <= 4)
  {
    for (int i = 0; i < count; ++i)
    {
      data[i] = 1;
    }
  }
} // ok
void WideTypeTwice(unsigned __int128 p_number)
{
  int *value = new int(1);
  if (p_number == 0)
  {
    delete value;
  }
  delete value;
} // CC003
void WideTypeOnce(__int128 p_number)
{
  int *value = new int(1);
  if (p_number > 5)
  {
    delete value;
  }
  if (p_number <= 5)
  {
    delete value;
  }
} // ok
void WideTypeRelated(__int128 p_number)
{
  int *value = new int(1);
  if (p_number + 1 > 5)
  {
    delete value;
  }
  if (p_number <= 4)
  {
    delete value;
  }
} // partial:related conditions
int RealCheck(const char *p_text)
{
  int data[4] = {};
  const int index = std::atoi(p_text);
  const double real = index;
  return real >= 0 && real < 4 ? data[index] : 0;
} // partial:related conditions
int RealCheckAfter(const char *p_text)
{
  int data[4] = {};
  const int index = std::atoi(p_text);
  const int value = data[index];
  const double real = index;
  return real >= 0 && real < 4 ? value : 0;
} // CC009
int ViewPrefixPastEnd()
{
  char text[] = "abc";
  std::string_view view(text);
  view.remove_prefix(2);
  return view.data()[2];
} // CC009
int ViewSuffixKeepsStart()
{
  char text[] = "abc";
  std::string_view view(text);
  view.remove_suffix(2);
  return view.data()[2];
} // ok
int SlicePastEnd()
{
  char text[] = "abc";
  const std::string_view view(text);
  return view.substr(1).data()[3];
} // CC009
int SliceBeforeStart()
{
  char text[] = "abc";
  const std::string_view view(text);
  return view.substr(1).data()[-1];
} // ok
int SliceTextLength()
{
  char text[] = "abc";
  const std::string_view view(text);
  int data[2] = {};
  return data[std::strlen(view.substr(1).data())];
} // CC009
int SliceTextLengthSafe()
{
  char text[] = "abc";
  const std::string_view view(text);
  int data[2] = {};
  return data[std::strlen(view.substr(2).data())];
} // ok
int SwappedView()
{
  char first[] = "abc", second[] = "x";
  std::string_view left(first), right(second);
  left.swap(right);
  return left.data()[2];
} // CC009
int SwappedViewSafe()
{
  char first[] = "abc", second[] = "x";
  std::string_view left(first), right(second);
  left.swap(right);
  return right.data()[2];
} // ok
int SliceMatches()
{
  char text[] = "abc";
  const auto view = std::string_view(text).substr(1);
  int *value = new int(1);
  delete value;
  return view == "bc" ? *value : 0;
} // CC001
int SliceDiffers()
{
  char text[] = "abc";
  const auto view = std::string_view(text).substr(1);
  int *value = new int(1);
  delete value;
  return view == "ab" ? *value : 0;
} // ok
int SliceMatchesSize(std::string_view p_text)
{
  const auto view = p_text.substr(1);
  int *value = new int(1);
  delete value;
  return view == "bc" && view.size() == 2 ? *value : 0;
} // CC001
int SliceExcludesSize(std::string_view p_text)
{
  const auto view = p_text.substr(1);
  int *value = new int(1);
  delete value;
  return view == "bc" && view.size() > 2 ? *value : 0;
} // partial:related conditions
int TwoOffsets(const char *p_text)
{
  int data[4] = {};
  const int n = std::atoi(p_text);
  return n >= 0 && n <= 2 ? *(data + n + n) : 0;
} // CC009
int TwoOffsetsSafe(const char *p_text)
{
  int data[4] = {};
  const int n = std::atoi(p_text);
  return n >= 0 && n <= 2 ? *(data + n - n) : 0;
} // ok
int RealGuard(int p_n)
{
  int *value = new int(1);
  delete value;
  return p_n > 4 && static_cast<double>(p_n) < 6.0 ? *value : 0;
} // CC001
int RealGuardSafe(int p_n)
{
  int *value = new int(1);
  delete value;
  return p_n > 4 && static_cast<double>(p_n) < 4.0 ? *value : 0;
} // ok
int RoundedGuard(unsigned p_n)
{
  int *value = new int(1);
  delete value;
  const auto rounded = static_cast<unsigned>(static_cast<float>(p_n));
  return p_n > 16777216 && rounded == 16777216 ? *value : 0;
} // partial:related conditions
int RoundedGuardSafe(unsigned p_n)
{
  int *value = new int(1);
  delete value;
  const auto rounded = static_cast<unsigned>(static_cast<float>(p_n));
  return p_n > 16777216 && rounded == 1 ? *value : 0;
} // partial:related conditions
int WideGuard(int p_n)
{
  int *value = new int(1);
  delete value;
  return p_n > 4 && static_cast<__int128>(p_n) * 2 < 12 ? *value : 0;
} // CC001
int WideGuardSafe(int p_n)
{
  int *value = new int(1);
  delete value;
  return p_n > 4 && static_cast<__int128>(p_n) * 2 < 8 ? *value : 0;
} // ok
int LargeProduct()
{
  const auto largest = static_cast<std::uint64_t>(-1);
  int data[1] = {};
  return data[largest * largest];
} // CC009
int LargeProductSafe()
{
  const auto largest = static_cast<std::uint64_t>(-1);
  int data[2] = {};
  return data[largest * largest];
} // ok
int DivisorGuard(int p_n)
{
  int *value = new int(1);
  delete value;
  return p_n > 4 && 5 / p_n > 0 ? *value : 0;
} // CC001
int DivisorGuardSafe(int p_n)
{
  int *value = new int(1);
  delete value;
  return p_n > 4 && 5 / p_n > 1 ? *value : 0;
} // partial:related conditions
int SparseInput(const char *p_text)
{
  const int n = std::atoi(p_text);
  int data[4] = {};
  return n % 101 == 44 && n % 103 == 32 ? data[n] : 0;
} // partial:related conditions
int SparseInputSafe(const char *p_text)
{
  const int n = std::atoi(p_text);
  int data[4] = {};
  return n % 101 == 44 && n % 103 == 32 ? data[n & 3] : 0;
} // ok
int SharedSums(unsigned p_x, unsigned p_y)
{
  int *value = new int(1);
  delete value;
  for (int i = 0; i < 38; ++i)
  {
    p_x += p_y;
    p_y += p_x;
  }
  return p_x == 0 ? *value : 0;
} // CC001
int SharedSumsSafe(unsigned p_x, unsigned p_y)
{
  int *value = new int(1);
  for (int i = 0; i < 38; ++i)
  {
    p_x += p_y;
    p_y += p_x;
  }
  const int result = p_x == 0 ? *value : 0;
  delete value;
  return result;
} // ok
int RepeatedComparison(int p_x)
{
  for (int i = 0; i < 40; ++i)
  {
    p_x = (p_x == 2) + 1;
  }
  int data[2] = {};
  return data[p_x];
} // CC009
int RepeatedComparisonSafe(int p_x)
{
  for (int i = 0; i < 40; ++i)
  {
    p_x = (p_x == 2) + 1;
  }
  int data[3] = {};
  return data[p_x];
} // ok
int WeakAfterReset()
{
  auto owner = std::make_shared<int>(1);
  auto *raw = owner.get();
  const std::weak_ptr<int> observer = owner;
  owner.reset();
  return observer.expired() ? *raw : 0;
} // CC001
int WeakAfterResetGuarded()
{
  auto owner = std::make_shared<int>(1);
  auto *raw = owner.get();
  const std::weak_ptr<int> observer = owner;
  owner.reset();
  auto hold = observer.lock();
  return hold ? *raw : 0;
} // ok
int LastLockReleased()
{
  auto owner = std::make_shared<int>(1);
  const auto *raw = owner.get();
  std::weak_ptr<int> observer(owner);
  auto hold = observer.lock();
  owner.reset();
  hold.reset();
  return *raw;
} // CC001
int CopiedObserver()
{
  auto owner = std::make_shared<int>(1);
  auto *raw = owner.get();
  std::weak_ptr<int> observer = owner;
  auto copy = observer;
  observer.reset();
  auto hold = copy.lock();
  owner.reset();
  return *raw;
} // ok
int MovedObserver()
{
  auto owner = std::make_shared<int>(1);
  auto *raw = owner.get();
  std::weak_ptr<int> observer = owner;
  auto moved = std::move(observer);
  auto hold = observer.lock();
  owner.reset();
  return moved.expired() ? *raw : 0;
} // CC001
int ReassignedObserver()
{
  auto first = std::make_shared<int>(1);
  auto second = std::make_shared<int>(2);
  auto *raw = first.get();
  std::weak_ptr<int> observer = first;
  observer = second;
  auto hold = observer.lock();
  first.reset();
  return *raw;
} // CC001
int TemporaryLock()
{
  auto owner = std::make_shared<int>(1);
  auto *raw = owner.get();
  std::weak_ptr<int> observer = owner;
  (void)observer.lock();
  owner.reset();
  return *raw;
} // CC001
int UnknownObserver(std::weak_ptr<int> p_observer)
{
  return p_observer.expired();
} // skipped:unknown weak ownership
int EmptyObserver()
{
  std::weak_ptr<int> observer;
  auto owner = std::make_shared<int>(1);
  auto *raw = owner.get();
  owner.reset();
  return observer.expired() ? 0 : *raw;
} // ok
int SwappedObserver()
{
  auto owner = std::make_shared<int>(1);
  auto *raw = owner.get();
  std::weak_ptr<int> observer = owner, empty;
  observer.swap(empty);
  auto hold = empty.lock();
  owner.reset();
  return *raw;
} // ok
int WeakPromotionThrows()
{
  std::weak_ptr<int> observer;
  std::shared_ptr<int> owner(observer);
  return *owner;
} // skipped:throwing weak promotion
int ResetThroughObserverPointer()
{
  auto owner = std::make_shared<int>(1);
  auto *raw = owner.get();
  std::weak_ptr<int> observer = owner;
  auto *alias = &observer;
  (*alias).reset();
  auto hold = observer.lock();
  owner.reset();
  return *raw;
} // CC001
int ResetSelectedObserver(bool p_select)
{
  auto owner = std::make_shared<int>(1);
  auto *raw = owner.get();
  std::weak_ptr<int> observer = owner, empty;
  (p_select ? observer : empty).reset();
  auto hold = observer.lock();
  owner.reset();
  return *raw;
} // CC001
int KeepSelectedObserver(bool p_select)
{
  auto owner = std::make_shared<int>(1);
  auto *raw = owner.get();
  std::weak_ptr<int> observer = owner, other = owner;
  (p_select ? observer : other).reset();
  auto hold = (p_select ? other : observer).lock();
  owner.reset();
  return *raw;
} // ok
int LiveNullGroup()
{
  std::shared_ptr<int> owner(static_cast<int *>(nullptr));
  std::weak_ptr<int> observer = owner;
  auto *raw = new int(1);
  delete raw;
  return observer.expired() ? *raw : 0;
} // ok
int LastNullOwner()
{
  std::shared_ptr<int> owner;
  int *empty = nullptr;
  owner.reset(empty);
  std::weak_ptr<int> observer = owner;
  auto last = observer.lock();
  owner.reset();
  auto *raw = new int(1);
  delete raw;
  return !last && !observer.expired() ? *raw : 0;
} // CC001
int EmptyNullGroup()
{
  std::shared_ptr<int> owner(nullptr);
  std::weak_ptr<int> observer = owner;
  auto *raw = new int(1);
  delete raw;
  return observer.expired() ? *raw : 0;
} // CC001
int ResetThroughObserverArrow()
{
  auto owner = std::make_shared<int>(1);
  auto *raw = owner.get();
  std::weak_ptr<int> observer = owner;
  auto *alias = &observer;
  alias->reset();
  auto hold = observer.lock();
  owner.reset();
  return *raw;
} // CC001
int ResetNullGroup()
{
  std::shared_ptr<int> owner(static_cast<int *>(nullptr));
  std::weak_ptr<int> observer = owner;
  owner.reset();
  auto *raw = new int(1);
  delete raw;
  return observer.expired() ? *raw : 0;
} // CC001
bool DropsLastOwner(std::shared_ptr<int> p_owner)
{
  std::weak_ptr<int> observer = p_owner;
  p_owner.reset();
  return observer.expired();
} // skipped:unknown weak ownership
int TemporaryNullOwner()
{
  auto *raw = new int(1);
  delete raw;
  return DropsLastOwner(std::shared_ptr<int>(static_cast<int *>(nullptr))) ? *raw : 0;
} // CC001
int TemporaryStrongOwner()
{
  auto *raw = new int(1);
  delete raw;
  return DropsLastOwner(std::make_shared<int>(1)) ? *raw : 0;
} // CC001
int MovedIntoHelper()
{
  auto owner = std::make_shared<int>(1);
  auto *raw = owner.get();
  DropsLastOwner(std::move(owner));
  return *raw;
} // CC001
int CopiedIntoHelper()
{
  auto owner = std::make_shared<int>(1);
  auto *raw = owner.get();
  DropsLastOwner(owner);
  return *raw;
} // ok
int RetainedNullOwner()
{
  std::shared_ptr<int> owner(static_cast<int *>(nullptr));
  auto *raw = new int(1);
  delete raw;
  return DropsLastOwner(owner) ? *raw : 0;
} // ok
void AppendReading(std::vector<int> &p_values)
{
  p_values.push_back(3);
} // skipped:unknown vector storage
int AcrossAppend()
{
  std::vector<int> values{1, 2};
  int &first = values.front();
  AppendReading(values);
  return first;
} // CC001
int AcrossReservedAppend()
{
  std::vector<int> values{1, 2};
  values.reserve(3);
  int &first = values.front();
  AppendReading(values);
  return first;
} // ok
int AcrossReserve()
{
  std::vector<long> values(2, 1);
  auto *last = &values[1];
  auto &alias = values;
  alias.reserve(values.capacity() + 1);
  return *last;
} // CC001
int ReserveUnchanged()
{
  std::vector<long> values(2, 1);
  auto *last = &values[1];
  values.reserve(values.capacity());
  return *last;
} // ok
int AcrossResize()
{
  std::vector<int> values(1);
  auto *raw = values.data();
  values.resize(2);
  return *raw;
} // CC001
int AfterResize()
{
  std::vector<int> values(1);
  values.resize(2);
  auto *raw = values.data();
  return raw[1];
} // ok
int AfterClear()
{
  std::vector<int> values{3};
  int &last = values.back();
  values.clear();
  return last;
} // CC001
int RefreshedAfterClear()
{
  std::vector<int> values{3};
  values.clear();
  values.push_back(4);
  return values.back();
} // ok
int AfterVectorScope()
{
  int *raw;
  {
    std::vector<int> values(1);
    raw = values.data();
  }
  return *raw;
} // CC001
int OutsideSize()
{
  std::vector<int> values;
  values.reserve(4);
  values.push_back(1);
  return values[1];
} // CC009
int LastLiveElement()
{
  std::vector<int> values;
  values.reserve(4);
  values.push_back(1);
  return values[values.size() - 1];
} // ok
int EndOfVector()
{
  std::vector<int> values{1, 2};
  return *(values.data() + values.size());
} // CC009
int UnknownPosition(unsigned p_index)
{
  std::vector<int> values{1, 2};
  return values[p_index];
} // skipped:unknown vector index
void PackedBits()
{
  std::vector<bool> values(2);
} // skipped:unsupported vector element or allocator
void MissingTerminator()
{
  const std::string name = "gateway";
  auto *dest = new char[name.size()];
  std::strcpy(dest, name.c_str());
  delete[] dest;
} // CC009
void SpaceForTerminator()
{
  const std::string name = "gateway";
  auto *dest = new char[name.size() + 1];
  std::strcpy(dest, name.c_str());
  delete[] dest;
} // ok
int ConditionalGrowth()
{
  std::vector<int> values{1, 2};
  auto *first = values.data();
  if (values.back() == 2)
  {
    values.push_back(3);
  }
  return *first;
} // CC001
int SkippedGrowth()
{
  std::vector<int> values{1, 2};
  auto *first = values.data();
  if (values.back() == 1)
  {
    values.push_back(3);
  }
  return *first;
} // ok
int UpdateWithinCapacity()
{
  std::vector<int> values(2, 4);
  values.reserve(4);
  auto *first = values.data();
  values.push_back(7);
  *first += 2;
  if (values[0] != 6 || values.back() != 7)
  {
    values.reserve(10);
  }
  return *first;
} // ok
int ShrinkWithLivePrefix()
{
  std::vector<int> values(3);
  values.resize(2);
  return values[0];
} // skipped:unsupported vector resize
int EmptyVectorData()
{
  std::vector<int> values;
  return values.data() ? *values.data() : 0;
} // ok
int GrowthAfterIncrement()
{
  std::vector<int> values{1};
  auto *first = values.data();
  ++values[0];
  if (values.front() == 2)
  {
    values.push_back(3);
  }
  return *first;
} // CC001
int UpdateBeforeGrowth()
{
  std::vector<int> values{1};
  auto *first = values.data();
  values.back() += 2;
  if (values[0] == 1)
  {
    values.push_back(3);
  }
  return *first;
} // ok
void SetReading(int &p_value)
{
  p_value = 2;
} // ok
void WriteElementThroughHelper()
{
  std::vector<int> values{1};
  SetReading(values[0]);
} // skipped:indirect mutable argument
int PrefixReference()
{
  std::vector<int> values{1};
  int &first = ++values.front();
  values.push_back(3);
  return first;
} // CC001
int CompoundReference()
{
  std::vector<int> values{1};
  int &first = (values[0] += 2);
  values.push_back(3);
  return first;
} // CC001
int AssignmentReference()
{
  std::vector<int> values{1};
  int &first = (values.back() = 2);
  values.push_back(3);
  return first;
} // CC001
int AddressOfContainer()
{
  std::vector<int> values{1};
  auto *container = &values;
  values.push_back(2);
  return container->size();
} // skipped:address of vector object
int SequencedVectorElements()
{
  int x = 1;
  std::vector<int> values{x, ++x};
  return values[values[0]];
} // ok
int LargeZeroFill()
{
  std::vector<int> values(65);
  auto *first = values.data();
  if (values.back())
  {
    values.reserve(66);
  }
  return *first;
} // ok
int LargeZeroFillGrowth()
{
  std::vector<int> values(1);
  values.resize(100);
  auto *first = values.data();
  if (!values.back())
  {
    values.reserve(101);
  }
  return *first;
} // CC001
int LargeNonzeroFill()
{
  std::vector<int> values(100, 7);
  return values.back();
} // skipped:large vector fill
int IndexedAssignmentReference()
{
  std::vector<int> values{1};
  int &first = (values.data()[0] = 2);
  values.push_back(3);
  return first;
} // CC001
int CastElementCopy()
{
  std::vector<int> values{1};
  const int &copy = static_cast<int>(values.front());
  values.push_back(2);
  return copy;
} // ok
int SelectedElementReference()
{
  std::vector<int> values{1};
  int &selected = true ? values.front() : values.back();
  values.push_back(2);
  return selected;
} // CC001
int ReadBoundElement()
{
  std::vector<int> values{1};
  const int &past = values.data()[1];
  return past;
} // CC009
