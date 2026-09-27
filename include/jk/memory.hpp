#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <type_traits>

// Apple's libc++ only exports std::pmr from macOS 14 / iOS 17 on, and does not
// mark it unavailable for older deployment targets: the code compiles and links,
// then dyld kills the process at launch ("Symbol not found:
// __ZNSt3__13pmr15memory_resourceD2Ev"). There, jk::pmr is a header-only
// stand-in for the parts of std::pmr that jk uses; everywhere else it is
// std::pmr. Definable from the build to exercise the fallback anywhere.
#if !defined(JK_HAS_STD_PMR)
#if defined(_LIBCPP_VERSION)                                     \
    && ((defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__)  \
         && __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 140000) \
        || (defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__) \
            && __ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__ < 170000))
#define JK_HAS_STD_PMR 0
#else
#define JK_HAS_STD_PMR 1
#endif
#endif

#if JK_HAS_STD_PMR
#include <memory_resource>

namespace jk::pmr
{
using std::pmr::memory_resource;
using std::pmr::monotonic_buffer_resource;
using std::pmr::new_delete_resource;
using std::pmr::null_memory_resource;
using std::pmr::unsynchronized_pool_resource;
}
#else
namespace jk::pmr
{
class memory_resource
{
public:
  virtual ~memory_resource() = default;

  [[nodiscard]] void*
  allocate(std::size_t bytes, std::size_t alignment = alignof(std::max_align_t))
  {
    return do_allocate(bytes, alignment);
  }

  void deallocate(
      void* pointer,
      std::size_t bytes,
      std::size_t alignment = alignof(std::max_align_t))
  {
    do_deallocate(pointer, bytes, alignment);
  }

  [[nodiscard]] bool is_equal(const memory_resource& other) const noexcept
  {
    return do_is_equal(other);
  }

  friend bool
  operator==(const memory_resource& a, const memory_resource& b) noexcept
  {
    return &a == &b || a.is_equal(b);
  }

private:
  virtual void* do_allocate(std::size_t bytes, std::size_t alignment) = 0;
  virtual void
  do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment)
      = 0;
  virtual bool do_is_equal(const memory_resource& other) const noexcept = 0;
};

namespace detail
{
class new_delete_resource final : public memory_resource
{
  void* do_allocate(std::size_t bytes, std::size_t alignment) override
  {
    if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
      return ::operator new(bytes, std::align_val_t{alignment});
    return ::operator new(bytes);
  }

  void do_deallocate(void* pointer, std::size_t, std::size_t alignment) override
  {
    if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
      ::operator delete(pointer, std::align_val_t{alignment});
    else
      ::operator delete(pointer);
  }

  bool do_is_equal(const memory_resource& other) const noexcept override
  {
    return this == &other;
  }
};

class null_memory_resource final : public memory_resource
{
  void* do_allocate(std::size_t, std::size_t) override
  {
    throw std::bad_alloc{};
  }

  void do_deallocate(void*, std::size_t, std::size_t) override { }

  bool do_is_equal(const memory_resource& other) const noexcept override
  {
    return this == &other;
  }
};

// Never destroyed, like the std ones: static destructors may still allocate.
template <typename T>
T* immortal() noexcept
{
  alignas(T) static std::byte storage[sizeof(T)];
  static T* const instance = ::new (static_cast<void*>(storage)) T{};
  return instance;
}
}

[[nodiscard]] inline memory_resource* new_delete_resource() noexcept
{
  return detail::immortal<detail::new_delete_resource>();
}

[[nodiscard]] inline memory_resource* null_memory_resource() noexcept
{
  return detail::immortal<detail::null_memory_resource>();
}

// Hands out the caller's buffer, then geometrically growing chunks from
// upstream. Deallocation is a no-op; release() returns the chunks.
class monotonic_buffer_resource : public memory_resource
{
public:
  monotonic_buffer_resource(
      void* buffer,
      std::size_t size,
      memory_resource* upstream) noexcept
      : upstream_{upstream}
      , initial_{buffer}
      , initial_size_{size}
      , current_{buffer}
      , space_{size}
      , next_chunk_{first_chunk_size()}
  {
  }

