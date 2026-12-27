#include <compare>
#include <cstdlib>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>

int RawAlias()
{
  auto *p = new int{3};
  auto *q = p;
  delete p;
  p = nullptr;
  return *q;
} // CC001
int RawSafe()
{
  auto *p = new int{3};
  auto *q = p;
  const int x = *q;
  delete p;
  return x;
} // ok
void DoubleDelete()
{
  auto *p = new int{3};
  auto *q = p;
  delete p;
  delete q;
} // CC003
void ArrayMismatch()
{
  auto *p = new int[4];
  delete p;
} // CC005
void ArrayOk()
{
  auto *p = new int[4];
  delete[] p;
} // ok
void Stack()
{
  int n{};
  std::free(&n);
} // CC004
void Static()
{
  static int n{};
  std::free(&n);
} // CC004
void Interior()
{
  auto *p = new int[4];
  delete[] (p + 1);
} // CC004
void Base()
{
  auto *p = new int[4];
  delete[] ((p + 1) - 1);
} // ok
void BadFamily()
{
  auto *p = new int;
  std::free(p);
} // CC005
void FreeTwice()
{
  void *p = std::calloc(4, 4);
  auto q = p;
  std::free(p);
  std::free(q);
} // CC003
void Aligned()
{
  auto p = std::aligned_alloc(8, 16);
  std::free(p);
} // ok
void Leak(bool flag)
{
  int *p = new int;
  if (flag)
  {
    return;
  }
  delete p;
} // CC006
int *Transfer()
{
  return new int{8};
} // ok
int Null()
{
  int *p = new (std::nothrow) int{8};
  int x = *p;
  delete p;
  return x;
} // CC007
int Guarded()
{
  int *p = new (std::nothrow) int{8};
  if (!p)
  {
    return 0;
  }
  int x = *p;
  delete p;
  return x;
} // ok
int NullC()
{
  auto p = static_cast<int *>(std::malloc(8));
  *p = 1;
  std::free(p);
  return 0;
} // CC007
void ResizeLost()
{
  auto p = std::malloc(8);
  p = std::realloc(p, 16);
  std::free(p);
} // CC006
void ResizeOk()
{
  auto p = std::malloc(8);
  auto q = std::realloc(p, 16);
  if (q)
  {
    p = q;
  }
  std::free(p);
} // ok
void ResizeBad()
{
  auto p = static_cast<int *>(std::malloc(8));
  if (!p)
  {
    return;
  }
  auto q = std::realloc(p, 16);
  if (q)
  {
    *p = 2;
    std::free(q);
  }
  else
  {
    std::free(p);
  }
} // CC001
int SharedLast()
{
  auto p = std::make_shared<int>(4);
  auto q = p;
  auto r = p.get();
  p.reset();
  q.reset();
  return *r;
} // CC001
int SharedLive()
{
  auto p = std::make_shared<int>(4);
  auto q = p;
  auto r = p.get();
  p.reset();
  return *r;
} // ok
int SharedSelf()
{
  auto p = std::make_shared<int>(4);
  auto r = p.get();
  p = p;
  return *r;
} // ok
int ByRef()
{
  auto p = std::make_shared<int>(4);
  auto &q = p;
  auto r = p.get();
  q.reset();
  return *r;
} // CC001
int Direct()
{
  auto p = std::make_unique<int>(4);
  auto r = p.get();
  p.reset();
  return *r;
} // CC001
int MoveDead()
{
  auto p = std::make_unique<int>(4);
  const auto &r = *p;
  auto q = std::move(p);
  q.reset();
  return r;
} // CC001
int MoveSafe()
{
  auto p = std::make_unique<int>(4);
  const auto &r = *p;
  auto q = std::move(p);
  p.reset();
  return r;
} // ok
int SwapDead()
{
  auto p = std::make_unique<int>(4);
  auto q = std::make_unique<int>(5);
  auto r = p.get();
  std::swap(p, q);
  q.reset();
  return *r;
} // CC001
int SwapSafe()
{
  auto p = std::make_unique<int>(4);
  auto q = std::make_unique<int>(5);
  auto r = p.get();
  std::swap(p, q);
  p.reset();
  return *r;
} // ok
void Duplicate()
{
  auto p = new int;
  std::shared_ptr<int> a(p), b(p);
} // CC008
void Manual()
{
  auto p = std::make_shared<int>();
  delete p.get();
} // CC008
void Released()
{
  auto p = std::make_unique<int>();
  delete p.release();
} // ok
void Discard()
{
  auto p = std::make_unique<int>();
  p.release();
} // CC006
int Transition()
{
  auto p = std::make_unique<int>();
  auto r = p.get();
  std::shared_ptr<int> q(std::move(p));
  q.reset();
  return *r;
} // CC001
int TransitionOk()
{
  auto p = std::make_unique<int>();
  auto r = p.get();
  std::shared_ptr<int> q(std::move(p));
  p.reset();
  return *r;
} // ok
int *ReturnRaw()
{
  auto p = std::make_unique<int>(2);
  return p.get();
} // CC002
int ReturnValue()
{
  auto p = std::make_unique<int>(2);
  return *p;
} // ok
int *ReturnStack()
{
  int n{};
  return &n;
} // CC002
std::string_view ReturnView()
{
  std::string text = "test";
  return text;
} // CC002
char ViewDead()
{
  std::string_view v;
  {
    std::string s = "test";
    v = s;
  }
  return v.front();
} // CC001
char ViewAlive()
{
  const auto &s = std::string("test");
  std::string_view v = s;
  return v.front();
} // ok
int SpanDead()
{
  std::span<int> v;
  {
    int a[2]{};
    v = a;
  }
  return v[0];
} // CC001
int Guard(bool c)
{
  auto p = std::make_unique<int>();
  int *r = p.get();
  if (c)
  {
    p.reset();
  }
  if (!c)
  {
    return *r;
  }
  return 0;
} // ok
int GuardFail(bool c)
{
  auto p = std::make_unique<int>();
  int *r = p.get();
  if (c)
  {
    p.reset();
  }
  if (c)
  {
    return *r;
  }
  return 0;
} // CC001
void Helper(int *p, bool c)
{
  if (c)
  {
    delete p;
  }
} // ok
int CallBad(bool c)
{
  int *p = new int{1};
  Helper(p, c);
  if (c)
  {
    return *p;
  }
  delete p;
  return 0;
} // CC001
int CallGood(bool c)
{
  int *p = new int{1};
  Helper(p, c);
  if (!c)
  {
    int n = *p;
    delete p;
    return n;
  }
  return 0;
} // ok
void Opaque(const std::shared_ptr<int> &);
int Escape()
{
  auto p = std::make_shared<int>();
  auto r = p.get();
  Opaque(p);
  p.reset();
  return *r;
} // partial:opaque call
int Handler()
{
  int *r = nullptr;
  try
  {
    auto p = std::make_unique<int>();
    r = p.get();
    throw 1;
  }
  catch (...)
  {
    return *r;
  }
} // CC001
void Limit()
{
  while (true)
  {
  }
} // skipped:loop or control-flow limit
void ShortLoop()
{
  for (int i = 0; i < 4; ++i)
  {
    auto p = new int;
    delete p;
  }
} // ok
void LoopLeak()
{
  int *p = nullptr;
  for (int i = 0; i < 2; ++i)
  {
    p = new int;
  }
  delete p;
} // CC006
int LoopDead()
{
  int *q = nullptr;
  for (int i = 0; i < 2; ++i)
  {
    auto p = std::make_unique<int>();
    if (i == 0)
    {
      q = p.get();
    }
    else
    {
      return *q;
    }
  }
  return 0;
} // CC001
struct Object
{
  int value;
};
int Explicit()
{
  Object x{};
  x.~Object();
  return x.value;
} // CC001
int MemberRead()
{
  auto p = new Object{};
  delete p;
  return p->value;
} // CC001
int SharedConditional(bool b)
{
  auto p = std::make_shared<int>();
  auto r = p.get();
  std::shared_ptr<int> q;
  if (b)
  {
    q = p;
  }
  p.reset();
  if (b)
  {
    return *r;
  }
  return 0;
} // ok
int EarlyRelease()
{
  auto p = std::make_unique<int>();
  int *r = p.get();
  {
    auto q = std::move(p);
  }
  return *r;
} // CC001
void UniqueArray()
{
  std::unique_ptr<int> p(new int[3]);
} // CC005
void UniqueArrayGood()
{
  std::unique_ptr<int[]> p(new int[3]);
} // ok
void Adopt()
{
  std::unique_ptr<int> a(new int);
  std::unique_ptr<int> b(a.release());
} // ok
void Conditional(bool c)
{
  auto p = std::make_shared<int>();
  auto r = p.get();
  std::shared_ptr<int> q;
  if (c)
  {
    q = p;
  }
  p.reset();
  *r = 4;
} // CC001
int GuardNull()
{
  auto p = static_cast<int *>(std::malloc(8));
  if (p == nullptr)
  {
    return 0;
  }
  *p = 42;
  int n = *p;
  std::free(p);
  return n;
} // ok
struct Holder
{
  std::unique_ptr<int> owner;
};
int Field()
{
  Holder h{std::make_unique<int>(7)};
  auto r = h.owner.get();
  h.owner.reset();
  return *r;
} // CC001
int FieldLive()
{
  Holder h{std::make_unique<int>(7)};
  auto r = h.owner.get();
  return *r;
} // ok
void RefDelete()
{
  auto *p = new int;
  auto *&q = p;
  delete q;
  delete p;
} // CC003
void WrongStack()
{
  int *p = nullptr;
  std::free(&p);
} // CC004
int ReturnLeak()
{
  auto p = new int{7};
  return *p;
} // CC006
int MemberScope()
{
  int *r;
  {
    Holder h{std::make_unique<int>(7)};
    r = h.owner.get();
  }
  return *r;
} // CC001
void DetachAdopt()
{
  auto p = std::make_unique<int>();
  std::unique_ptr<int> q(p.release());
} // ok
void PlainCopy()
{
  int *p = new int{4};
  int x = *p;
  delete p;
  (void)x;
} // ok
void Output(int *&result)
{
  result = new int{9};
} // ok
void OutputConsumer()
{
  int *p = nullptr;
  Output(p);
  delete p;
} // ok
void OutputLeak()
{
  int *p = nullptr;
  Output(p);
} // CC006
void AdoptC()
{
  std::unique_ptr<int, decltype(&std::free)> p(static_cast<int *>(std::malloc(8)), &std::free);
} // ok
int ReadAfterC()
{
  auto p = static_cast<int *>(std::malloc(8));
  if (!p)
  {
    return 0;
  }
  std::unique_ptr<int, decltype(&std::free)> q(p, &std::free);
  q.reset();
  return *p;
} // CC001
int InnerField()
{
  Holder h;
  int *r = nullptr;
  {
    h.owner = std::make_unique<int>(7);
    r = h.owner.get();
  }
  return *r;
} // ok
struct Session
{
  std::unique_ptr<int> up;
  int *raw = nullptr;
  int *Init()
  {
    up = std::make_unique<int>();
    return up.get();
  } // ok
  void Save()
  {
    raw = new int{1};
  } // ok
};
int HeapMember()
{
  auto *h = new Holder{};
  h->owner = std::make_unique<int>();
  int *r = h->owner.get();
  delete h;
  return *r;
} // CC001
struct Box
{
  int *p;
};
void EmptyBox()
{
  Box *b = new Box{};
  delete b->p;
  delete b;
} // ok
void BoxAlias()
{
  Box *p = new Box{};
  Box *q = p;
  p->p = new int{1};
  delete q->p;
  delete p;
} // ok
void CopyBox()
{
  Box a{new int{1}};
  Box b = a;
  delete b.p;
} // ok
std::string MakeStr()
{
  std::string s = "hello";
  return s;
} // ok
char StringResult()
{
  std::string s = MakeStr();
  return s[0];
} // ok
char StringTemporary()
{
  return MakeStr()[0];
} // ok
char BorrowResult()
{
  std::string_view v = MakeStr();
  return v[0];
} // CC001
struct FreeDeleter
{
  void operator()(void *p) const
  {
    std::free(p);
  } // ok
};
void Custom()
{
  std::unique_ptr<int, FreeDeleter> p(static_cast<int *>(std::malloc(8)));
} // skipped:custom deleter
void ReuseC()
{
  std::unique_ptr<int, decltype(&std::free)> p(static_cast<int *>(std::malloc(8)), &std::free);
  p.reset(static_cast<int *>(std::malloc(16)));
} // ok
void MaybeFree(int *p, bool destroy = false)
{
  if (destroy)
  {
    delete p;
  }
} // ok
void AlwaysFree(int *p, bool destroy = true)
{
  if (destroy)
  {
    delete p;
  }
} // ok
int DefaultFalse()
{
  int *p = new int{4};
  MaybeFree(p);
  int x = *p;
  delete p;
  return x;
} // ok
void DefaultTrue()
{
  int *p = new int;
  AlwaysFree(p);
} // ok
void Postfix()
{
  int *p = new int[4];
  int *q = p++;
  delete[] q;
} // ok
int PostfixTest()
{
  int *p = new int{1};
  int i = 0;
  if (i++ == 0)
  {
    delete p;
  }
  return *p;
} // CC001
int NullLeft()
{
  auto p = static_cast<int *>(std::malloc(8));
  if (nullptr == p)
  {
    return 0;
  }
  *p = 42;
  int n = *p;
  std::free(p);
  return n;
} // ok
int SmartNull()
{
  std::unique_ptr<int> p(new (std::nothrow) int{5});
  if (p == nullptr)
  {
    return 0;
  }
  return *p;
} // ok
int SmartNonNull()
{
  std::unique_ptr<int> p(new (std::nothrow) int{5});
  if (nullptr != p)
  {
    return *p;
  }
  return 0;
} // ok
struct Saver
{
  std::shared_ptr<int> kept;
  explicit Saver(std::shared_ptr<int> s) : kept(std::move(s))
  {
  } // ok
};
int SaveOwner()
{
  auto p = std::make_shared<int>();
  auto r = p.get();
  Saver save(p);
  p.reset();
  return *r;
} // partial:opaque call
int WeakOwner()
{
  auto p = std::make_shared<int>();
  auto r = p.get();
  std::weak_ptr<int> w = p;
  auto s = w.lock();
  p.reset();
  return *r;
} // partial:opaque call
int LaterArg()
{
  int *p = new int{65};
  delete p;
  std::string s(1, static_cast<char>(*p));
  return s[0];
} // CC001
void Indirect(int **out)
{
  *out = new int{5};
} // partial:indirect store
int *saved;
void SwapGlobal()
{
  int *p = new int{5};
  std::swap(saved, p);
} // ok
int MutateFlag(bool c)
{
  auto p = std::make_unique<int>();
  int *r = p.get();
  bool *cp = &c;
  if (c)
  {
    p.reset();
  }
  *cp = false;
  if (!c)
  {
    return *r;
  }
  return 0;
} // CC001
int IndexUse(int *a)
{
  auto p = new int{0};
  delete p;
  return a[*p];
} // CC001
int WhileOwner()
{
  int *r = nullptr;
  while (auto p = std::make_unique<int>(7))
  {
    r = p.get();
    break;
  }
  return *r;
} // CC001
int ForOwner()
{
  int *r = nullptr;
  for (; auto p = std::make_unique<int>(7);)
  {
    r = p.get();
    break;
  }
  return *r;
} // CC001
int *ParamAddress(int x)
{
  return &x;
} // CC002
void ParamFree(int x)
{
  std::free(&x);
} // CC004
std::string_view ParamView(std::string s)
{
  return s;
} // CC002
std::unique_ptr<int> *OwnerAddress()
{
  std::unique_ptr<int> p;
  return &p;
} // CC002
void OwnerFree()
{
  std::unique_ptr<int> p;
  std::free(&p);
} // CC004
int InvalidResize()
{
  int *p = new int;
  auto *q = static_cast<int *>(std::realloc(p, 16));
  if (!q)
  {
    return *p;
  }
  return *q;
} // CC005
int StaleResize()
{
  auto p = static_cast<int *>(std::malloc(8));
  if (!p)
  {
    return 0;
  }
  std::free(p);
  auto q = std::realloc(p, 16);
  if (!q)
  {
    return *p;
  }
  std::free(q);
  return 0;
} // CC003
void ZeroResize()
{
  auto p = std::malloc(8);
  size_t zero = 0;
  auto q = std::realloc(p, zero);
  std::free(q);
} // skipped:zero size realloc
void BorrowDelete()
{
  auto p = std::make_unique<int>();
  delete p.get();
} // CC008
void ClearAlias()
{
  auto p = new int;
  auto q = p;
  delete p;
  q = nullptr;
} // ok
int BeforeDestroy()
{
  Object obj{};
  int n = obj.value;
  obj.~Object();
  return n;
} // ok
int OuterOwner()
{
  auto p = std::make_unique<int>();
  auto r = p.get();
  try
  {
    throw 1;
  }
  catch (...)
  {
    return *r;
  }
} // ok
void UnknownFree(int *);
int UnclearAccess()
{
  int *p = new int{5};
  UnknownFree(p);
  return *p;
} // partial:opaque call
int *UnclearReturn()
{
  auto p = std::make_shared<int>();
  Opaque(p);
  return p.get();
} // partial:opaque call
void UnclearDouble()
{
  int *p = new int;
  UnknownFree(p);
  delete p;
} // partial:opaque call
void UnclearInterior(int n)
{
  auto p = new int[8];
  delete[] (p + n);
} // partial:symbolic offset
void UnclearFamily()
{
  auto p = new int;
  UnknownFree(p);
  std::free(p);
} // partial:opaque call
void UnclearLeak()
{
  UnknownFree(new int);
} // partial:opaque call
void UnclearFailure(size_t n)
{
  auto p = std::realloc(nullptr, n);
  std::free(p);
} // skipped:unknown realloc size
void UnclearOwner()
{
  auto p = std::make_shared<int>();
  std::shared_ptr<int> q(p, p.get());
} // skipped:custom deleter or aliasing constructor
void AfterReset()
{
  auto p = std::make_unique<int>();
  int *q = new int;
  p.reset();
  if (!p)
  {
    delete q;
  }
} // ok
void UnknownCtor()
{
  auto p = std::make_shared<int>(3);
  auto r = p.get();
  const auto &holder = Saver(p);
  p.reset();
  *r = 2;
} // partial:opaque call
int ReadBoxHeap()
{
  Box *b = new Box{new int{5}};
  Box *alias = b;
  auto p = alias->p;
  delete b;
  int n = *p;
  delete p;
  return n;
} // ok
int MakerField()
{
  auto h = std::make_unique<Holder>();
  h->owner = std::make_unique<int>();
  auto r = h->owner.get();
  h.reset();
  return *r;
} // CC001
int RetainedField()
{
  Holder h;
  h.owner = std::make_unique<int>();
  auto q = std::move(h.owner);
  return *q;
} // ok
void KnownStore()
{
  int *p = nullptr;
  auto pp = &p;
  *pp = new int;
  delete p;
} // ok
int *LoadAddress()
{
  int *p = new int{5};
  int **ptr = &p;
  return *ptr;
} // ok
int StaleLoad()
{
  int *p = new int{5};
  int **ptr = &p;
  auto q = *ptr;
  delete p;
  return *q;
} // CC001
int *UnknownLoad(int **ptr)
{
  return *ptr;
} // partial:indirect load
struct BaseRaw
{
  int *a;
};
struct DerivedRaw : BaseRaw
{
  int *b;
};
void DistinctFields()
{
  DerivedRaw d;
  d.a = new int{1};
  d.b = new int{2};
  delete d.a;
  delete d.b;
} // ok
void DerivedHeap()
{
  auto d = new DerivedRaw{{new int{1}}, new int{2}};
  delete d->a;
  delete d->b;
  delete d;
} // ok
struct BaseOwner
{
  std::unique_ptr<int> a;
};
struct DerivedOwner : BaseOwner
{
  std::unique_ptr<int> b;
};
int DistinctOwners()
{
  DerivedOwner d;
  d.a = std::make_unique<int>(3);
  auto r = d.a.get();
  d.b = std::make_unique<int>();
  return *r;
} // ok
void FreeFieldAddr()
{
  Box b{static_cast<int *>(std::malloc(8))};
  std::free(&b.p);
} // CC004
int **ReturnFieldAddr()
{
  Box b{nullptr};
  return &b.p;
} // CC002
std::unique_ptr<int> *ReturnOwnerFieldAddr()
{
  Holder h;
  return &h.owner;
} // CC002
struct TwoInts
{
  int x;
  int y;
};
void HeapInterior()
{
  TwoInts *s = new TwoInts{1, 2};
  delete &s->y;
} // CC004
int ReadIndirectField()
{
  Box b{new int{1}};
  auto pp = &b.p;
  auto q = *pp;
  delete b.p;
  return *q;
} // CC001
void ReinitOut(int **);
int ReadReinit()
{
  auto p = new int;
  delete p;
  ReinitOut(&p);
  return *p;
} // partial:opaque call
void DeleteReinit()
{
  auto p = new int;
  delete p;
  ReinitOut(&p);
  delete p;
} // partial:opaque call
struct OwningBox
{
  int *p = nullptr;
  ~OwningBox()
  {
    delete p;
  } // ok
};
void UserDtorBox()
{
  OwningBox b;
  b.p = new int{5};
} // partial:user destructor
void FreeBox(Box b)
{
  delete b.p;
} // ok
void PassBox()
{
  Box b{new int{5}};
  FreeBox(b);
} // ok
int ReadAfterBox()
{
  Box b{new int{5}};
  FreeBox(b);
  return *b.p;
} // CC001
void AssignResult()
{
  int *p = nullptr;
  int **pp = &p;
  int *q = (*pp = new int{5});
  delete q;
} // ok
void AssignOwnerViaPtr()
{
  auto p = std::make_unique<int>();
  auto pp = &p;
  *pp = std::make_unique<int>(6);
} // ok
int OwnerViaPtr()
{
  auto p = std::make_unique<int>(5);
  auto pp = &p;
  auto r = (*pp).get();
  p.reset();
  return *r;
} // CC001
int AliasOwnerViaPtr()
{
  Holder h;
  h.owner = std::make_unique<int>();
  auto pp = &h.owner;
  auto r = (*pp).get();
  h.owner.reset();
  return *r;
} // CC001
void NullableNew()
{
  auto b = new (std::nothrow) Box{nullptr};
  if (!b)
  {
    return;
  }
  delete b;
} // ok
void NullableNested()
{
  auto b = new (std::nothrow) Box{new int{2}};
  if (!b)
  {
    return;
  }
  delete b->p;
  delete b;
} // ok
void ResetBadAfterNull()
{
  std::unique_ptr<int, decltype(&std::free)> p(static_cast<int *>(std::malloc(8)), &std::free);
  p = nullptr;
  p.reset(new int{5});
} // CC005
void ResetAfterNull()
{
  std::unique_ptr<int, decltype(&std::free)> p(static_cast<int *>(std::malloc(8)), &std::free);
  p = nullptr;
  p.reset(static_cast<int *>(std::malloc(16)));
} // ok
auto SpaceshipLeft(int x)
{
  return 0 <=> x;
} // partial:three-way comparison
auto SpaceshipRight(int x)
{
  return x <=> 0;
} // partial:three-way comparison
struct Incomplete;
void ExternDeclaration()
{
  extern Incomplete thing;
} // ok
