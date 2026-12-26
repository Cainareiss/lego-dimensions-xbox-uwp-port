#pragma once

#include <cstdint>
#include <limits>

namespace rex::graphics::d3d12::detail {

// Mapping a readback heap does not synchronize it with GPU writes. A mapped
// allocation is readable only after the submission that wrote these bytes has
// actually completed. UINT64_MAX is D3D12's removed-device sentinel, not a fence.
constexpr bool IsReadbackRangeComplete(uint32_t requested_bytes, uint32_t capacity,
                                       uint32_t written_bytes, uint64_t written_submission,
                                       uint64_t completed_submission) {
  return requested_bytes != 0 && requested_bytes <= capacity &&
         requested_bytes <= written_bytes && written_bytes <= capacity &&
         written_submission != 0 &&
         completed_submission != std::numeric_limits<uint64_t>::max() &&
         written_submission <= completed_submission;
}

// Keep a batch, including its CPU-write tracking, intact until both completion
// and mapping succeed. The consumer is the only phase allowed to retire it.
template <typename Await, typename Map, typename Consume>
bool CompleteReadbackBatch(Await&& await, Map&& map, Consume&& consume) {
  if (!await()) {
    return false;
  }
  auto* mapping = map();
  if (!mapping) {
    return false;
  }
  consume(mapping);
  return true;
}

}  // namespace rex::graphics::d3d12::detail
