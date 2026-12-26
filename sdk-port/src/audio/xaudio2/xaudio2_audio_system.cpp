#include <rex/audio/xaudio2/xaudio2_audio_system.h>

#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include <rex/audio/audio_driver.h>
#include <rex/audio/conversion.h>
#include <rex/audio/downmix.h>
#include <rex/audio/flags.h>
#include <rex/logging.h>

REXCVAR_DEFINE_BOOL(audio_mute, false, "Audio", "Mute audio output");
// Same master volume as the SDL driver (sdl_audio_driver.cpp), for the Xbox.
REXCVAR_DEFINE_INT32(audio_volume, 100, "Audio",
                     "Master volume in percent; above 100 boosts the game past its own level")
    .range(0, 200);

namespace rex::audio::xaudio2 {
namespace {

class XAudio2AudioDriver final : public AudioDriver, public IXAudio2VoiceCallback {
 public:
  XAudio2AudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore)
      : AudioDriver(memory), semaphore_(semaphore) {}

  ~XAudio2AudioDriver() override {
    shutting_down_.store(true);
    if (voice_) {
      voice_->Stop();
      // DestroyVoice synchronizes callbacks before the samples are reclaimed.
      voice_->DestroyVoice();
      voice_ = nullptr;
    }
    frames_.clear();
  }

  bool Initialize(IXAudio2* engine, uint32_t channels) {
    channels_ = channels;
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    format.nChannels = WORD(channels_);
    format.nSamplesPerSec = kFrequency;
    format.wBitsPerSample = 32;
    format.nBlockAlign = WORD(channels_ * sizeof(float));
    format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
    HRESULT hr = engine->CreateSourceVoice(&voice_, &format, 0,
                                          XAUDIO2_DEFAULT_FREQ_RATIO, this);
    if (FAILED(hr)) {
      REXAPU_ERROR("XAudio2 CreateSourceVoice failed: {:#x}", uint32_t(hr));
      return false;
    }
    hr = voice_->Start();
    if (FAILED(hr)) {
      REXAPU_ERROR("XAudio2 source voice start failed: {:#x}", uint32_t(hr));
      return false;
    }
    return true;
  }

  void SubmitFrame(uint32_t frame_ptr) override {
    if (failed_.load() || shutting_down_.load()) {
      semaphore_->Release(1, nullptr);
      return;
    }
    auto frame = std::make_unique<Frame>();
    const float* input = memory_->TranslateVirtual<float*>(frame_ptr);
    if (!REXCVAR_GET(audio_mute)) {
      const float gain = GetOutputGain() * (REXCVAR_GET(audio_volume) / 100.0f);
      if (channels_ == 2) {
        conversion::sequential_6_BE_to_interleaved_2_LE(
            frame->samples.data(), input, kChannelSamples, GetStereoFold(), gain);
      } else {
        conversion::sequential_6_BE_to_interleaved_6_LE(
            frame->samples.data(), input, kChannelSamples, GetSurroundMix(), gain);
      }
    }
    Frame* context = frame.get();
    XAUDIO2_BUFFER buffer{};
    buffer.AudioBytes = UINT32(kChannelSamples * channels_ * sizeof(float));
    buffer.pAudioData = reinterpret_cast<const BYTE*>(frame->samples.data());
    buffer.pContext = context;
    {
      std::lock_guard lock(mutex_);
      frames_.emplace(context, std::move(frame));
    }
    HRESULT hr = voice_->SubmitSourceBuffer(&buffer);
    if (FAILED(hr)) {
      bool release = false;
      {
        std::lock_guard lock(mutex_);
        auto it = frames_.find(context);
        if (it != frames_.end()) {
          release = !it->second->semaphore_released;
          frames_.erase(it);
        }
      }
      if (release) {
        semaphore_->Release(1, nullptr);
      }
      REXAPU_ERROR("XAudio2 SubmitSourceBuffer failed: {:#x}", uint32_t(hr));
    }
  }

 private:
  static constexpr uint32_t kFrequency = 48000;
  static constexpr size_t kChannelSamples = 256;
  struct Frame {
    std::array<float, kChannelSamples * 6> samples{};
    bool semaphore_released = false;
  };

