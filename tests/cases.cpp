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
} // partial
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
} // skipped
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
