#pragma once

#include <atomic>
#include <memory>

#include <winrt/Windows.Graphics.Display.h>
#include <winrt/Windows.UI.Core.h>

#include <rex/ui/window.h>
#include <rex/ui/windowed_app_context_uwp.h>

namespace rex::ui {

class WindowUWP final : public Window {
 public:
  WindowUWP(WindowedAppContext& context, std::string_view title, uint32_t width, uint32_t height);
  ~WindowUWP() override;

  // UWP consumers must use CoreWindowSurface, never interpret this as an HWND.
  void* GetNativeWindowHandle() const override { return nullptr; }

  // Main-loop paint driving (UI thread only). RequestPaint only marks a paint
  // pending for the window the main loop drives; the loop then paints it.
  bool HasPendingPaintForMainLoop() const;
  bool RunPendingPaintFromMainLoop();

 protected:
  bool OpenImpl() override;
  void RequestCloseImpl() override;
  uint32_t GetLatestDpiImpl() const override { return dpi_; }
  void ApplyNewFullscreen() override;
  void ApplyNewDesiredLogicalSize() override;
  void ApplyNewTitle() override;
  void ApplyNewCursorVisibility(CursorVisibility) override;
  void FocusImpl() override;
  std::unique_ptr<Surface> CreateSurfaceImpl(Surface::TypeFlags allowed_types) override;
  void RequestPaintImpl() override;

 private:
  void RevokeEvents();
  void UpdateSize();
  void HandleKey(winrt::Windows::UI::Core::KeyEventArgs const& args, bool down);

  winrt::Windows::UI::Core::CoreWindow window_{nullptr};
  winrt::Windows::UI::Core::CoreDispatcher dispatcher_{nullptr};
  winrt::Windows::Graphics::Display::DisplayInformation display_{nullptr};
  winrt::Windows::UI::Core::CoreWindow::Closed_revoker closed_revoker_;
  winrt::Windows::UI::Core::CoreWindow::SizeChanged_revoker size_revoker_;
  winrt::Windows::UI::Core::CoreWindow::Activated_revoker activated_revoker_;
  winrt::Windows::UI::Core::CoreWindow::VisibilityChanged_revoker visibility_revoker_;
  winrt::Windows::UI::Core::CoreWindow::KeyDown_revoker key_down_revoker_;
  winrt::Windows::UI::Core::CoreWindow::KeyUp_revoker key_up_revoker_;
  winrt::Windows::Graphics::Display::DisplayInformation::DpiChanged_revoker dpi_revoker_;
  uint32_t dpi_ = 96;
  // CoreWindow owns the view. The token makes queued paints safe when the
  // framework closes the app while a GPU thread still has a paint queued.
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
  std::shared_ptr<std::atomic<bool>> paint_pending_ = std::make_shared<std::atomic<bool>>(false);
};

}  // namespace rex::ui
