#pragma once
// Owning contiguous containers. Buffer<T> holds trivially copyable values: it
// grows with memcpy, offers uninitialized resizing, and takes large blocks
// from memory::allocate. List<T> holds every other object type.
#include <algorithm>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>
#if defined(__linux__)
#include <cstdio>
#include <malloc.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace slippack {
namespace memory {
struct Block {
  void *data;
  size_t bytes;
};

// On Linux, a block larger than half a large unit is an anonymous mapping of
// whole units. The unit is the transparent huge page size when huge pages are
// available; the mapping is then huge-page-aligned and advised MADV_HUGEPAGE,
// so filling a replay-sized buffer takes one page fault per 2 MiB instead of
// one per 4 KiB. A released mapping goes onto the free list for its size,
// linked through the block itself, until kCacheBytes are cached, so repeated
// work in one process reuses memory that is already faulted in. Smaller
// blocks, which glibc's heap reuses well, and other platforms use operator
// new. Containers release a block with the exact size allocate returned,
// which identifies the block's origin.
constexpr size_t kPage = 4096;
constexpr size_t kCacheBytes = size_t(256) << 20;
constexpr size_t kLargeClasses = 32;

inline bool page_size_supported() {
#if defined(__linux__)
  static const bool supported = sysconf(_SC_PAGESIZE) == long(kPage);
  return supported;
#else
  return false;
#endif
}

inline size_t huge_page_size() {
#if defined(__linux__)
  static const size_t size = [] {
    if (!page_size_supported()) {
      return size_t(0);
    }
    char mode[128] = {};
    if (FILE *file = std::fopen("/sys/kernel/mm/transparent_hugepage/enabled", "r")) {
      mode[std::fread(mode, 1, sizeof(mode) - 1, file)] = 0;
      std::fclose(file);
    }
    unsigned long long huge = 0;
    if (FILE *file = std::fopen("/sys/kernel/mm/transparent_hugepage/hpage_pmd_size", "r")) {
      if (std::fscanf(file, "%llu", &huge) != 1) {
        huge = 0;
      }
      std::fclose(file);
    }
    bool usable = (std::strstr(mode, "[always]") || std::strstr(mode, "[madvise]")) &&
                  huge >= 64 * kPage && huge <= (size_t(1) << 30) && std::has_single_bit(huge);
    return usable ? size_t(huge) : size_t(0);
  }();
  return size;
#else
  return 0;
#endif
}

// Large blocks are multiples of this size.
inline size_t large_unit() {
  size_t huge = huge_page_size();
  return huge ? huge : size_t(2) << 20;
}

inline bool mapping_available() {
#if defined(__linux__)
  static const bool available = [] {
    if (!page_size_supported()) {
      return false;
    }
#if defined(__GLIBC__)
    // glibc raises its mmap and trim thresholds as a program frees large
    // mapped chunks; medium blocks then stay on its heap and are reused.
    // Large blocks never reach glibc here, so it would keep trimming its heap
    // and faulting the same memory in again (6.5x the page faults when
    // decoding 112 replays four times). Set the values it would have reached:
    // blocks up to half a large unit stay on the heap, and up to 64 MiB of
    // free heap is kept.
    mallopt(M_MMAP_THRESHOLD, int(large_unit() / 2 + 1));
    mallopt(M_TRIM_THRESHOLD, 64 << 20);
#endif
    return true;
  }();
  return available;
#else
  return false;
#endif
}

// Whether a block of exactly this many bytes is a mapping.
inline bool mapped(size_t bytes) {
  return mapping_available() && bytes > large_unit() / 2;
}

#if defined(__linux__)
struct Slab {
  struct Free {
    Free *next;
  };
  std::mutex lock;
  Free *lists[kLargeClasses + 1] = {};
  size_t cached = 0;
  // The free list for a mapping length, or null for uncached lengths.
  Free **list(size_t length) {
    size_t units = length / large_unit();
    return units <= kLargeClasses ? &lists[units] : nullptr;
  }
};
// Never destroyed: containers with static or thread storage may release
// blocks during exit.
inline Slab &slab() {
  static auto *instance = new Slab;
  return *instance;
}

inline Block map(size_t bytes) {
  if (bytes > SIZE_MAX / 4) {
    throw std::bad_alloc();
  }
  size_t unit = large_unit();
  size_t length = (bytes + unit - 1) & ~(unit - 1);
  auto &cache = slab();
  if (auto **list = cache.list(length)) {
    std::lock_guard guard(cache.lock);
    if (auto *block = *list) {
      *list = block->next;
      cache.cached -= length;
      return {block, length};
    }
  }
  size_t huge = huge_page_size();
  size_t span = huge ? length + huge : length;
  void *region = mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (region == MAP_FAILED) {
    throw std::bad_alloc();
  }
  if (!huge) {
    return {region, length};
  }
  auto base = reinterpret_cast<uintptr_t>(region);
  auto start = (base + huge - 1) & ~uintptr_t(huge - 1);
  if (start != base) {
    munmap(region, start - base);
  }
  if (size_t tail = base + span - (start + length)) {
    munmap(reinterpret_cast<void *>(start + length), tail);
  }
  madvise(reinterpret_cast<void *>(start), length, MADV_HUGEPAGE);
  return {reinterpret_cast<void *>(start), length};
}

inline void unmap(void *data, size_t length) noexcept {
  auto &cache = slab();
  if (auto **list = cache.list(length)) {
    std::lock_guard guard(cache.lock);
    if (cache.cached + length <= kCacheBytes) {
      auto *block = static_cast<Slab::Free *>(data);
      block->next = *list;
      *list = block;
      cache.cached += length;
      return;
    }
  }
  munmap(data, length);
}
#endif

// Returns at least `bytes` bytes aligned to `alignment` (at most a page).
inline Block allocate(size_t bytes, size_t alignment) {
#if defined(__linux__)
  if (mapped(bytes)) {
    return map(bytes);
  }
#endif
  if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
    return {::operator new(bytes, std::align_val_t(alignment)), bytes};
  }
  return {::operator new(bytes), bytes};
}

