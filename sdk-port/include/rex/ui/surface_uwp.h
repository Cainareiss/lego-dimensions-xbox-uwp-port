#pragma once

#include <cmath>

#include <winrt/Windows.Graphics.Display.h>
#include <winrt/Windows.UI.Core.h>

#include <rex/ui/surface.h>

namespace rex::ui {

// A CoreWindow is an IInspectable, not an HWND. DXGI must receive this
// interface through CreateSwapChainForCoreWindow for an AppContainer view.
class CoreWindowSurface final : public Surface {
 public:
  explicit CoreWindowSurface(winrt::Windows::UI::Core::CoreWindow const& window)
      : window_(window),
        display_(winrt::Windows::Graphics::Display::DisplayInformation::GetForCurrentView()) {}

  TypeIndex GetType() const override { return kTypeIndex_WinRTCoreWindow; }

  IUnknown* core_window() const {
    return reinterpret_cast<IUnknown*>(winrt::get_abi(window_));
  }

 protected:
  bool GetSizeImpl(uint32_t& width_out, uint32_t& height_out) const override {
    auto bounds = window_.Bounds();
    double scale = display_.RawPixelsPerViewPixel();
    width_out = uint32_t(std::lround(bounds.Width * scale));
    height_out = uint32_t(std::lround(bounds.Height * scale));
    return width_out != 0 && height_out != 0;
  }

 private:
  winrt::Windows::UI::Core::CoreWindow window_{nullptr};
  winrt::Windows::Graphics::Display::DisplayInformation display_{nullptr};
};

}  // namespace rex::ui
