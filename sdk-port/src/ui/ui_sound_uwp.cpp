#include <rex/ui/ui_sound.h>

#include <array>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <xaudio2.h>
#include <wrl/client.h>

#include <rex/logging.h>

namespace rex::ui {
namespace {

struct CachedSound {
  std::array<uint8_t, sizeof(WAVEFORMATEXTENSIBLE)> format{};
  std::vector<uint8_t> samples;
  IXAudio2SourceVoice* voice = nullptr;
};

std::mutex g_mutex;
Microsoft::WRL::ComPtr<IXAudio2> g_engine;
IXAudio2MasteringVoice* g_mastering_voice = nullptr;
bool g_device_failed = false;
std::unordered_map<std::filesystem::path, std::unique_ptr<CachedSound>> g_cache;

uint32_t ReadU32(const uint8_t* bytes) {
  uint32_t value;
  std::memcpy(&value, bytes, sizeof(value));
  return value;
}

bool LoadWav(const std::filesystem::path& path, CachedSound& sound) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) {
    return false;
  }
  auto length = input.tellg();
  if (length < 12 || length > 32 * 1024 * 1024) {
    return false;
  }
  std::vector<uint8_t> bytes(static_cast<size_t>(length));
  input.seekg(0);
  if (!input.read(reinterpret_cast<char*>(bytes.data()), bytes.size()) ||
      std::memcmp(bytes.data(), "RIFF", 4) || std::memcmp(bytes.data() + 8, "WAVE", 4)) {
    return false;
  }
  bool have_format = false;
  for (size_t offset = 12; offset + 8 <= bytes.size();) {
    const uint8_t* chunk = bytes.data() + offset;
    uint32_t chunk_size = ReadU32(chunk + 4);
    offset += 8;
    if (chunk_size > bytes.size() - offset) {
      return false;
    }
    if (!std::memcmp(chunk, "fmt ", 4)) {
      if (chunk_size < 16 || chunk_size > sound.format.size()) {
        return false;
      }
      std::memcpy(sound.format.data(), bytes.data() + offset, chunk_size);
      const auto* format = reinterpret_cast<const WAVEFORMATEX*>(sound.format.data());
      if (format->nChannels == 0 || format->nSamplesPerSec == 0 ||
          format->nBlockAlign == 0 || size_t(format->cbSize) + sizeof(WAVEFORMATEX) >
                                      sound.format.size()) {
        return false;
      }
      have_format = true;
    } else if (!std::memcmp(chunk, "data", 4)) {
      sound.samples.assign(bytes.begin() + offset, bytes.begin() + offset + chunk_size);
    }
    offset += size_t(chunk_size) + (chunk_size & 1u);
  }
  return have_format && !sound.samples.empty();
}

bool EnsureDevice() {
  if (g_engine) {
    return true;
  }
  if (g_device_failed) {
    return false;
  }
  HRESULT hr = XAudio2Create(&g_engine, 0, XAUDIO2_DEFAULT_PROCESSOR);
  if (SUCCEEDED(hr)) {
    hr = g_engine->CreateMasteringVoice(&g_mastering_voice, XAUDIO2_DEFAULT_CHANNELS,
                                        XAUDIO2_DEFAULT_SAMPLERATE, 0, nullptr, nullptr,
                                        AudioCategory_GameEffects);
  }
  if (FAILED(hr)) {
    REXLOG_WARN("UWP UI sound device unavailable: {:#x}", uint32_t(hr));
    g_engine.Reset();
    g_device_failed = true;
    return false;
  }
  return true;
}

}  // namespace

bool PlayUiSound(const std::filesystem::path& wav_path) {
  std::lock_guard lock(g_mutex);
  auto [it, inserted] = g_cache.try_emplace(wav_path, nullptr);
  if (inserted) {
    auto sound = std::make_unique<CachedSound>();
    if (LoadWav(wav_path, *sound) && EnsureDevice()) {
      HRESULT hr = g_engine->CreateSourceVoice(
          &sound->voice, reinterpret_cast<const WAVEFORMATEX*>(sound->format.data()));
      if (SUCCEEDED(hr)) {
        hr = sound->voice->Start();
      }
      if (SUCCEEDED(hr)) {
        it->second = std::move(sound);
      } else if (sound->voice) {
        sound->voice->DestroyVoice();
      }
    }
    if (!it->second) {
      REXLOG_WARN("UWP UI sound unavailable: {}", wav_path.string());
    }
  }
  auto* sound = it->second.get();
  if (!sound) {
    return false;
  }
  XAUDIO2_VOICE_STATE state{};
  sound->voice->GetState(&state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
  if (state.BuffersQueued >= 8) {
    return false;
  }
  XAUDIO2_BUFFER buffer{};
  buffer.Flags = XAUDIO2_END_OF_STREAM;
  buffer.AudioBytes = UINT32(sound->samples.size());
  buffer.pAudioData = sound->samples.data();
  return SUCCEEDED(sound->voice->SubmitSourceBuffer(&buffer));
}

void ShutdownUiSound() {
  std::lock_guard lock(g_mutex);
  for (auto& [path, sound] : g_cache) {
    if (sound && sound->voice) {
      sound->voice->DestroyVoice();
    }
  }
  g_cache.clear();
  if (g_mastering_voice) {
    g_mastering_voice->DestroyVoice();
    g_mastering_voice = nullptr;
  }
  g_engine.Reset();
  g_device_failed = false;
}

}  // namespace rex::ui
