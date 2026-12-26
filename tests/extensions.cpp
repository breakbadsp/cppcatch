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
