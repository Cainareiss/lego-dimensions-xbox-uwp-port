#pragma once

#include <windows.h>

namespace rex::arch::detail {

#if defined(_M_X64)
// Use x64 unwind metadata, not a scan of arbitrary stack words. Keep this
// helper free of allocations/destructors so even a damaged stack can be read
// under SEH. The caller supplies a COPY of the exception context.
inline bool TryUnwindHostFrame(CONTEXT* context) noexcept {
  __try {
    const DWORD64 previous_stack = context->Rsp;
    DWORD64 image_base = 0;
    PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context->Rip, &image_base, nullptr);
    if (function) {
      PVOID handler_data = nullptr;
      DWORD64 establisher_frame = 0;
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context->Rip, function,
                       context, &handler_data, &establisher_frame, nullptr);
    } else {
      // Leaf functions have no unwind entry. Their return address is at RSP.
      context->Rip = *reinterpret_cast<const DWORD64*>(context->Rsp);
      context->Rsp += sizeof(DWORD64);
    }
    return context->Rip && context->Rsp > previous_stack &&
           context->Rsp - previous_stack <= (DWORD64{1} << 20);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
#endif

}  // namespace rex::arch::detail