// Releases a block; `bytes` is the size allocate returned.
inline void release(void *data, size_t bytes, size_t alignment) noexcept {
#if defined(__linux__)
  if (mapped(bytes)) {
    unmap(data, bytes);
    return;
  }
#endif
  if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
    ::operator delete(data, std::align_val_t(alignment));
  } else {
    ::operator delete(data);
  }
}
} // namespace memory

// Tag for constructors and resizes that leave new elements uninitialized.
struct Uninitialized {
  explicit Uninitialized() = default;
};
inline constexpr Uninitialized uninitialized{};

template <class T> class Buffer {
  static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>,
                "Buffer holds plain values; use List for other objects");

public:
  using value_type = T;
  using size_type = size_t;
  using difference_type = std::ptrdiff_t;
  using reference = T &;
  using const_reference = const T &;
  using pointer = T *;
  using const_pointer = const T *;
  using iterator = T *;
  using const_iterator = const T *;
  using reverse_iterator = std::reverse_iterator<T *>;
  using const_reverse_iterator = std::reverse_iterator<const T *>;

  Buffer() noexcept = default;
  // Like std::vector, sized construction and growth value-initialize.
  explicit Buffer(size_t count) { resize(count); }
  Buffer(size_t count, Uninitialized) { resize(count, uninitialized); }
  Buffer(size_t count, const T &value) { resize(count, value); }
  template <std::input_iterator It> Buffer(It first, It last) { assign(first, last); }
  Buffer(std::initializer_list<T> values) { assign(values.begin(), values.end()); }
  Buffer(const Buffer &other) { assign(other.begin(), other.end()); }
  Buffer(Buffer &&other) noexcept
      : head(std::exchange(other.head, nullptr)), tail(std::exchange(other.tail, nullptr)),
        limit(std::exchange(other.limit, nullptr)) {}
  Buffer &operator=(const Buffer &other) {
    if (this != &other) {
      assign(other.begin(), other.end());
    }
    return *this;
  }
  Buffer &operator=(Buffer &&other) noexcept {
    if (this != &other) {
      release();
      head = std::exchange(other.head, nullptr);
      tail = std::exchange(other.tail, nullptr);
      limit = std::exchange(other.limit, nullptr);
    }
    return *this;
  }
  Buffer &operator=(std::initializer_list<T> values) {
    assign(values.begin(), values.end());
    return *this;
  }
  ~Buffer() { release(); }

  size_t size() const noexcept { return size_t(tail - head); }
  bool empty() const noexcept { return tail == head; }
  size_t capacity() const noexcept { return reserved() / sizeof(T); }
  T *data() noexcept { return head; }
  const T *data() const noexcept { return head; }
  T &operator[](size_t i) noexcept { return head[i]; }
  const T &operator[](size_t i) const noexcept { return head[i]; }
  T &front() noexcept { return head[0]; }
  const T &front() const noexcept { return head[0]; }
  T &back() noexcept { return tail[-1]; }
  const T &back() const noexcept { return tail[-1]; }
  T *begin() noexcept { return head; }
  const T *begin() const noexcept { return head; }
  const T *cbegin() const noexcept { return head; }
  T *end() noexcept { return tail; }
  const T *end() const noexcept { return tail; }
  const T *cend() const noexcept { return tail; }
  reverse_iterator rbegin() noexcept { return reverse_iterator(end()); }
  const_reverse_iterator rbegin() const noexcept { return const_reverse_iterator(end()); }
  reverse_iterator rend() noexcept { return reverse_iterator(begin()); }
  const_reverse_iterator rend() const noexcept { return const_reverse_iterator(begin()); }

  void reserve(size_t count) {
    if (count > capacity()) {
      reallocate(count);
    }
  }
  void shrink_to_fit() {
    if (empty()) {
      release();
    } else if (size() < capacity() && !memory::mapped(reserved())) {
      reallocate(size());
    }
  }
  void clear() noexcept { tail = head; }
  void resize(size_t count, Uninitialized) {
    if (count > capacity()) {
      grow(count);
    }
    tail = head + count;
  }
  void resize(size_t count) {
    size_t old = size();
    resize(count, uninitialized);
    if (count > old) {
      if constexpr (std::is_trivially_default_constructible_v<T>) {
        std::memset(static_cast<void *>(head + old), 0, (count - old) * sizeof(T));
      } else {
        for (size_t i = old; i < count; ++i) {
          ::new (static_cast<void *>(head + i)) T();
        }
      }
    }
  }
  void resize(size_t count, const T &value) {
    T copy = value;
    size_t old = size();
    resize(count, uninitialized);
    if (count > old) {
      std::fill(head + old, head + count, copy);
    }
  }
  void assign(size_t count, const T &value) {
    T copy = value;
    tail = head;
    resize(count, copy);
  }
  template <std::input_iterator It> void assign(It first, It last) {
    if constexpr (std::forward_iterator<It>) {
      size_t count = size_t(std::distance(first, last));
      if (count > capacity()) {
        Buffer fresh;
        fresh.reallocate(count);
        fresh.tail = fresh.head + count;
        copy_into(fresh.head, first, last);
        swap(fresh);
      } else {
        // The source may lie inside this buffer.
        if constexpr (std::contiguous_iterator<It>) {
          if (count) {
            std::memmove(static_cast<void *>(head), std::to_address(first), count * sizeof(T));
          }
        } else {
          Buffer staged(first, last);
          copy_into(head, staged.begin(), staged.end());
        }
        tail = head + count;
      }
    } else {
      tail = head;
      for (; first != last; ++first) {
        push_back(*first);
      }
    }
  }
  void push_back(const T &value) {
    if (limit - reinterpret_cast<char *>(tail) < std::ptrdiff_t(sizeof(T))) [[unlikely]] {
      T copy = value;
      grow(size() + 1);
      *tail++ = copy;
      return;
    }
    *tail++ = value;
  }
  template <class... Args> T &emplace_back(Args &&...args) {
    push_back(T(std::forward<Args>(args)...));
    return back();
  }
  void pop_back() noexcept { --tail; }
  T *insert(const T *position, const T &value) { return insert(position, size_t(1), value); }
  T *insert(const T *position, size_t count, const T &value) {
    T copy = value;
    size_t at = size_t(position - head);
    open_gap(at, count);
    std::fill(head + at, head + at + count, copy);
    return head + at;
  }
  template <std::input_iterator It> T *insert(const T *position, It first, It last) {
    size_t at = size_t(position - head);
    if constexpr (std::forward_iterator<It>) {
      size_t count = size_t(std::distance(first, last));
      if (!count) {
        return head + at;
      }
      if (!overlaps(first, last)) {
        // Growth leaves a non-overlapping source intact.
        open_gap(at, count);
        copy_into(head + at, first, last);
      } else {
        Buffer staged(first, last);
        open_gap(at, count);
        std::memcpy(static_cast<void *>(head + at), staged.head, count * sizeof(T));
      }
    } else {
      Buffer staged(first, last);
      return insert(position, staged.begin(), staged.end());
    }
    return head + at;
  }
  T *erase(const T *first, const T *last) noexcept {
    size_t at = size_t(first - head), count = size_t(last - first);
    if (count && at + count < size()) {
      std::memmove(static_cast<void *>(head + at), head + at + count,
                   (size() - at - count) * sizeof(T));
    }
    tail -= count;
    return head + at;
  }
  T *erase(const T *position) noexcept { return erase(position, position + 1); }
  void swap(Buffer &other) noexcept {
    std::swap(head, other.head);
    std::swap(tail, other.tail);
    std::swap(limit, other.limit);
  }
  friend bool operator==(const Buffer &a, const Buffer &b)
    requires std::equality_comparable<T>
  {
    return std::equal(a.begin(), a.end(), b.begin(), b.end());
  }

