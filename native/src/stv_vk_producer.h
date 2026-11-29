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
 *
 * The render/copy/release/submit sequence follows maplibre_view's
 * mlv_ihs_pv.cc, which is the shape proven on device.
 */

#ifndef STV_VK_PRODUCER_H_
#define STV_VK_PRODUCER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "ihs/platform_view.h"
#include "stv_api.h"
#include "stv_gl_engine.h"  // ViewConfig

namespace plugin_shadertoy_view {

/// One Vulkan-backed platform view, rendering on its own thread.
///
/// Unlike the GL path — where every view shares a single engine thread and one
/// EGL context, because per-view contexts raced on some drivers — the Vulkan
/// path gives each view a thread. Per-view state here is genuinely independent:
/// the renderer is thread-agnostic, and the device is the host's, already
/// shared by the engine and the backend. Serializing them onto one thread would
/// buy nothing and cost parallelism.
///
/// The host's queue is shared with the Flutter engine and the backend, so every
/// entry point resolves through the interposed loader from
/// ihs_pv_vulkan_context: that is what makes each submit take the shared-queue
/// lock rather than racing the engine.
///
/// All public methods are called from the platform thread and hand work to the
/// producer thread through a command queue.
class StvVkProducer {
 public:
  /// Build a producer for @view. Returns nullptr when the host's device cannot
  /// export dma-bufs, or the renderer could not be created — the caller then
  /// fails the view rather than publishing one that will never paint.
  [[nodiscard]] static std::unique_ptr<StvVkProducer> Create(
      IhsPlatformView* view,
      int32_t id,
      const IhsPvGrant& grant,
      uint32_t width,
      uint32_t height,
      double logical_width,
      double logical_height,
      const ViewConfig& config);

  ~StvVkProducer();

  // Non-copyable and non-movable: it owns a running thread that captures a
  // pointer to its own Impl.
  StvVkProducer(const StvVkProducer&) = delete;
  StvVkProducer& operator=(const StvVkProducer&) = delete;
  StvVkProducer(StvVkProducer&&) = delete;
  StvVkProducer& operator=(StvVkProducer&&) = delete;

  /// Stop and join the render thread, releasing every Vulkan object. Blocks.
  /// Called from dispose, before the shell tears the backend down.
  void Stop();

  void Resize(uint32_t width, uint32_t height);
  void SetSuspended(bool suspended);
  void Renegotiated(const IhsPvGrant& grant);
  void OnTouch(int32_t action, double x, double y);
  void CancelTouch();

  void SetShaderSource(std::string source);
  void SetShaderFile(std::string path);
  void SetPaused(bool paused);
  void SetTimeScale(double scale);
  void RestartTime();
  void SetMediaDir(std::string dir);
  void SetAudioEnabled(bool enabled);
  void SetTargetFps(double fps);
  void SetRenderScale(double scale);

  [[nodiscard]] bool Stats(StvStats* out) const;
  [[nodiscard]] int32_t LastError(char* buf, size_t len) const;

 private:
  StvVkProducer();

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/// True when the active backend is Vulkan and can export dma-bufs. Checked by
/// the factory on the platform thread before it claims a view.
[[nodiscard]] bool StvVulkanBackendAvailable();

/// Adopt @producer as the owner of @id, so the control ABI can reach it.
void StvRegisterVkProducer(int32_t id, std::unique_ptr<StvVkProducer> producer);

/// Stop and destroy the producer for @id, if it has one. Blocks on the render
/// thread joining. A no-op for a view on the GL engine.
void StvRemoveVkProducer(int32_t id);

/// The producer for @id, or null when that view is on the GL engine — which is
/// how the control ABI decides where to route a call. Safe from any thread.
[[nodiscard]] StvVkProducer* StvFindVkProducer(int32_t id);

}  // namespace plugin_shadertoy_view

#endif  // STV_VK_PRODUCER_H_
