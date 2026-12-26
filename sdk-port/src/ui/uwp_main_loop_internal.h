#pragma once

#include <cstdint>

// Shared by the UWP main loop, WindowUWP and the D3D12 presenter (all in
// rexui). The main loop drives paints directly instead of relying on
// CoreDispatcher callbacks the UI thread posts to itself.
namespace rex::ui::uwp_internal {

// UI thread only.
bool HasPendingPaint();
bool RunPendingPaint();

// Any thread. Counts for the main-loop heartbeat.
void NotePresent(bool presented);
void TakePresentCounts(uint32_t* presented, uint32_t* skipped);

}  // namespace rex::ui::uwp_internal