  ~monotonic_buffer_resource() override { release(); }
  monotonic_buffer_resource(const monotonic_buffer_resource&) = delete;
  monotonic_buffer_resource& operator=(const monotonic_buffer_resource&)
      = delete;

  void release() noexcept
  {
    while (chunks_)
    {
      auto* const chunk = chunks_;
      chunks_ = chunk->next;
      upstream_->deallocate(chunk, chunk->size, chunk->alignment);
    }
    current_ = initial_;
    space_ = initial_size_;
    // As libstdc++ does: a context released after each evaluation would
    // otherwise double its next request every time until it cannot be met.
    next_chunk_ = first_chunk_size();
  }

private:
  struct chunk
  {
    chunk* next;
    std::size_t size;
    std::size_t alignment;
  };

  std::size_t first_chunk_size() const noexcept
  {
    return std::max<std::size_t>(initial_size_, 256);
  }

  void* do_allocate(std::size_t bytes, std::size_t alignment) override
  {
    bytes = std::max<std::size_t>(bytes, 1);
    if (void* p = current_; p && std::align(alignment, bytes, p, space_))
    {
      current_ = static_cast<std::byte*>(p) + bytes;
      space_ -= bytes;
      return p;
    }

    const auto chunk_alignment = std::max(alignment, alignof(chunk));
    const auto max_size = std::numeric_limits<std::size_t>::max();
    if (bytes > max_size - sizeof(chunk) - chunk_alignment)
      throw std::bad_alloc{};
    const auto size
        = std::max(next_chunk_, sizeof(chunk) + chunk_alignment + bytes);
    void* raw = upstream_->allocate(size, chunk_alignment);
    chunks_ = ::new (raw) chunk{chunks_, size, chunk_alignment};
    next_chunk_ = size > max_size / 2 ? max_size : size * 2;

    void* p = static_cast<std::byte*>(raw) + sizeof(chunk);
    space_ = size - sizeof(chunk);
    [[maybe_unused]] const bool fits = std::align(alignment, bytes, p, space_);
    assert(fits);
    current_ = static_cast<std::byte*>(p) + bytes;
    space_ -= bytes;
    return p;
  }

  void do_deallocate(void*, std::size_t, std::size_t) override { }

  bool do_is_equal(const memory_resource& other) const noexcept override
  {
    return this == &other;
  }

  memory_resource* upstream_;
  void* initial_;
  std::size_t initial_size_;
  void* current_;
  std::size_t space_;
  std::size_t next_chunk_;
  chunk* chunks_{};
};

// Recycles blocks through one free list per power-of-two size class, carved
// from upstream chunks that grow per class. Larger or over-aligned requests go
// to upstream one by one. release() returns everything taken from upstream.
class unsynchronized_pool_resource : public memory_resource
{
public:
  explicit unsynchronized_pool_resource(memory_resource* upstream) noexcept
      : upstream_{upstream}
  {
  }

  ~unsynchronized_pool_resource() override { release(); }
  unsynchronized_pool_resource(const unsynchronized_pool_resource&) = delete;
  unsynchronized_pool_resource& operator=(const unsynchronized_pool_resource&)
      = delete;

  void release() noexcept
  {
    while (chunks_)
    {
      auto* const chunk = chunks_;
      chunks_ = chunk->next;
      upstream_->deallocate(chunk->base, chunk->size, chunk->alignment);
    }
    free_ = {};
    next_count_ = {};
  }

private:
  static constexpr std::size_t min_shift = 4;
  static constexpr std::size_t max_shift = 16;
  static constexpr std::size_t classes = max_shift - min_shift + 1;
  static constexpr std::size_t no_class = classes;

  struct block
  {
    block* next;
  };

  struct alignas(std::max_align_t) chunk
  {
    chunk* prev;
    chunk* next;
    void* base;
    std::size_t size;
    std::size_t alignment;
  };

  static std::size_t size_class(std::size_t bytes, std::size_t alignment) noexcept
  {
    if (alignment > alignof(std::max_align_t))
      return no_class;
    bytes = std::max(bytes, std::size_t{1} << min_shift);
    if (bytes > std::size_t{1} << max_shift)
      return no_class;
    return std::bit_width(bytes - 1) - min_shift;
  }

