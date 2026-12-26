// Bounded startup recovery. This is only for probes / initial device creation,
// never for reconfiguring validation on an already running D3D12 device.
#pragma once

namespace rex::ui::d3d12::detail {

// The production provider and the fault-injection test share this policy.
// release_failed_result must run before changing any process-wide debug state.
// A downgrade returns false if it is inactive or the required API is unavailable.
template <typename Create, typename Failed, typename ReleaseFailedResult,
          typename DisableGpuValidation, typename DisableDebugLayer>
auto CreateDeviceWithDiagnosticFallback(
    Create create, Failed failed, ReleaseFailedResult release_failed_result,
    DisableGpuValidation disable_gpu_validation, DisableDebugLayer disable_debug_layer) {
  auto result = create();
  if (!failed(result)) {
    return result;
  }
  release_failed_result();

  if (disable_gpu_validation()) {
    result = create();
    if (!failed(result)) {
      return result;
    }
    release_failed_result();
  }

  if (disable_debug_layer()) {
    result = create();
    if (failed(result)) {
      release_failed_result();
    }
  }
  return result;
}

}  // namespace rex::ui::d3d12::detail
