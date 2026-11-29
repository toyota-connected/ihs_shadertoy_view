/*
 * Copyright 2026 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "stv_shared_audio.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <mutex>

namespace plugin_shadertoy_view {
namespace {

using shadertoy::AudioSource;

// How long a captured texture is reused before the device is asked again.
//
// The point of sharing is one device, not one Fill: several views rendering
// the same instant should see the same audio, and asking the source once per
// view per frame would compute the same FFT N times over the same samples.
// Eight milliseconds is shorter than a frame at 120 Hz, so this never makes a
// view sample staler audio than its own frame rate would, and never coalesces
// two frames of the same view into one capture.
constexpr auto kReuseWindow = std::chrono::milliseconds(8);

/// Serializes and de-duplicates access to one underlying capture source.
///
/// Every view's renderer is handed the same instance, and on the Vulkan
/// producer they call Fill from different threads. AudioSource promises
/// nothing about concurrency, so the lock is required for correctness rather
/// than as an optimization; the cache on top of it is what makes the sharing
/// worth having.
class SharedSource final : public AudioSource {
 public:
  SharedSource() = default;

  ~SharedSource() override {
    // The last handle dropped: release the device rather than hold a
    // microphone open for the life of the process.
    if (inner_) {
      inner_->Stop();
    }
  }

  SharedSource(const SharedSource&) = delete;
  SharedSource& operator=(const SharedSource&) = delete;
  SharedSource(SharedSource&&) = delete;
  SharedSource& operator=(SharedSource&&) = delete;

  [[nodiscard]] bool Start() override { return true; }

  void Stop() noexcept override {
    // Deliberately not forwarded. A view releasing its handle must not stop
    // capture for the others; the device is closed when the last handle drops
    // and this object is destroyed.
  }

  [[nodiscard]] bool Fill(unsigned char* dst) noexcept override {
    const std::scoped_lock lock(mutex_);
    if (!EnsureOpen()) {
      return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!have_data_ || now - captured_at_ >= kReuseWindow) {
      if (inner_->Fill(cache_.data())) {
        have_data_ = true;
        captured_at_ = now;
      }
    }
    if (!have_data_) {
      return false;  // nothing captured yet; dst is left untouched
    }
    std::memcpy(dst, cache_.data(), cache_.size());
    return true;
  }

 private:
  /// Open the device on first use. Call with mutex_ held.
  ///
  /// Deferred to here rather than done when the handle is created, because a
  /// renderer only calls Fill for a shader that actually binds an audio
  /// channel. Opening at acquire time would put a microphone in use the moment
  /// a view was created with audio permitted, whether or not anything ever
  /// sampled it.
  bool EnsureOpen() {
    if (tried_) {
      return inner_ != nullptr;  // latched: a failed open is not retried
    }
    tried_ = true;
    inner_ = shadertoy::MakeMicSource();
    if (inner_ == nullptr) {
      return false;  // no capture back-end compiled in
    }
    if (!inner_->Start()) {
      inner_.reset();  // no device or permission
      return false;
    }
    return true;
  }

  std::unique_ptr<AudioSource> inner_;
  std::mutex mutex_;
  std::array<unsigned char, shadertoy::kAudioTexBytes> cache_{};
  std::chrono::steady_clock::time_point captured_at_;
  bool have_data_ = false;
  bool tried_ = false;
};

/// Writes one frame of zeroes, then reports no data.
class SilenceSource final : public AudioSource {
 public:
  [[nodiscard]] bool Start() override { return true; }
  void Stop() noexcept override {}

  [[nodiscard]] bool Fill(unsigned char* dst) noexcept override {
    if (pushed_) {
      return false;
    }
    pushed_ = true;
    std::memset(dst, 0, shadertoy::kAudioTexBytes);
    return true;
  }

 private:
  bool pushed_ = false;
};

std::mutex g_mutex;
// Weak: the shared source lives exactly as long as some view holds a handle.
// A strong pointer here would keep the microphone open forever once any shader
// had ever used an audio channel.
std::weak_ptr<AudioSource> g_shared;

}  // namespace

std::shared_ptr<AudioSource> StvSharedAudio::Acquire() {
  const std::scoped_lock lock(g_mutex);
  if (auto existing = g_shared.lock()) {
    return existing;
  }
  auto shared = std::make_shared<SharedSource>();
  g_shared = shared;
  return shared;
}

std::shared_ptr<AudioSource> StvSharedAudio::Silence() {
  return std::make_shared<SilenceSource>();
}

bool ProgramUsesAudio(const shadertoy::ShaderProgram& program) {
  const auto pass_uses_audio = [](const shadertoy::Pass& p) {
    return std::ranges::any_of(p.channels, [](const shadertoy::Channel& c) {
      return c.kind == shadertoy::ChannelKind::kAudio;
    });
  };
  if (pass_uses_audio(program.image)) {
    return true;
  }
  for (int b = 0; b < shadertoy::kNumBuffers; ++b) {
    if (program.uses_buffer(b) &&
        pass_uses_audio(program.buffers[static_cast<std::size_t>(b)])) {
      return true;
    }
  }
  return false;
}

}  // namespace plugin_shadertoy_view
