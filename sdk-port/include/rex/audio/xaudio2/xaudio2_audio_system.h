#pragma once

#include <xaudio2.h>
#include <wrl/client.h>

#include <rex/audio/audio_system.h>

namespace rex::audio::xaudio2 {

// Inbox XAudio 2.9 is available to UWP packages, unlike SDL3's Win32 backend.
class XAudio2AudioSystem final : public AudioSystem {
 public:
  explicit XAudio2AudioSystem(runtime::FunctionDispatcher* dispatcher);
  ~XAudio2AudioSystem() override;

  static bool IsAvailable() { return true; }
  static std::unique_ptr<AudioSystem> Create(runtime::FunctionDispatcher* dispatcher);

  void Shutdown() override;

 protected:
  X_STATUS CreateDriver(size_t index, rex::thread::Semaphore* semaphore,
                        AudioDriver** out_driver) override;
  void DestroyDriver(AudioDriver* driver) override;

 private:
  bool EnsureEngine();
  Microsoft::WRL::ComPtr<IXAudio2> engine_;
  IXAudio2MasteringVoice* mastering_voice_ = nullptr;
  uint32_t output_channels_ = 2;
};

}  // namespace rex::audio::xaudio2