private:
  // Three pointers, as in std::vector, so appends compile to a compare and a
  // store. The limit is a byte address: the reservation is exactly the size
  // memory::allocate returned, which need not be a multiple of sizeof(T).
  T *head = nullptr, *tail = nullptr;
  char *limit = nullptr;

  size_t reserved() const noexcept { return size_t(limit - reinterpret_cast<char *>(head)); }
  template <class It> bool overlaps(It first, It last) const {
    if constexpr (std::contiguous_iterator<It>) {
      if (first == last || !head) {
        return false;
      }
      auto source = reinterpret_cast<uintptr_t>(std::to_address(first));
      auto begin = reinterpret_cast<uintptr_t>(head);
      return source < begin + reserved() && source + size_t(last - first) * sizeof(T) > begin;
    } else if constexpr (std::is_same_v<It, std::reverse_iterator<T *>> ||
                         std::is_same_v<It, std::reverse_iterator<const T *>>) {
      return overlaps(last.base(), first.base());
    } else {
      return true;
    }
  }
  template <class It> static void copy_into(T *destination, It first, It last) {
    if constexpr (std::contiguous_iterator<It>) {
      if (first != last) {
        std::memcpy(static_cast<void *>(destination), std::to_address(first),
                    size_t(last - first) * sizeof(T));
      }
    } else {
      std::copy(first, last, destination);
    }
  }
  void open_gap(size_t at, size_t count) {
    size_t length = size();
    if (length + count > capacity()) {
      grow(length + count);
    }
    if (count && at < length) {
      std::memmove(static_cast<void *>(head + at + count), head + at, (length - at) * sizeof(T));
    }
    tail = head + length + count;
  }
  [[gnu::always_inline]] void grow(size_t needed) {
    if (needed > SIZE_MAX / 2 / sizeof(T)) {
      throw std::bad_alloc();
    }
    reallocate(std::max(needed, capacity() * 2));
  }
  // Moves the contents into a new block. It is out of line and receives only
  // values: if a buffer's address reached a call the compiler cannot see
  // into, every byte store would force its pointers to be reloaded.
  [[gnu::noinline]] static memory::Block relocate(T *data, size_t length, size_t bytes,
                                                  size_t count) {
    auto block = memory::allocate(count * sizeof(T), alignof(T));
    if (length) {
      std::memcpy(block.data, static_cast<const void *>(data), length * sizeof(T));
    }
    if (data) {
      memory::release(data, bytes, alignof(T));
    }
    return block;
  }
  [[gnu::always_inline]] void reallocate(size_t count) {
    size_t length = size();
    auto block = relocate(head, length, reserved(), count);
    head = static_cast<T *>(block.data);
    tail = head + length;
    limit = static_cast<char *>(block.data) + block.bytes;
  }
  [[gnu::always_inline]] void release() noexcept {
    if (head) {
      memory::release(head, reserved(), alignof(T));
    }
    head = tail = nullptr;
    limit = nullptr;
  }
};

