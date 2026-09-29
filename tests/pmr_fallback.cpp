// jk::pmr as it is on Apple targets below macOS 14 / iOS 17, where it cannot be
// std::pmr: built with JK_HAS_STD_PMR=0 so that the fallback runs everywhere.
#if JK_HAS_STD_PMR
#error "this test exercises the std::pmr fallback: build it with JK_HAS_STD_PMR=0"
#endif

#include "test_json.hpp"

#include <jk/actions.hpp>
#include <jk/memory.hpp>
#include <jk/parser.hpp>
#include <jk/print.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <random>
#include <string>
#include <vector>

namespace
{
int failures = 0;

void check(bool ok, const char* what)
{
  if (!ok)
  {
    std::printf("  FAIL %s\n", what);
    ++failures;
  }
}

//! Counts what reaches the heap, to check that release() returns everything.
struct counting_resource final : jk::pmr::memory_resource
{
  std::size_t live{};
  std::size_t total{};
  std::size_t largest{};

  void* do_allocate(std::size_t bytes, std::size_t alignment) override
  {
    ++live;
    ++total;
    largest = std::max(largest, bytes);
    return jk::pmr::new_delete_resource()->allocate(bytes, alignment);
  }
  void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override
  {
    --live;
    jk::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
  }
  bool do_is_equal(const jk::pmr::memory_resource& o) const noexcept override
  {
    return this == &o;
  }
};

struct block
{
  std::byte* p;
  std::size_t size;
  std::size_t alignment;
  std::byte pattern;
};

//! Random allocations and frees of every size class, over-aligned and past the
//! largest class included: every block is aligned, and none overlaps another
//! (each keeps the pattern it was filled with until it is freed).
void stress(jk::pmr::memory_resource& r, bool frees, const char* label)
{
  std::mt19937 rng{1234};
  const std::size_t sizes[]
      = {0, 1, 7, 16, 17, 64, 100, 1000, 4096, 65536, 65537, 300000};
  const std::size_t alignments[] = {1, 2, 8, 16, 64, 256, 4096};

  std::vector<block> live;
  for (int i = 0; i < 20000; i++)
  {
    if (frees && !live.empty() && rng() % 3 == 0)
    {
      const auto k = rng() % live.size();
      auto b = live[k];
      for (std::size_t j = 0; j < b.size; j++)
        if (b.p[j] != b.pattern)
        {
          check(false, label);
          return;
        }
      r.deallocate(b.p, b.size, b.alignment);
      live[k] = live.back();
      live.pop_back();
      continue;
    }

    block b{};
    b.size = sizes[rng() % std::size(sizes)];
    b.alignment = alignments[rng() % std::size(alignments)];
    b.pattern = std::byte(rng());
    b.p = static_cast<std::byte*>(r.allocate(b.size, b.alignment));
    if (reinterpret_cast<std::uintptr_t>(b.p) % b.alignment != 0)
    {
      check(false, label);
      return;
    }
    std::memset(b.p, int(b.pattern), b.size);
    live.push_back(b);
  }

  for (auto& b : live)
  {
    for (std::size_t j = 0; j < b.size; j++)
      if (b.p[j] != b.pattern)
      {
        check(false, label);
        return;
      }
    r.deallocate(b.p, b.size, b.alignment);
  }
}

void test_resources()
{
  {
    counting_resource heap;
    {
      jk::pmr::unsynchronized_pool_resource pool{&heap};
      stress(pool, true, "pool: aligned, disjoint blocks");
      pool.release();
      check(heap.live == 0, "pool: release returns every chunk");
      stress(pool, true, "pool: usable after release");
    }
    check(heap.live == 0, "pool: destruction returns every chunk");
  }

  {
    counting_resource heap;
    alignas(64) std::array<std::byte, 4096> buffer;
    {
      jk::pmr::monotonic_buffer_resource arena{buffer.data(), buffer.size(), &heap};
      auto* first = static_cast<std::byte*>(arena.allocate(100, 8));
      check(
          first >= buffer.data() && first + 100 <= buffer.data() + buffer.size(),
          "monotonic: the caller's buffer first");
      check(heap.total == 0, "monotonic: no heap while the buffer suffices");

      stress(arena, false, "monotonic: aligned, disjoint blocks");
      check(heap.live > 0, "monotonic: grows from upstream");
      arena.release();
      check(heap.live == 0, "monotonic: release returns every chunk");

      const auto before = heap.total;
      auto* again = static_cast<std::byte*>(arena.allocate(100, 8));
      check(again == first, "monotonic: release rewinds to the buffer");
      check(heap.total == before, "monotonic: no heap after the rewind");
    }
    check(heap.live == 0, "monotonic: destruction returns every chunk");
  }

  {
    // Released after every evaluation: the growth starts over each time.
    counting_resource heap;
    std::array<std::byte, 1024> buffer;
    jk::pmr::monotonic_buffer_resource arena{buffer.data(), buffer.size(), &heap};
    for (int i = 0; i < 200; i++)
    {
      for (int j = 0; j < 8; j++)
        (void)arena.allocate(1000, 8);
      arena.release();
    }
    check(heap.live == 0, "monotonic cycles: every chunk returned");
    check(heap.largest < 64 * 1024, "monotonic cycles: release resets the growth");
  }

  {
    std::array<std::byte, 64> buffer;
    jk::pmr::monotonic_buffer_resource arena{
        buffer.data(), buffer.size(), jk::pmr::null_memory_resource()};
    bool threw = false;
    try
    {
      (void)arena.allocate(1024, 8);
    }
    catch (const std::bad_alloc&)
    {
      threw = true;
    }
    check(threw, "monotonic over null: exhaustion throws bad_alloc");
  }

  check(
      *jk::pmr::new_delete_resource() == *jk::pmr::new_delete_resource(),
      "new_delete_resource is a singleton");
  check(
      !(*jk::pmr::new_delete_resource() == *jk::pmr::null_memory_resource()),
      "distinct resources compare unequal");
}

//! A filter evaluated the way the score addon does, through an evaluation
//! context over a fixed buffer with the heap as upstream.
void test_evaluation()
{
  std::array<std::byte, 16 * 1024> storage;
  jk::evaluation_context context{storage, jk::pmr::new_delete_resource()};

  auto prog = jk::parse("[.[] | {a: (. * 2), s: tostring}] | map(.a) | add");
  check(bool(prog), "program parses");
  if (!prog)
    return;

  const auto in = parse_json("[1,2,3,4,5,6,7,8,9,10]");
  for (int i = 0; i < 1000; i++)
  {
    jk::evaluation_scope scope{context};
    std::string out;
    for (auto& v : jk::action::process_sequence(in, prog->current_seq))
      out += jk::to_string(v.get());
    if (out != "110")
    {
      std::printf("  got %s\n", out.c_str());
      check(false, "evaluation result");
      return;
    }
  }
}
}

int main()
{
  test_resources();
  test_evaluation();
  if (failures)
    std::printf("%d failure(s)\n", failures);
  return failures ? 1 : 0;
}
