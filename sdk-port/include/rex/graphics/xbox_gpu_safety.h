#pragma once
#include <atomic>
#include <cstdint>

namespace rex::graphics::xbox {

// One producer of GPU commands, many writers invalidating pages. Capture the
// ticket BEFORE checking page validity. An invalidation racing an upload must
// force a new check on the next use, even when the range is unchanged.
class PageEpoch {
 public:
  uint64_t Read() const { return value_.load(std::memory_order_acquire); }
  void Invalidate() { value_.fetch_add(1, std::memory_order_release); }
 private:
  std::atomic<uint64_t> value_{1};
};

struct VertexResidency {
  uint32_t address = UINT32_MAX;
  uint32_t size = UINT32_MAX;
  uint64_t epoch = 0;

  bool Matches(uint32_t base, uint32_t count, uint64_t observed) const {
    return epoch == observed && address == base && size == count;
  }
};

// Independent of DRED availability. The presenter can report loss first,
// but only the command processor can safely inspect the live pipeline ring.
class LossState {
 public:
  enum State : uint32_t { kHealthy, kRequested, kClaimed };
  bool Notify() {
    State expected = kHealthy;
    return state_.compare_exchange_strong(expected, kRequested, std::memory_order_acq_rel);
  }
  bool Pending() const { return state_.load(std::memory_order_acquire) != kHealthy; }
  bool Claimed() const { return state_.load(std::memory_order_acquire) == kClaimed; }
  bool Claim() { return state_.exchange(kClaimed, std::memory_order_acq_rel) != kClaimed; }
 private:
  std::atomic<State> state_{kHealthy};
};

inline LossState loss;

// Only fence the known sequence, never match on PS or vertex count alone.
inline bool IsSceneDraw(uint64_t vs, uint64_t ps, uint32_t count, bool indexed,
                        bool memexport, uint32_t a, uint32_t b, uint32_t c) {
  return vs == 0x6C3CD43443C7AAD5ULL && ps == 0x2B9389B40F5AAFCBULL &&
         count == 798 && indexed && !memexport && a == 3456 && b == 195 && c == 477;
}

}  // namespace rex::graphics::xbox
