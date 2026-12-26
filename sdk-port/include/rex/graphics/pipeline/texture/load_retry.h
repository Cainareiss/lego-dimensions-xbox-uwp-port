#pragma once

#include <cstdint>

namespace rex::graphics::texture_detail {

// Only shader views represented as host 2D arrays need the 3D-as-2D wrapper.
// Native 3D/cube views must not allocate one or fail because it is unavailable.
template <typename Bindings, typename Dimension>
std::uint32_t Get2DViewTextureMask(const Bindings& bindings, Dimension dimension_1d,
                                  Dimension dimension_2d) {
  std::uint32_t mask = 0;
  for (const auto& binding : bindings) {
    if (binding.dimension == dimension_1d || binding.dimension == dimension_2d) {
      mask |= std::uint32_t(1) << binding.fetch_constant;
    }
  }
  return mask;
}

// A known unsupported host format/extent retains the existing null-SRV
// fallback. Allocation or upload failure must not be mistaken for that case.
inline bool ShouldRejectMissingTexture(bool texture_present, bool explicitly_unsupported) {
  return !texture_present && !explicitly_unsupported;
}

// A failed upload must reject the draw and invalidate the bindings, including
// their in-sync bits. Keep the texture objects themselves so their dirty data
// can be retried without destroying resources used by earlier submissions.
template <typename PendingLoads, typename Load, typename Invalidate>
bool LoadPendingTexturesForDraw(const PendingLoads& pending_loads, Load load,
                                Invalidate invalidate) {
  for (const auto& pending_load : pending_loads) {
    if (!load(pending_load)) {
      invalidate(pending_load);
      return false;
    }
  }
  return true;
}

// Cached 3D-as-2D wrappers have their own guest-memory watches. Their host
// resource may be reused, but its data cannot be reused after a watch fires.
template <typename Texture, typename Load>
bool RefreshTextureForSampling(Texture& texture, Load load) {
  return !texture.outdated_mask() || load(texture);
}

// A guest fetch key identifies texture contents, not a particular host
// resource. Eviction/recreation or failed-upload recovery can change the SRV
// behind the same key; cached descriptor tables must observe that change.
template <typename ViewKey, typename Binding>
bool IsTextureViewKeyCurrent(const ViewKey& cached, const Binding& binding,
                             std::uint64_t binding_generation) {
  return cached.binding_generation == binding_generation && cached.key == binding.key &&
         cached.host_swizzle == binding.host_swizzle &&
         cached.swizzled_signs == binding.swizzled_signs;
}

}  // namespace rex::graphics::texture_detail
