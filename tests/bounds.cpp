#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>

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
void CopyTooLong()
{
  char dest[4];
  std::strcpy(dest, "abcd");
} // CC009
void CopyFits()
{
  char dest[4];
  std::strcpy(dest, "abc");
} // ok
void FilledSource()
{
  char source[16], dest[8];
  std::memset(source, 'x', 15);
  source[15] = '\0';
  std::strcpy(dest, source);
} // CC009
void FilledSourceCut()
{
  char source[16], dest[8];
  std::memset(source, 'x', 15);
  source[7] = '\0';
  std::strcpy(dest, source);
} // ok
void AppendTooLong()
{
  char dest[8] = "abcd";
  std::strcat(dest, "efgh");
} // CC009
void AppendFits()
{
  char dest[8] = "abcd";
  std::strcat(dest, "efg");
} // ok
void AppendLimited()
{
  char dest[8] = "abcd";
  std::strncat(dest, "efghijk", 4);
} // CC009
void PaddedCopy()
{
  char dest[8];
  std::strncpy(dest, "ab", 9);
} // CC009
std::size_t MissingTerminator()
{
  char dest[4];
  std::strncpy(dest, "abcdef", 4);
  return std::strlen(dest);
} // CC009
std::size_t AddedTerminator()
{
  char dest[4];
  std::strncpy(dest, "abcdef", 3);
  dest[3] = '\0';
  return std::strlen(dest);
} // ok
void FormatTooLong()
{
  char dest[8];
  std::sprintf(dest, "%s-%d", "abcdef", 5);
} // CC009
void FormatLimited()
{
  char dest[8];
  std::snprintf(dest, sizeof dest, "%s-%d", "abcdef", 5);
} // ok
void FormatWrongLimit()
{
  char dest[8];
  std::snprintf(dest, 16, "%s", "abcdefgh");
} // CC009
void PrintUnterminated()
{
  char text[3] = {'a', 'b', 'c'};
  std::puts(text);
} // CC009
void DuplicateIndex()
{
  char *copy = ::strdup("abc");
  if (copy)
  {
    copy[4] = 'x';
    std::free(copy);
  }
} // CC009
void WalkText()
{
  char source[] = "abc";
  char dest[4];
  char *to = dest;
  for (const char *from = source; (*to = *from); ++from)
  {
    ++to;
  }
} // ok
void WalkTextTooFar()
{
  char source[] = "abcd";
  char dest[4];
  char *to = dest;
  for (const char *from = source; (*to = *from); ++from)
  {
    ++to;
  }
} // CC009
void PlaceTooSmall()
{
  alignas(8) char storage[4];
  auto *value = new (storage) long long(1);
} // CC009
void PlaceSecond()
{
  alignas(8) char storage[16];
  auto *value = new (storage + 8) long long(1);
} // ok
void PointerLoop()
{
  int data[4]{};
  for (int *p = data; p <= data + 4; ++p)
  {
    *p = 1;
  }
} // CC009
void PointerLoopEnd()
{
  int data[4]{};
  for (int *p = data; p != data + 4; ++p)
  {
    *p = 1;
  }
} // ok
int SumIndex()
{
  int data[4]{};
  int i = 2, j = 2;
  return data[i + j];
} // CC009
void ScanWidth()
{
  char word[4];
  if (std::sscanf("abcdef", "%3s", word) == 1)
  {
    std::puts(word);
  }
} // ok
void ScanWidthTooLarge()
{
  char word[4];
  std::sscanf("abcdef", "%4s", word);
} // CC009
void UncheckedIndex(const char *text)
{
  int data[8]{};
  int i = std::atoi(text);
  if (i >= 0)
  {
    data[i] = 1;
  }
} // CC009
void CheckedIndex(const char *text)
{
  int data[8]{};
  int i = std::atoi(text);
  if (i >= 0 && i < 8)
  {
    data[i] = 1;
  }
} // ok
void ParsedLength(const char *text)
{
  int value = 0, used = 0;
  if (std::sscanf(text, "%d%n", &value, &used) == 1 && text[used] == '\0')
  {
    value = used;
  }
} // ok
void LoopBelowCheckedLimit(int n)
{
  int data[8]{};
  if (n <= 8)
  {
    for (int i = 0; i < n; ++i)
    {
      data[i] = i;
    }
  }
} // partial:loop unrolling
void IndexPastEveryCheck(int n)
{
  int data[8]{};
  if (n >= 8)
  {
    data[n] = 1;
  }
} // CC009
int ScanBackToMarker()
{
  int values[5] = {42, 8, 15, 16, 23};
  int index = 4;
  while (values[index] != 42)
  {
    --index;
  }
  return index;
} // ok
int ScanBackPastStart()
{
  int values[5] = {4, 8, 15, 16, 23};
  int index = 4;
  while (values[index] != 42)
  {
    --index;
  }
  return index;
} // partial:loop unrolling+CC009
char shared_name[8];
int shared_table[4] = {1, 2, 3, 4};
void SetSharedName(const char *p_text)
{
  std::strncpy(shared_name, p_text, 7);
  shared_name[7] = 0;
}
void ShortenSharedName()
{
  SetSharedName("abcdefg");
  SetSharedName("a");
  std::strcat(shared_name, "bcdef");
} // ok
void ExtendSharedName()
{
  SetSharedName("abcdefg");
  std::strcat(shared_name, "h");
} // CC009
void ChangeSharedEntry()
{
  shared_table[1] = 5;
}
int IndexSharedEntry()
{
  int data[4] = {1, 2, 3, 4};
  shared_table[1] = 2;
  ChangeSharedEntry();
  return data[shared_table[1]];
} // CC009
int IndexRestoredEntry()
{
  int data[4] = {1, 2, 3, 4};
  ChangeSharedEntry();
  shared_table[1] = 3;
  return data[shared_table[1]];
} // ok
void ReleaseThroughSearch()
{
  char *text = static_cast<char *>(std::malloc(8));
  if (!text)
  {
    return;
  }
  std::strcpy(text, "a,b");
  char *found = std::strchr(text, 'a');
  std::free(found);
} // partial:symbolic offset
void WriteThroughSearch()
{
  char text[8] = "abc";
  char *found = std::strchr(text, 'c');
  if (found)
  {
    found[1] = 'd';
    found[2] = 0;
  }
  std::strcat(text, "efg");
} // partial:unknown string length
void GrowKeepsText()
{
  char *text = static_cast<char *>(std::malloc(8));
  if (!text)
  {
    return;
  }
  std::strcpy(text, "abcdefg");
  char *more = static_cast<char *>(std::realloc(text, 12));
  if (!more)
  {
    std::free(text);
    return;
  }
  std::strcat(more, "hijkl");
  std::free(more);
} // CC009
void MoveKeepsText()
{
  char text[8] = "xabcdef";
  std::memmove(text, text + 1, 7);
  std::strcat(text, "g");
} // ok
void MoveThenOverflow()
{
  char text[8] = "xabcdef";
  std::memmove(text, text + 1, 7);
  std::strcat(text, "gh");
} // CC009
void PadCharacter()
{
  char text[4];
  std::sprintf(text, "%4c", 'a');
} // CC009
void PadCharacterSafe()
{
  char text[5];
  std::sprintf(text, "%4c", 'a');
} // ok
void PatchLowByte()
{
  int data[4]{};
  int index = 0x102;
  *reinterpret_cast<char *>(&index) = 1;
  index -= 0x100;
  data[index] = 1;
} // ok
void PatchLowBytePast()
{
  int data[4]{};
  int index = 1;
  *reinterpret_cast<char *>(&index) = 4;
  data[index] = 1;
} // CC009
void CutThroughOffset()
{
  char text[8] = "abcdefg";
  int cut = 2;
  *(text + cut) = 0;
  std::strcat(text, "cdefg");
} // ok