template <class T> class List {
public:
  using value_type = T;
  using size_type = size_t;
  using difference_type = std::ptrdiff_t;
  using reference = T &;
  using const_reference = const T &;
  using pointer = T *;
  using const_pointer = const T *;
  using iterator = T *;
  using const_iterator = const T *;
  using reverse_iterator = std::reverse_iterator<T *>;
  using const_reverse_iterator = std::reverse_iterator<const T *>;

  List() noexcept = default;
  explicit List(size_t count) { resize(count); }
  List(size_t count, const T &value) { resize(count, value); }
  template <std::input_iterator It> List(It first, It last) {
    for (; first != last; ++first) {
      emplace_back(*first);
    }
  }
  List(std::initializer_list<T> values) : List(values.begin(), values.end()) {}
  List(const List &other)
    requires std::is_copy_constructible_v<T>
  {
    reserve(other.size());
    for (const auto &item : other) {
      emplace_back(item);
    }
  }
  List(List &&other) noexcept
      : items(std::exchange(other.items, nullptr)), length(std::exchange(other.length, 0)),
        room(std::exchange(other.room, 0)) {}
  List &operator=(const List &other)
    requires std::is_copy_constructible_v<T>
  {
    if (this != &other) {
      List copy(other);
      swap(copy);
    }
    return *this;
  }
  List &operator=(List &&other) noexcept {
    if (this != &other) {
      release();
      items = std::exchange(other.items, nullptr);
      length = std::exchange(other.length, 0);
      room = std::exchange(other.room, 0);
    }
    return *this;
  }
  ~List() { release(); }

  size_t size() const noexcept { return length; }
  bool empty() const noexcept { return !length; }
  size_t capacity() const noexcept { return room; }
  T *data() noexcept { return items; }
  const T *data() const noexcept { return items; }
  T &operator[](size_t i) noexcept { return items[i]; }
  const T &operator[](size_t i) const noexcept { return items[i]; }
  T &front() noexcept { return items[0]; }
  const T &front() const noexcept { return items[0]; }
  T &back() noexcept { return items[length - 1]; }
  const T &back() const noexcept { return items[length - 1]; }
  T *begin() noexcept { return items; }
  const T *begin() const noexcept { return items; }
  T *end() noexcept { return items + length; }
  const T *end() const noexcept { return items + length; }
  reverse_iterator rbegin() noexcept { return reverse_iterator(end()); }
  const_reverse_iterator rbegin() const noexcept { return const_reverse_iterator(end()); }
  reverse_iterator rend() noexcept { return reverse_iterator(begin()); }
  const_reverse_iterator rend() const noexcept { return const_reverse_iterator(begin()); }

  void reserve(size_t count) {
    if (count > room) {
      relocate(count);
    }
  }
  void clear() noexcept {
    std::destroy(items, items + length);
    length = 0;
  }
  void resize(size_t count) {
    if (count <= length) {
      shrink_to(count);
      return;
    }
    reserve(count);
    while (length < count) {
      ::new (static_cast<void *>(items + length)) T();
      ++length;
    }
  }
  void resize(size_t count, const T &value) {
    if (count <= length) {
      shrink_to(count);
      return;
    }
    if (count > room) {
      List copy;
      copy.reserve(1);
      copy.emplace_back(value);
      reserve(count);
      while (length < count) {
        ::new (static_cast<void *>(items + length)) T(copy[0]);
        ++length;
      }
    } else {
      while (length < count) {
        ::new (static_cast<void *>(items + length)) T(value);
        ++length;
      }
    }
    shrink_to(count);
  }
  void push_back(const T &value) { emplace_back(value); }
  void push_back(T &&value) { emplace_back(std::move(value)); }
  template <class... Args> T &emplace_back(Args &&...args) {
    if (length < room) {
      ::new (static_cast<void *>(items + length)) T(std::forward<Args>(args)...);
      return items[length++];
    }
    // Construct the new element first: an argument may refer to an element.
    size_t next = length ? length * 2 : 4;
    T *fresh = allocate(next);
    try {
      ::new (static_cast<void *>(fresh + length)) T(std::forward<Args>(args)...);
    } catch (...) {
      deallocate(fresh, next);
      throw;
    }
    move_into(fresh, items, items + length);
    std::destroy(items, items + length);
    deallocate(items, room);
    items = fresh;
    room = next;
    return items[length++];
  }
  void pop_back() noexcept { std::destroy_at(items + --length); }
  template <class... Args> T *emplace(const T *position, Args &&...args) {
    size_t at = size_t(position - items);
    emplace_back(std::forward<Args>(args)...);
    std::rotate(items + at, items + length - 1, items + length);
    return items + at;
  }
  T *insert(const T *position, const T &value) { return emplace(position, value); }
  T *insert(const T *position, T &&value) { return emplace(position, std::move(value)); }
  T *erase(const T *first, const T *last) {
    size_t at = size_t(first - items), count = size_t(last - first);
    std::move(items + at + count, items + length, items + at);
    shrink_to(length - count);
    return items + at;
  }
  T *erase(const T *position) { return erase(position, position + 1); }
  void shrink_to_fit() {
    if (!length) {
      release();
    } else if (length < room) {
      relocate(length);
    }
  }
  void swap(List &other) noexcept {
    std::swap(items, other.items);
    std::swap(length, other.length);
    std::swap(room, other.room);
  }
  friend bool operator==(const List &a, const List &b)
    requires std::equality_comparable<T>
  {
    return std::equal(a.begin(), a.end(), b.begin(), b.end());
  }

private:
  T *items = nullptr;
  size_t length = 0, room = 0;

  // Moves existing elements into new storage. Types that cannot move (they
  // hold atomics or mutexes) may only gain storage while empty, as with
  // std::vector's sized construction.
  static void move_into(T *destination, T *first, T *last) {
    if constexpr (std::is_move_constructible_v<T>) {
      std::uninitialized_move(first, last, destination);
    } else if (first != last) {
      std::terminate();
    }
  }

  static T *allocate(size_t count) {
    if (count > SIZE_MAX / sizeof(T)) {
      throw std::bad_alloc();
    }
    if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
      return static_cast<T *>(::operator new(count * sizeof(T), std::align_val_t(alignof(T))));
    } else {
      return static_cast<T *>(::operator new(count * sizeof(T)));
    }
  }
  static void deallocate(T *pointer, size_t) noexcept {
    if (!pointer) {
      return;
    }
    if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
      ::operator delete(pointer, std::align_val_t(alignof(T)));
    } else {
      ::operator delete(pointer);
    }
  }
  void relocate(size_t count) {
    T *fresh = allocate(count);
    move_into(fresh, items, items + length);
    std::destroy(items, items + length);
    deallocate(items, room);
    items = fresh;
    room = count;
  }
  void shrink_to(size_t count) noexcept {
    std::destroy(items + count, items + length);
    length = count;
  }
  void release() noexcept {
    std::destroy(items, items + length);
    deallocate(items, room);
    items = nullptr;
    length = room = 0;
  }
};

template <class T, class Predicate> size_t erase_if(Buffer<T> &values, Predicate predicate) {
  auto kept = std::remove_if(values.begin(), values.end(), predicate);
  size_t removed = size_t(values.end() - kept);
  values.erase(kept, values.end());
  return removed;
}
template <class T, class Predicate> size_t erase_if(List<T> &values, Predicate predicate) {
  auto kept = std::remove_if(values.begin(), values.end(), predicate);
  size_t removed = size_t(values.end() - kept);
  values.erase(kept, values.end());
  return removed;
}
} // namespace slippack
