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

#ifndef STV_SHARED_AUDIO_H_
#define STV_SHARED_AUDIO_H_

#include <memory>

#include "shadertoy/audio.hpp"
#include "shadertoy/program.hpp"

namespace plugin_shadertoy_view {

/// One capture device, fanned out to every view that wants audio.
///
/// Left to itself each renderer opens its own microphone the first time a
/// shader binds an audio channel, so four views meant four devices — four
/// PipeWire streams capturing the same microphone, four FFTs computed over the
/// same samples. On a target with one input that is at best waste and at worst
/// a device the second view cannot open.
///
/// Acquire() hands back a source every renderer can be given. The device is
/// opened the first time some view actually samples audio — not when the
/// handle is taken — and closed when the last handle drops. So a view created
/// with audio permitted does not put a microphone in use until it runs a
/// shader that binds an audio channel, and a process that stops using audio
/// releases the device rather than holding it for its lifetime.
///
/// A view holds a handle only while its current program actually binds an
/// audio channel: ProgramUsesAudio() answers that, and the engines re-ask on
/// every program change, so switching a view to a shader that does not sample
/// audio drops its handle. Holding the handle for as long as the view lived
/// would keep the microphone open long after the last shader that wanted it
/// had been replaced.
///
/// The wrapper exists because AudioSource makes no thread-safety promise —
/// Fill is documented as "intended to run once per rendered frame" — while the
/// Vulkan producer runs one thread per view. Fill is therefore serialized, and
/// a result is reused for a short window so N views rendering the same frame
/// share one capture rather than each driving their own.
class StvSharedAudio {
 public:
  /// A handle to the shared device. Never null: whether a device can be opened
  /// at all is not known until something samples it, and a handle whose open
  /// fails reports no data, leaving the audio channel a black stub exactly as
  /// an unavailable microphone did before.
  [[nodiscard]] static std::shared_ptr<shadertoy::AudioSource> Acquire();

  /// A source for a view whose audio is turned off: it writes one frame of
  /// silence and then reports nothing further.
  ///
  /// Handing this over rather than nothing is what makes disabling audio mean
  /// silence on both renderers. A renderer left with no source simply stops
  /// updating the texture, so the last thing captured stays on screen frozen;
  /// the Vulkan renderer pushes a silent frame itself when its source is
  /// cleared, the GL one does not. The single frame is the whole point — after
  /// it the texture is already silent, so continuing to upload zeroes every
  /// frame would only cost bandwidth.
  ///
  /// Each caller gets its own instance, because "have I pushed my frame yet" is
  /// per view.
  [[nodiscard]] static std::shared_ptr<shadertoy::AudioSource> Silence();
};

/// Whether any pass of @p program binds an audio channel.
///
/// The same question both renderers answer internally to decide whether to
/// open capture. The engines ask it here as well, because the decision to take
/// or drop a handle on the shared device belongs to whoever owns the handle,
/// and the renderers do not expose their own answer.
[[nodiscard]] bool ProgramUsesAudio(const shadertoy::ShaderProgram& program);

}  // namespace plugin_shadertoy_view

#endif  // STV_SHARED_AUDIO_H_
