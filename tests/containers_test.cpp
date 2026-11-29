// Buffer and List semantics, aliasing, and large-block allocation.
#include "../containers.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
using namespace slippack;

static size_t checks = 0;
static void check(bool ok, const char *why) {
  if (!ok) {
    fprintf(stderr, "containers test: %s\n", why);
    abort();
  }
  ++checks;
}

struct Defaults {
  uint32_t value = 77;
  uint8_t tag = 5;
};

static void buffer_basics() {
  Buffer<uint32_t> zeros(1000);
  bool all_zero = true;
  for (auto v : zeros) {
    all_zero &= v == 0;
  }
  check(all_zero, "sized construction zero-fills");
  zeros.resize(10);
  zeros.resize(2000);
  check(zeros[9] == 0 && zeros[10] == 0 && zeros[1999] == 0, "regrowth zero-fills");

  Buffer<Defaults> defaults(3);
  check(defaults[2].value == 77 && defaults[2].tag == 5, "member initializers run");

  Buffer<uint8_t> filled(5, 9);
  check(filled.size() == 5 && filled[4] == 9, "count and value");
  Buffer<uint8_t> list{1, 2, 3};
  check(list.size() == 3 && list[2] == 3, "initializer list");
  Buffer<uint8_t> uninit(64, uninitialized);
  check(uninit.size() == 64 && uninit.capacity() >= 64, "uninitialized construction");

  Buffer<uint8_t> copy = list;
  check(copy == list && copy.data() != list.data(), "copy");
  Buffer<uint8_t> moved = std::move(copy);
  check(moved == list && copy.empty() && !copy.data(), "move");
  copy = moved;
  check(copy == list, "copy assignment");
  copy = {};
  check(copy.empty(), "brace assignment empties");

  Buffer<int> values;
  for (int i = 0; i < 1000; ++i) {
    values.push_back(i);
  }
  values.insert(values.begin() + 10, 3, -1);
  check(values.size() == 1003 && values[9] == 9 && values[10] == -1 && values[13] == 10,
        "insert count");
  values.erase(values.begin() + 10, values.begin() + 13);
  check(values.size() == 1000 && values[10] == 10, "erase range");
  values.erase(values.begin());
  check(values.front() == 1 && values.back() == 999, "erase front");
  values.insert(values.begin(), 0);
  check(values.front() == 0 && values.size() == 1000, "insert value");
  check(erase_if(values, [](int v) { return v % 2; }) == 500 && values[1] == 2, "erase_if");

  Buffer<uint8_t> empty;
  empty.insert(empty.end(), empty.begin(), empty.end());
  empty.insert(empty.begin(), size_t(0), uint8_t(1));
  empty.erase(empty.begin(), empty.end());
  check(empty.empty(), "empty edits");

  Buffer<uint8_t> reversed{1, 2, 3, 4};
  Buffer<uint8_t> out;
  out.insert(out.end(), reversed.rbegin(), reversed.rend());
  check(out == Buffer<uint8_t>{4, 3, 2, 1}, "reverse iterator insert");
  out.shrink_to_fit();
  check(out.capacity() == 4, "shrink_to_fit");
}

static void buffer_aliasing() {
  Buffer<uint64_t> values{1, 2, 3};
  while (values.size() < 4096) {
    values.push_back(values[0]); // reallocates while referencing an element
  }
  check(values[4095] == 1, "push_back from own element");

  Buffer<uint8_t> bytes{1, 2, 3, 4, 5};
  bytes.insert(bytes.begin() + 1, bytes.begin(), bytes.end());
  check(bytes == Buffer<uint8_t>{1, 1, 2, 3, 4, 5, 2, 3, 4, 5}, "insert own range");
  bytes.assign(bytes.begin() + 2, bytes.begin() + 5);
  check(bytes == Buffer<uint8_t>{2, 3, 4}, "assign own range");
  bytes.resize(100, bytes[0]);
  check(bytes[99] == 2, "resize from own element");
  bytes.reserve(bytes.size());
  bytes.insert(bytes.end(), bytes.begin(), bytes.begin() + 3);
  check(bytes.size() == 103 && bytes[100] == 2 && bytes[102] == 4, "append own range");
}