  // Upstream memory with a chunk header in front, so it can be returned alone.
  void* take(std::size_t bytes, std::size_t alignment)
  {
    alignment = std::max(alignment, alignof(chunk));
    const auto offset = (sizeof(chunk) + alignment - 1) & ~(alignment - 1);
    if (bytes > std::numeric_limits<std::size_t>::max() - offset)
      throw std::bad_alloc{};
    auto* const base
        = static_cast<std::byte*>(upstream_->allocate(offset + bytes, alignment));
    auto* const data = base + offset;
    auto* const header = ::new (static_cast<void*>(data - sizeof(chunk)))
        chunk{nullptr, chunks_, base, offset + bytes, alignment};
    if (chunks_)
      chunks_->prev = header;
    chunks_ = header;
    return data;
  }

  void give_back(void* data) noexcept
  {
    auto* const header = reinterpret_cast<chunk*>(
        static_cast<std::byte*>(data) - sizeof(chunk));
    (header->prev ? header->prev->next : chunks_) = header->next;
    if (header->next)
      header->next->prev = header->prev;
    upstream_->deallocate(header->base, header->size, header->alignment);
  }

  void* do_allocate(std::size_t bytes, std::size_t alignment) override
  {
    const auto index = size_class(bytes, alignment);
    if (index == no_class)
      return take(bytes, alignment);

    if (!free_[index])
    {
      const auto block_size = std::size_t{1} << (index + min_shift);
      const auto max_count
          = std::max<std::size_t>(1, (std::size_t{1} << max_shift) / block_size);
      const auto count = std::max<std::size_t>(next_count_[index], 1);
      auto* const blocks = static_cast<std::byte*>(
          take(block_size * count, alignof(std::max_align_t)));
      for (std::size_t i = count; i-- > 0;)
        free_[index] = ::new (static_cast<void*>(blocks + i * block_size))
            block{free_[index]};
      next_count_[index] = std::min(count * 2, max_count);
    }

    auto* const result = free_[index];
    free_[index] = result->next;
    return result;
  }

  void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment)
      override
  {
    const auto index = size_class(bytes, alignment);
    if (index == no_class)
      return give_back(pointer);
    free_[index] = ::new (pointer) block{free_[index]};
  }

  bool do_is_equal(const memory_resource& other) const noexcept override
  {
    return this == &other;
  }

  memory_resource* upstream_;
  chunk* chunks_{};
  std::array<block*, classes> free_{};
  std::array<std::size_t, classes> next_count_{};
};
}
#endif

namespace jk
{
namespace detail
{
// Constant-initialised on purpose: a dynamic initialiser would require a TLS
// init function, which MinGW emits outside any COMDAT group and therefore
// duplicates in every translation unit that includes this header. The null
// state means "unselected" and current_resource() supplies the default.
inline thread_local pmr::memory_resource* selected_resource = nullptr;
}

[[nodiscard]] inline pmr::memory_resource* current_resource() noexcept
{
  auto* const resource = detail::selected_resource;
  return resource ? resource : pmr::new_delete_resource();
}

// Selection is local to this thread and does not change PMR's global default.
class allocation_scope
{
public:
  explicit allocation_scope(pmr::memory_resource* resource) noexcept
      : previous_{current_resource()}
  {
    detail::selected_resource = resource;
  }

  ~allocation_scope() { detail::selected_resource = previous_; }
  allocation_scope(const allocation_scope&) = delete;
  allocation_scope& operator=(const allocation_scope&) = delete;

private:
  pmr::memory_resource* previous_;
};

template <typename T>
class allocator
{
public:
  using value_type = T;
  using propagate_on_container_move_assignment = std::true_type;
  using propagate_on_container_swap = std::true_type;
  using is_always_equal = std::false_type;

  allocator() noexcept
      : resource_{current_resource()}
  {
  }
  explicit allocator(pmr::memory_resource* resource) noexcept
      : resource_{resource ? resource : pmr::new_delete_resource()}
  {
  }

  template <typename U>
  allocator(const allocator<U>& other) noexcept
      : resource_{other.resource()}
  {
  }

