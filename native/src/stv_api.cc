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

// The stv_* C ABI Dart drives through native assets. Every entry point
// validates its arguments and routes to the engine, which queues the work onto
// its render thread. Nothing here blocks and nothing here touches GL.

#include "stv_api.h"

#include <cstdint>
#include <string>

#include "stv_gl_engine.h"
#include "stv_vk_producer.h"

namespace {

using plugin_shadertoy_view::StvFindVkProducer;
using plugin_shadertoy_view::StvGlEngine;
using plugin_shadertoy_view::StvVkProducer;

// The ABI carries the platform-view id as uint64 (it is an opaque token to
// Dart), while the embedder assigns it as int32. Anything that does not fit is
// not a live view.
bool ToViewId(uint64_t view_id, int32_t& out) {
  if (view_id > static_cast<uint64_t>(INT32_MAX)) {
    return false;
  }
  out = static_cast<int32_t>(view_id);
  return true;
}

}  // namespace

extern "C" {

int32_t stv_set_shader_source(uint64_t view_id, const char* frag_src) {
  int32_t id = 0;
  if (frag_src == nullptr || !ToViewId(view_id, id)) {
    return STV_ERR_INVALID;
  }
  if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
    vk->SetShaderSource(std::string(frag_src));
  } else {
    StvGlEngine::Instance().SetShaderSource(id, std::string(frag_src));
  }
  return STV_OK;
}

int32_t stv_set_shader_file(uint64_t view_id, const char* path) {
  int32_t id = 0;
  if (path == nullptr || !ToViewId(view_id, id)) {
    return STV_ERR_INVALID;
  }
  if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
    vk->SetShaderFile(std::string(path));
  } else {
    StvGlEngine::Instance().SetShaderFile(id, std::string(path));
  }
  return STV_OK;
}

void stv_set_paused(uint64_t view_id, int32_t paused) {
  int32_t id = 0;
  if (ToViewId(view_id, id)) {
    if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
      vk->SetPaused(paused != 0);
    } else {
      StvGlEngine::Instance().SetPaused(id, paused != 0);
    }
  }
}

void stv_set_time_scale(uint64_t view_id, double scale) {
  int32_t id = 0;
  if (ToViewId(view_id, id)) {
    if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
      vk->SetTimeScale(scale);
    } else {
      StvGlEngine::Instance().SetTimeScale(id, scale);
    }
  }
}

void stv_restart_time(uint64_t view_id) {
  int32_t id = 0;
  if (ToViewId(view_id, id)) {
    if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
      vk->RestartTime();
    } else {
      StvGlEngine::Instance().RestartTime(id);
    }
  }
}

void stv_set_media_dir(uint64_t view_id, const char* dir) {
  int32_t id = 0;
  if (dir != nullptr && ToViewId(view_id, id)) {
    if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
      vk->SetMediaDir(std::string(dir));
    } else {
      StvGlEngine::Instance().SetMediaDir(id, std::string(dir));
    }
  }
}

void stv_set_audio_enabled(uint64_t view_id, int32_t enable) {
  int32_t id = 0;
  if (ToViewId(view_id, id)) {
    if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
      vk->SetAudioEnabled(enable != 0);
    } else {
      StvGlEngine::Instance().SetAudioEnabled(id, enable != 0);
    }
  }
}

void stv_set_render_scale(uint64_t view_id, double scale) {
  int32_t id = 0;
  if (ToViewId(view_id, id)) {
    if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
      vk->SetRenderScale(scale);
    } else {
      StvGlEngine::Instance().SetRenderScale(id, scale);
    }
  }
}

void stv_set_target_fps(uint64_t view_id, double fps) {
  int32_t id = 0;
  if (ToViewId(view_id, id)) {
    if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
      vk->SetTargetFps(fps);
    } else {
      StvGlEngine::Instance().SetTargetFps(id, fps);
    }
  }
}

int32_t stv_last_error(uint64_t view_id, char* buf, size_t len) {
  int32_t id = 0;
  if (buf == nullptr || len == 0 || !ToViewId(view_id, id)) {
    return STV_ERR_INVALID;
  }
  if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
    return vk->LastError(buf, len);
  }
  return StvGlEngine::Instance().LastError(id, buf, len);
}

int32_t stv_stats(uint64_t view_id, StvStats* out) {
  int32_t id = 0;
  // struct_size is the ABI's forward-compatibility handle: a caller built
  // against a smaller StvStats declares its size and only that much is filled.
  // A size that could not name even the field itself is malformed.
  if (out == nullptr || out->struct_size < sizeof(size_t) ||
      !ToViewId(view_id, id)) {
    return STV_ERR_INVALID;
  }
  if (StvVkProducer* vk = StvFindVkProducer(id); vk != nullptr) {
    return vk->Stats(out) ? STV_OK : STV_ERR_NO_VIEW;
  }
  return StvGlEngine::Instance().Stats(id, out) ? STV_OK : STV_ERR_NO_VIEW;
}

}  // extern "C"
