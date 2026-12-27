#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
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
} // partial:unknown receiver+CC001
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
} // partial:array element initialization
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
} // partial:array element initialization