  void STDMETHODCALLTYPE OnBufferEnd(void* context) override {
    bool release = false;
    {
      std::lock_guard lock(mutex_);
      auto it = frames_.find(static_cast<Frame*>(context));
      if (it != frames_.end()) {
        release = !it->second->semaphore_released;
        frames_.erase(it);
      }
    }
    if (release && !shutting_down_.load()) {
      semaphore_->Release(1, nullptr);
    }
  }

  void STDMETHODCALLTYPE OnVoiceError(void*, HRESULT error) override {
    if (failed_.exchange(true)) {
      return;
    }
    // An endpoint failure must not strand the emulated APU waiting for a
    // callback. Keep the sample allocations until DestroyVoice is complete.
    uint32_t release_count = 0;
    {
      std::lock_guard lock(mutex_);
      for (auto& [context, frame] : frames_) {
        if (!frame->semaphore_released) {
          frame->semaphore_released = true;
          ++release_count;
        }
      }
    }
    if (release_count && !shutting_down_.load()) {
      semaphore_->Release(release_count, nullptr);
    }
    REXAPU_ERROR("XAudio2 output voice failed: {:#x}", uint32_t(error));
  }

  void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32) override {}
  void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override {}
  void STDMETHODCALLTYPE OnStreamEnd() override {}
  void STDMETHODCALLTYPE OnBufferStart(void*) override {}
  void STDMETHODCALLTYPE OnLoopEnd(void*) override {}

  IXAudio2SourceVoice* voice_ = nullptr;
  rex::thread::Semaphore* semaphore_ = nullptr;
  uint32_t channels_ = 2;
  std::atomic<bool> shutting_down_{false};
  std::atomic<bool> failed_{false};
  std::mutex mutex_;
  std::unordered_map<Frame*, std::unique_ptr<Frame>> frames_;
};

}  // namespace

XAudio2AudioSystem::XAudio2AudioSystem(runtime::FunctionDispatcher* dispatcher)
    : AudioSystem(dispatcher) {}

XAudio2AudioSystem::~XAudio2AudioSystem() { Shutdown(); }

std::unique_ptr<AudioSystem> XAudio2AudioSystem::Create(runtime::FunctionDispatcher* dispatcher) {
  return std::make_unique<XAudio2AudioSystem>(dispatcher);
}

bool XAudio2AudioSystem::EnsureEngine() {
  if (engine_) {
    return true;
  }
  HRESULT hr = XAudio2Create(&engine_, 0, XAUDIO2_DEFAULT_PROCESSOR);
  if (FAILED(hr)) {
    REXAPU_ERROR("XAudio2Create failed: {:#x}", uint32_t(hr));
    return false;
  }
  hr = engine_->CreateMasteringVoice(&mastering_voice_, XAUDIO2_DEFAULT_CHANNELS,
                                     XAUDIO2_DEFAULT_SAMPLERATE, 0, nullptr, nullptr,
                                     AudioCategory_GameEffects);
  if (FAILED(hr)) {
    REXAPU_ERROR("XAudio2 CreateMasteringVoice failed: {:#x}", uint32_t(hr));
    engine_.Reset();
    return false;
  }
  XAUDIO2_VOICE_DETAILS details{};
  mastering_voice_->GetVoiceDetails(&details);
  output_channels_ = details.InputChannels >= 6 ? 6 : 2;
  REXAPU_INFO("UWP XAudio2 endpoint: {} ch at {} Hz; guest output {} ch",
               details.InputChannels, details.InputSampleRate, output_channels_);
  return true;
}

X_STATUS XAudio2AudioSystem::CreateDriver(size_t, rex::thread::Semaphore* semaphore,
                                         AudioDriver** out_driver) {
  *out_driver = nullptr;
  if (!EnsureEngine()) {
    return X_STATUS_UNSUCCESSFUL;
  }
  auto driver = std::make_unique<XAudio2AudioDriver>(memory_, semaphore);
  if (!driver->Initialize(engine_.Get(), output_channels_)) {
    return X_STATUS_UNSUCCESSFUL;
  }
  *out_driver = driver.release();
  return X_STATUS_SUCCESS;
}

void XAudio2AudioSystem::DestroyDriver(AudioDriver* driver) { delete driver; }

void XAudio2AudioSystem::Shutdown() {
  AudioSystem::Shutdown();
  if (mastering_voice_) {
    mastering_voice_->DestroyVoice();
    mastering_voice_ = nullptr;
  }
  engine_.Reset();
}

}  // namespace rex::audio::xaudio2
