/*
 * Copyright 2026 Toyota Connected North America
 * Copyright 2026 Joel Winarske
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
 * Adapted from maplibre_view's decode-only StandardMessageCodec reader. The
 * nested reader lambdas became a small cursor type (so each step is separately
 * readable and testable) and the bounds arithmetic is written as subtraction so
 * it cannot wrap on a 32-bit size_t.
 */

#ifndef STV_STANDARD_CODEC_H_
#define STV_STANDARD_CODEC_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace plugin_shadertoy_view {
namespace codec_detail {

// StandardMessageCodec type tags this reader understands.
inline constexpr uint8_t kTypeNull = 0;
inline constexpr uint8_t kTypeString = 7;
inline constexpr uint8_t kTypeMap = 13;

// A bounds-checked forward cursor over the encoded message.
//
// Every read is checked against the remaining byte count before it advances,
// and the checks are written as `remaining() < want` rather than
// `pos + want > size` so they cannot wrap.
class Cursor {
 public:
  Cursor(const uint8_t* data, size_t size) : data_(data), size_(size) {}

  [[nodiscard]] size_t remaining() const noexcept { return size_ - pos_; }

  [[nodiscard]] bool ReadByte(uint8_t& out) noexcept {
    if (remaining() < 1) {
      return false;
    }
    out = data_[pos_++];
    return true;
  }

  // Size field: <254 inline; 254 => uint16 LE; 255 => uint32 LE.
  [[nodiscard]] bool ReadSize(uint32_t& out) noexcept {
    uint8_t tag = 0;
    if (!ReadByte(tag)) {
      return false;
    }
    if (tag < 254) {
      out = tag;
      return true;
    }
    const size_t width = (tag == 254) ? 2 : 4;
    if (remaining() < width) {
      return false;
    }
    uint32_t value = 0;
    for (size_t byte = 0; byte < width; ++byte) {
      value |= static_cast<uint32_t>(data_[pos_ + byte]) << (8 * byte);
    }
    pos_ += width;
    out = value;
    return true;
  }

  // A string value, or a null read as the empty string.
  [[nodiscard]] bool ReadString(std::string& out) {
    uint8_t type = 0;
    if (!ReadByte(type)) {
      return false;
    }
    if (type == kTypeNull) {
      out.clear();
      return true;
    }
    if (type != kTypeString) {
      return false;
    }
    uint32_t length = 0;
    if (!ReadSize(length) || remaining() < length) {
      return false;
    }
    out.assign(reinterpret_cast<const char*>(data_ + pos_), length);
    pos_ += length;
    return true;
  }

 private:
  const uint8_t* data_;
  size_t size_;
  size_t pos_{0};
};

}  // namespace codec_detail

// Minimal reader for a Flutter StandardMessageCodec message whose top value is
// a Map<String, String> — the shape ShadertoyView sends as platform-view
// creationParams. Everything is encoded as a string on the Dart side so this
// stays free of the 8-byte alignment the full codec needs for float64.
//
// This is a decode-only subset, not the full StandardMessageCodec. Unknown
// value types and any malformed input yield an empty map. Size fields are
// little-endian, matching the WriteBuffer host order on the arm64/x86/riscv64
// targets.
inline std::unordered_map<std::string, std::string> DecodeStringMap(
    const uint8_t* data,
    size_t size) {
  std::unordered_map<std::string, std::string> out;
  if (data == nullptr || size == 0) {
    return out;
  }
  codec_detail::Cursor cursor(data, size);

  uint8_t top = 0;
  if (!cursor.ReadByte(top) || top != codec_detail::kTypeMap) {
    return {};
  }
  uint32_t count = 0;
  if (!cursor.ReadSize(count)) {
    return {};
  }
  // A truthful entry costs at least two bytes (a type tag for the key and one
  // for the value), so a forged four-billion-entry header cannot make us
  // allocate or loop beyond what the buffer could actually hold.
  if (count > cursor.remaining() / 2) {
    return {};
  }
  for (uint32_t entry = 0; entry < count; ++entry) {
    std::string key;
    std::string value;
    if (!cursor.ReadString(key) || !cursor.ReadString(value)) {
      return {};
    }
    out.insert_or_assign(std::move(key), std::move(value));
  }
  return out;
}

}  // namespace plugin_shadertoy_view

#endif  // STV_STANDARD_CODEC_H_
