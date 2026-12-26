// GPU-independent failure injection for the production batch completion helper.
// c++ -std=c++17 tests/standalone/readback_batch_test.cpp -o /tmp/readback_batch_test

#include "../../src/graphics/d3d12/readback_safety.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

void Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
  }
}

struct Batch {
  std::vector<unsigned> ranges = {0, 4};
  std::vector<unsigned> cpu_writes = {1};
  unsigned bytes_used = 8;
  unsigned queued_ranges = 2;
  unsigned map_count = 0;
  unsigned consume_count = 0;
  bool fence_success = false;
  bool map_success = false;
  std::string phases;
  uint8_t storage[8] = {};

  bool Flush() {
    return rex::graphics::d3d12::detail::CompleteReadbackBatch(
        [&]() {
          phases += 'w';
          // A guest write during a stalled flush must still be tracked for
          // the later retry, rather than allowing old GPU data to replace it.
          Check(queued_ranges == ranges.size(), "write tracking stays active while waiting");
          cpu_writes.push_back(unsigned(cpu_writes.size() + 1));
          return fence_success;
        },
        [&]() -> void* {
          phases += 'm';
          ++map_count;
          return map_success ? storage : nullptr;
        },
        [&](void* mapping) {
          phases += 'c';
          Check(mapping == storage, "consumer receives the mapped allocation");
          Check(fence_success && map_success, "only completed mapped data can be consumed");
          ++consume_count;
          ranges.clear();
          cpu_writes.clear();
          bytes_used = 0;
          queued_ranges = 0;
        });
  }

  void CheckRetained(unsigned expected_cpu_writes) const {
    Check(ranges == std::vector<unsigned>({0, 4}), "failed flush retains all ranges");
    Check(bytes_used == 8 && queued_ranges == 2, "failed flush retains offsets and tracking");
    Check(cpu_writes.size() == expected_cpu_writes, "failed flush retains recorded CPU writes");
    Check(consume_count == 0, "failed flush never consumes or retires the buffer");
  }
};

}  // namespace

int main() {
  Batch batch;
  Check(!batch.Flush(), "a fence failure propagates");
  Check(batch.map_count == 0 && batch.phases == "w", "Map is not attempted before completion");
  batch.CheckRetained(2);

  batch.fence_success = true;
  batch.phases.clear();
  Check(!batch.Flush(), "a Map failure propagates");
  Check(batch.map_count == 1 && batch.phases == "wm", "Map failure skips consumption");
  batch.CheckRetained(3);

  batch.map_success = true;
  batch.phases.clear();
  Check(batch.Flush(), "retry succeeds after the fence and Map recover");
  Check(batch.phases == "wmc", "completion, mapping and consumption stay ordered");
  Check(batch.consume_count == 1 && batch.ranges.empty() && batch.cpu_writes.empty(),
        "the preserved batch is consumed once after recovery");
  Check(batch.bytes_used == 0 && batch.queued_ranges == 0,
        "retirement occurs only after a successful flush");
  std::puts("PASS: batch fence/Map failures preserve pending data and retry safely");
}