  [[nodiscard]] T* allocate(std::size_t count)
  {
    if (count > std::numeric_limits<std::size_t>::max() / sizeof(T))
      throw std::bad_array_new_length{};
    return static_cast<T*>(resource_->allocate(count * sizeof(T), alignof(T)));
  }

  void deallocate(T* pointer, std::size_t count) noexcept
  {
    resource_->deallocate(pointer, count * sizeof(T), alignof(T));
  }

  [[nodiscard]] allocator
  select_on_container_copy_construction() const noexcept
  {
    return allocator{};
  }

  [[nodiscard]] pmr::memory_resource* resource() const noexcept
  {
    return resource_;
  }

  template <typename U>
  bool operator==(const allocator<U>& other) const noexcept
  {
    return *resource_ == *other.resource();
  }

private:
  pmr::memory_resource* resource_;
};

// The pool recycles individual allocations during evaluation. Its upstream
// arena owns no storage: the caller's buffer must outlive this context. The
// default upstream refuses exhaustion rather than silently using the heap.
class evaluation_context
{
public:
  explicit evaluation_context(
      std::span<std::byte> storage,
      pmr::memory_resource* upstream = pmr::null_memory_resource())
      : arena_{
            storage.data(),
            storage.size(),
            upstream ? upstream : pmr::null_memory_resource()}
      , pool_{&arena_}
  {
  }

  ~evaluation_context() { assert(depth_ == 0); }
  evaluation_context(const evaluation_context&) = delete;
  evaluation_context& operator=(const evaluation_context&) = delete;

  [[nodiscard]] pmr::memory_resource* resource() noexcept
  {
    return &pool_;
  }

  // All allocations from this context must have been destroyed before reset.
  void reset() noexcept
  {
    assert(depth_ == 0);
    if (depth_ != 0)
      return;
    pool_.release();
    arena_.release();
  }

private:
  friend class evaluation_scope;
  pmr::monotonic_buffer_resource arena_;
  pmr::unsynchronized_pool_resource pool_;
  std::size_t depth_{};
};

// Declare before the generators and values that use its context. Reentrant
// entry into the same context cannot reset an outer evaluation's live data.
class evaluation_scope
{
public:
  explicit evaluation_scope(evaluation_context& context) noexcept
      : context_{context}
      , selection_{context.resource()}
  {
    ++context_.depth_;
  }

  ~evaluation_scope()
  {
    if (--context_.depth_ == 0)
      context_.reset();
  }

  evaluation_scope(const evaluation_scope&) = delete;
  evaluation_scope& operator=(const evaluation_scope&) = delete;

private:
  evaluation_context& context_;
  allocation_scope selection_;
};

namespace detail
{
struct alignas(std::max_align_t) frame_header
{
  pmr::memory_resource* resource;
  std::size_t bytes;
  std::size_t alignment;
};

inline std::size_t frame_offset(std::size_t alignment) noexcept
{
  return (sizeof(frame_header) + alignment - 1) & ~(alignment - 1);
}
}

[[nodiscard]] inline void* allocate_frame(
    std::size_t bytes,
    std::size_t alignment = alignof(std::max_align_t))
{
  alignment = std::max(alignment, alignof(detail::frame_header));
  assert((alignment & (alignment - 1)) == 0);
  const auto max_size = std::numeric_limits<std::size_t>::max();
  if (alignment - 1 > max_size - sizeof(detail::frame_header))
    throw std::bad_alloc{};
  const auto offset = detail::frame_offset(alignment);
  if (bytes > max_size - offset)
    throw std::bad_alloc{};
  auto* resource = current_resource();
  auto* allocation
      = static_cast<std::byte*>(resource->allocate(offset + bytes, alignment));
  auto* frame = allocation + offset;
  ::new (static_cast<void*>(frame - sizeof(detail::frame_header)))
      detail::frame_header{resource, offset + bytes, alignment};
  return frame;
}

inline void deallocate_frame(void* pointer) noexcept
{
  if (!pointer)
    return;
  auto* frame = static_cast<std::byte*>(pointer);
  const auto header = *reinterpret_cast<const detail::frame_header*>(
      frame - sizeof(detail::frame_header));
  header.resource->deallocate(
      frame - detail::frame_offset(header.alignment),
      header.bytes,
      header.alignment);
}
}
