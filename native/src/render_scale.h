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

#ifndef STV_RENDER_SCALE_H_
#define STV_RENDER_SCALE_H_

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace plugin_shadertoy_view {

// A view renders at its physical size times its render scale, and the shell
// scales the frame back up to the view. Most Shadertoy shaders cost per pixel,
// so the scale is the most direct control over how long one shader frame holds
// the GPU -- which, on a GPU that does not preempt, is how long Flutter waits.
//
// Below 1 only: rendering above the view's size would cost more and show
// nothing the compositor's scaling would keep.
inline constexpr double kDefaultRenderScale = 1.0;
inline constexpr double kMinRenderScale = 0.1;
inline constexpr double kMaxRenderScale = 1.0;

inline double ClampRenderScale(double scale) {
  if (!(scale > 0.0)) {  // also catches NaN
    return kDefaultRenderScale;
  }
  return std::clamp(scale, kMinRenderScale, kMaxRenderScale);
}

// The render extent for one axis of a view @view_px physical pixels long. 0
// stays 0 -- a view with no size yet is not renderable -- and anything else is
// at least one pixel.
inline uint32_t ScaledExtent(uint32_t view_px, double scale) {
  if (view_px == 0) {
    return 0;
  }
  const auto scaled =
      static_cast<uint32_t>(std::lround(static_cast<double>(view_px) * scale));
  return std::max<uint32_t>(scaled, 1);
}

}  // namespace plugin_shadertoy_view

#endif  // STV_RENDER_SCALE_H_
