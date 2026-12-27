#include <cstdlib>
#include <cstring>
#include <memory>

int StackOverflowRead()
{
  int a[4]{};
  return a[4];
} // CC009
int StackUnderflow()
{
  int a[4]{};
  return a[-1];
} // CC009
void StackEnd()
{
  int a[4]{};
  int *end = &a[4];
  a[3] = 1;
} // ok
void HeapAlias()
{
  int *a = new int[4]{};
  auto b = a + 2;
  b[2] = 4;
  delete[] a;
} // CC009
void HeapAliasSafe()
{
  int *a = new int[4]{};
  auto b = a + 2;
  b[1] = 4;
  delete[] a;
} // ok
void MallocWidth()
{
  int *p = static_cast<int *>(std::malloc(sizeof(int) - 1));
  if (!p)
  {
    return;
  }
  *p = 1;
  std::free(p);
} // CC009
void CallocEnd()
{
  int *p = static_cast<int *>(std::calloc(4, sizeof(int)));
  if (!p)
  {
    return;
  }
  p[3] = 1;
  std::free(p);
} // ok
void Resize()
{
  int *p = static_cast<int *>(std::realloc(nullptr, 2 * sizeof(int)));
  if (!p)
  {
    return;
  }
  p[2] = 1;
  std::free(p);
} // CC009
void ArrayOwner()
{
  auto data = std::make_unique<int[]>(3);
  data[3] = 42;
} // CC009
void BulkStore()
{
  char data[3]{};
  std::memset(data, 1, 4);
} // CC009
void BulkRead()
{
  char src[3]{}, dst[5]{};
  std::memcpy(dst, src, 5);
} // CC009
void BulkSafe()
{
  char src[5]{}, dst[5]{};
  std::memmove(dst + 1, src, 4);
} // ok
void LoopOverflow()
{
  char a[4]{};
  for (int i = 0; i <= 4; ++i)
  {
    a[i] = 0;
  }
} // CC009
void LoopInRange()
{
  char a[4]{};
  for (int i = 0; i < 4; ++i)
  {
    a[i] = 0;
  }
} // ok
enum class Choice
{
  keep,
  release
};
int Fallthrough()
{
  int *p = new int(3);
  switch (Choice::keep)
  {
  case Choice::keep:
    [[fallthrough]];
  case Choice::release:
    delete p;
    break;
  }
  return *p;
} // CC001
int DefaultArm()
{
  int *p = new int(3);
  switch (7)
  {
  default:
    break;
  case 1:
    delete p;
    break;
  }
  int x = *p;
  delete p;
  return x;
} // ok
void ConditionalRelease(int key)
{
  int *p = new int(3);
  switch (key)
  {
  case 0:
  case 1:
    delete p;
    break;
  default:
    delete p;
    return;
  }
  delete p;
} // CC003
void Cleanup()
{
  int *p = nullptr;
  switch (1)
  {
  case 1:
  {
    auto q = std::make_unique<int>(1);
    p = q.get();
    break;
  }
  }
  *p = 5;
} // CC001
int UnbracedCase()
{
  int *p = new int(1);
  switch (0)
  case 0:
  default:
    delete p;
  return *p;
} // CC001
void SwitchContinue()
{
  int a[2]{};
  for (int i = 0; i < 3; ++i)
  {
    switch (i)
    {
    case 2:
      continue;
    default:
      break;
    }
    a[i] = 1;
  }
} // ok
void NonzeroCase(int key)
{
  int *p = new int(3);
  switch (key)
  {
  case 1:
    delete p;
    break;
  default:
    delete p;
    return;
  }
  if (!key)
  {
    delete p;
  }
} // ok
void NarrowedIndex()
{
  char values[2]{};
  values[static_cast<unsigned char>(256)] = 1;
} // ok
void NarrowedVariable()
{
  int n = 256;
  auto count = static_cast<unsigned char>(n);
  char values[2]{};
  values[count] = 1;
} // ok
void NarrowedOffset()
{
  char values[2]{};
  auto *p = values + static_cast<unsigned char>(256);
  *p = 1;
} // ok
void NarrowedCondition()
{
  char values[2]{};
  if (static_cast<unsigned char>(256) == 0)
  {
    return;
  }
  values[2] = 1;
} // ok
void NarrowedOutside()
{
  int n = 258;
  auto count = static_cast<unsigned char>(n);
  char values[2]{};
  values[count] = 1;
} // CC009
int CompoundIndex()
{
  int data[4]{};
  int i = 10;
  i -= 8;
  return data[i];
} // ok
int CompoundOutside()
{
  int data[4]{};
  int i = 3;
  i += 1;
  return data[i];
} // CC009
int MaskIndex()
{
  int data[4]{};
  int i = 5;
  i &= 3;
  return data[i];
} // ok
int CompoundOps()
{
  int data[4]{};
  int i = 50;
  i %= 36;
  i /= 2;
  i >>= 1;
  i ^= 2;
  return data[i];
} // ok
void AdjustedPointer()
{
  char data[8]{};
  auto *p = data + 8;
  p -= 4;
  std::memset(p, 0, 4);
} // ok
void AdjustedOutside()
{
  char data[8]{};
  auto *p = data + 8;
  p -= 3;
  std::memset(p, 0, 4);
} // CC009
int WrappedIndex()
{
  int data[4]{};
  unsigned char index = 255;
  ++index;
  return data[index];
} // ok
int WrappedOutside()
{
  int data[255]{};
  unsigned char index = 0;
  --index;
  return data[index];
} // CC009
void SetIndex(int &);
int RewrittenIndex()
{
  int data[4]{};
  int i = 10;
  SetIndex(i);
  return data[i];
} // partial:opaque call
int ClearedIndex()
{
  int data[4]{};
  int i = 10;
  std::memset(&i, 0, sizeof i);
  return data[i];
} // ok
int CopiedIndex()
{
  int data[4]{};
  int i = 10;
  int j = 0;
  std::memcpy(&i, &j, sizeof i);
  return data[i];
} // ok
int EmptyCopy()
{
  int data[4]{};
  int i = 4;
  std::memset(&i, 0, 0);
  return data[i];
} // CC009
int RowOffset()
{
  int data[2][3]{};
  return data[1][5];
} // CC009
int RowEnd()
{
  int data[2][3]{};
  return data[1][2];
} // ok
void ExhaustiveChoice(Choice choice)
{
  auto *p = new int;
  switch (choice)
  {
  case Choice::keep:
    delete p;
    break;
  case Choice::release:
    delete p;
    break;
  }
} // partial:unnamed enum value
void MissingChoice(Choice choice)
{
  auto *p = new int;
  switch (choice)
  {
  case Choice::keep:
    delete p;
    break;
  }
} // CC006
void SwitchAndIf(int key)
{
  auto *p = new int;
  switch (key)
  {
  case 1:
    delete p;
    break;
  }
  if (key != 1)
  {
    delete p;
  }
} // ok
void RepeatedRelease(int key)
{
  auto *p = new int;
  switch (key)
  {
  case 1:
    delete p;
    break;
  default:
    delete p;
    return;
  }
  if (key == 1)
  {
    delete p;
  }
} // CC003
void ShiftedSwitch(int key)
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
void CopyTerminator()
{
  char source[] = "abc";
  char dest[4]{};
  const auto n = std::strlen(source);
  for (std::size_t i = 0; i < n + 1; ++i)
  {
    dest[i] = source[i];
  }
} // ok
void ShortCopy()
{
  char source[] = "abc";
  char dest[3]{};
  const auto n = std::strlen(source);
  for (std::size_t i = 0; i < n + 1; ++i)
  {
    dest[i] = source[i];
  }
} // CC009
