// Xbox Dev Mode debugger hooks.  The desktop implementation uses debugger
// APIs outside the WindowsStore partition; keep the runtime non-invasive when
// those APIs are unavailable.

#include <rex/dbg.h>

namespace rex::debug {

bool IsDebuggerAttached() { return false; }

void Break() {}

namespace detail {
void DebugPrint(const char*) {}
}  // namespace detail

}  // namespace rex::debug
