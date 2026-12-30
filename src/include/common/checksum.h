//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// checksum.h
//
// Identification: src/include/common/checksum.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>

namespace bumblebee {

/**
 * @brief The 64-bit FNV-1a checksum of a byte range.
 *
 * It is stored in database files, so its values must never change. That is why it is not one of the
 * hash functions of `hash.h`, which are free to.
 *
 * @param data The bytes.
 * @param size How many there are.
 * @return The checksum.
 */
inline auto Checksum(const char *data, size_t size) -> uint64_t {
  uint64_t result = 0xcbf29ce484222325ULL;
  for (size_t i = 0; i < size; i++) {
    result = (result ^ static_cast<uint8_t>(data[i])) * 0x100000001b3ULL;
  }
  return result;
}

}  // namespace bumblebee
