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

#ifndef STV_MOUSE_STATE_H_
#define STV_MOUSE_STATE_H_

#include <cmath>

namespace plugin_shadertoy_view {

// Translates platform-view touch into Shadertoy's iMouse vec4.
//
// Shadertoy's convention, which shaders depend on precisely:
//   xy  the current pointer position while a contact is down; after release it
//       holds the last position rather than resetting, so a shader can keep
//       using it.
//   zw  the position where the press started, with the SIGNS carrying the
//       state: z is positive while the contact is down and negative once it is
//       released; w is positive only on the single frame the press began and
//       negative on every other frame.
// A shader tests `iMouse.z > 0.0` for "is dragging" and `iMouse.w > 0.0` for
// "was just clicked", so the sign handling is the whole contract.
//
// Coordinates arrive from the embedder in view-local LOGICAL pixels with the
// origin at the top-left; Shadertoy wants PHYSICAL pixels with the origin at
// the bottom-left. SetScale supplies the logical->physical ratio and SetHeight
// the physical height to flip against.
//
// Shadertoy has no multi-touch concept, so only the first contact of a sequence
// is tracked and any additional ones are ignored.
//
// Single-threaded: owned and driven by the render thread through the engine's
// command queue.
class MouseState {
 public:
  // Physical height of the render target, used for the Y flip.
  void SetHeight(float height) noexcept { height_ = height; }

  // Logical-to-physical scale, derived from the view's create size (logical)
  // and the size the resize callback reports (physical).
  void SetScale(float scale_x, float scale_y) noexcept {
    scale_x_ = scale_x;
    scale_y_ = scale_y;
  }

  void OnDown(double x, double y) noexcept {
    const float px = ToPhysicalX(x);
    const float py = ToPhysicalY(y);
    current_x_ = px;
    current_y_ = py;
    press_x_ = px;
    press_y_ = py;
    down_ = true;
    press_pending_ = true;
  }

  void OnMove(double x, double y) noexcept {
    if (!down_) {
      return;  // hover; Shadertoy only tracks a held contact
    }
    current_x_ = ToPhysicalX(x);
    current_y_ = ToPhysicalY(y);
  }

  void OnUp(double x, double y) noexcept {
    if (!down_) {
      return;
    }
    current_x_ = ToPhysicalX(x);
    current_y_ = ToPhysicalY(y);
    down_ = false;
  }

  // The gesture arena took the sequence away from this view (or it was
  // canceled). Drop the drag so the shader does not see a contact that never
  // lifts.
  void Cancel() noexcept {
    down_ = false;
    press_pending_ = false;
  }

  // Write the four iMouse components for the frame about to render, and
  // consume the one-frame press flag. Call exactly once per rendered frame.
  void Sample(float& out_x, float& out_y, float& out_z, float& out_w) noexcept {
    out_x = current_x_;
    out_y = current_y_;
    // Magnitude is the press position either way; only the sign changes. A
    // press at exactly 0 would be sign-ambiguous, so bias it to a value whose
    // negation is still distinguishable.
    const float press_x = NonZero(press_x_);
    const float press_y = NonZero(press_y_);
    out_z = down_ ? press_x : -press_x;
    out_w = (down_ && press_pending_) ? press_y : -press_y;
    press_pending_ = false;
  }

 private:
  [[nodiscard]] float ToPhysicalX(double x) const noexcept {
    return static_cast<float>(x) * scale_x_;
  }

  // Flip to Shadertoy's bottom-left origin.
  [[nodiscard]] float ToPhysicalY(double y) const noexcept {
    return height_ - (static_cast<float>(y) * scale_y_);
  }

  // A zero press coordinate cannot encode a sign; nudge it off zero so
  // `iMouse.z > 0.0` still answers correctly for a press on the left/bottom
  // edge.
  [[nodiscard]] static float NonZero(float v) noexcept {
    constexpr float kEpsilon = 1e-3F;
    return std::abs(v) < kEpsilon ? kEpsilon : std::abs(v);
  }

  float current_x_{0.0F};
  float current_y_{0.0F};
  float press_x_{0.0F};
  float press_y_{0.0F};
  float height_{0.0F};
  float scale_x_{1.0F};
  float scale_y_{1.0F};
  bool down_{false};
  bool press_pending_{false};
};

}  // namespace plugin_shadertoy_view

#endif  // STV_MOUSE_STATE_H_