static void large_blocks() {
  size_t huge = memory::huge_page_size();
  size_t big = huge ? huge * 3 + 12345 : (size_t(8) << 20);
  Buffer<uint8_t> zeros(big);
  bool all_zero = true;
  for (size_t i = 0; i < big; i += 4093) {
    all_zero &= zeros[i] == 0;
  }
  check(all_zero && zeros[big - 1] == 0, "large zero-fill");
  if (huge) {
    check(reinterpret_cast<uintptr_t>(zeros.data()) % huge == 0, "huge-page alignment");
    check(zeros.capacity() % huge == 0, "whole huge pages");
  }
  std::memset(zeros.data(), 0xab, big);
  uint8_t *first = zeros.data();
  zeros = Buffer<uint8_t>();
  // A freed mapping is reused, so a new zero-filled buffer must be cleared.
  Buffer<uint8_t> again(big);
  if (huge) {
    check(again.data() == first, "mapping reuse");
  }
  check(again[0] == 0 && again[big / 2] == 0 && again[big - 1] == 0, "reused block zero-filled");

  // Blocks of at most half a large unit come from operator new.
  {
    Buffer<uint8_t> medium(100 << 10, uninitialized);
    check(!memory::mapped(medium.capacity()) && medium.capacity() == (100u << 10),
          "medium blocks are not mapped");
  }

  // Element sizes that do not divide a huge page still release whole mappings.
  struct Odd {
    uint8_t bytes[12];
  };
  for (int round = 0; round < 3; ++round) {
    size_t whole;
    {
      Buffer<Odd> odd(big / sizeof(Odd) + 7);
      odd.back().bytes[11] = 1;
      size_t bytes = odd.capacity() * sizeof(Odd);
      whole = huge ? (bytes + huge - 1) / huge * huge : bytes;
      check(bytes + sizeof(Odd) > whole, "odd element capacity fills the mapping");
    }
    // Reuse the released mapping at its full length; a wrong length faults.
    Buffer<uint8_t> reuse(whole, uninitialized);
    std::memset(reuse.data(), round, whole);
    check(reuse[whole - 1] == uint8_t(round), "odd element mapping reuse");
  }

  // Growth across the huge-page threshold keeps contents.
  Buffer<uint32_t> growing;
  for (uint32_t i = 0; i < (3u << 20); ++i) {
    growing.push_back(i);
  }
  check(growing[0] == 0 && growing[(3u << 20) - 1] == (3u << 20) - 1, "growth across threshold");
  growing.shrink_to_fit();
  check(growing.size() == (3u << 20) && growing.back() == (3u << 20) - 1, "large shrink_to_fit");
}

struct Counted {
  static inline int live = 0;
  std::string text;
  explicit Counted(std::string value = "x") : text(std::move(value)) { ++live; }
  Counted(const Counted &other) : text(other.text) { ++live; }
  Counted(Counted &&other) noexcept : text(std::move(other.text)) { ++live; }
  Counted &operator=(const Counted &) = default;
  Counted &operator=(Counted &&) noexcept = default;
  ~Counted() { --live; }
};

struct Pinned {
  std::atomic<int> value{3};
};

static void lists() {
  {
    List<Counted> items;
    for (int i = 0; i < 100; ++i) {
      items.emplace_back(std::to_string(i));
    }
    check(Counted::live == 100 && items[99].text == "99", "emplace_back");
    items.emplace_back(items[0]); // aliasing argument during growth
    check(items.back().text == "0", "emplace_back from own element");
    items.insert(items.begin() + 1, Counted("inserted"));
    check(items[1].text == "inserted" && items[2].text == "1", "insert");
    items.erase(items.begin() + 1);
    check(items[1].text == "1" && Counted::live == 101, "erase");
    List<Counted> copy = items;
    check(copy.size() == items.size() && copy[50].text == "50" && Counted::live == 202, "copy");
    List<Counted> moved = std::move(copy);
    check(copy.empty() && moved[50].text == "50" && Counted::live == 202, "move");
    moved.resize(10);
    check(moved.size() == 10 && Counted::live == 111, "shrink resize");
    moved.resize(12);
    check(moved[11].text == "x" && Counted::live == 113, "grow resize");
    moved.clear();
    check(Counted::live == 101, "clear");
    check(erase_if(items, [](const Counted &c) { return c.text.size() == 1; }) == 11,
          "List erase_if");
  }
  check(Counted::live == 0, "destruction");

  List<Pinned> pinned(4);
  check(pinned.size() == 4 && pinned[3].value == 3, "sized non-movable");
  List<std::unique_ptr<int>> owners;
  owners.push_back(std::make_unique<int>(5));
  owners.emplace_back(new int(6));
  check(*owners[0] == 5 && *owners[1] == 6, "move-only elements");
  List<std::string> strings{"a", "b"};
  check(strings == List<std::string>{"a", "b"}, "List equality");
}

int main() {
  buffer_basics();
  buffer_aliasing();
  large_blocks();
  lists();
  printf("containers: %zu checks passed\n", checks);
}
