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

#ifndef STV_PAUSABLE_CLOCK_H_
#define STV_PAUSABLE_CLOCK_H_

#include <chrono>

namespace plugin_shadertoy_view {

// The shader clock behind iTime / iTimeDelta / iFrame.
//
// Shadertoy time must not be wall-clock elapsed time: a view that is suspended
// (scrolled out of the composited scene) or explicitly paused stops rendering,
// and if iTime kept running the animation would jump forward by the whole
// parked interval the moment it resumed. This clock only accumulates across
// intervals where it was actually running, so suspend/resume is seamless — the
// power saving costs nothing visually.
//
// @scale multiplies the rate time advances at: 1.0 is real time, 0 freezes the
// animation while the loop keeps rendering, negative runs it backwards.
//
// Single-threaded by construction: every method is called on the render thread
// that owns the view, so there is no locking. Control requests from other
// threads reach it through the engine's command queue.
class PausableClock {
 public:
  // Advance to now and return the seconds elapsed on the shader timeline since
  // the previous Tick (0 while paused). Call exactly once per rendered frame.
  double Tick() noexcept {
    const Timestamp now = Clock::now();
    const double real_delta =
        std::chrono::duration<double>(now - last_tick_).count();
    last_tick_ = now;
    // A first Tick after a long park would otherwise report the whole parked
    // interval as one frame's delta; running_ is false across a park, so the
    // delta is dropped rather than integrated.
    delta_ = running_ ? real_delta * scale_ : 0.0;
    elapsed_ += delta_;
    return delta_;
  }

  // Seconds on the shader timeline — iTime.
  [[nodiscard]] double elapsed() const noexcept { return elapsed_; }

  // Seconds the last Tick advanced by — iTimeDelta.
  [[nodiscard]] double delta() const noexcept { return delta_; }

  [[nodiscard]] bool running() const noexcept { return running_; }

  // Start or stop accumulating. Resetting the tick baseline on resume is what
  // keeps the parked interval out of the timeline.
  void SetRunning(bool running) noexcept {
    if (running == running_) {
      return;
    }
    running_ = running;
    last_tick_ = Clock::now();
  }

  void SetScale(double scale) noexcept { scale_ = scale; }

  [[nodiscard]] double scale() const noexcept { return scale_; }

  // Return iTime to zero without disturbing the running/paused state.
  void Restart() noexcept {
    elapsed_ = 0.0;
    delta_ = 0.0;
    last_tick_ = Clock::now();
  }

 private:
  using Clock = std::chrono::steady_clock;
  using Timestamp = Clock::time_point;

  Timestamp last_tick_{Clock::now()};
  double elapsed_{0.0};
  double delta_{0.0};
  double scale_{1.0};
  bool running_{true};
};

}  // namespace plugin_shadertoy_view

#endif  // STV_PAUSABLE_CLOCK_H_
