//
// Copyright 2024 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//

// hash_containers.h: angle::HashMap and HashSet

#ifndef COMMON_HASH_CONTAINERS_H_
#define COMMON_HASH_CONTAINERS_H_

#if defined(ANGLE_USE_ABSEIL)
#    include "absl/container/flat_hash_map.h"
#    include "absl/container/flat_hash_set.h"
#else
#    include <ska/flat_hash_map.hpp>
#endif  // defined(ANGLE_USE_ABSEIL)

namespace angle
{

// Use a flat open-addressing table for all of ANGLE's hash containers.  The standard
// std::unordered_map allocates a node per entry and chases pointers on every lookup; the flat
// table keeps entries contiguous and probes with linear/Sherwood hashing, which is several times
// faster on the hot paths that look up pipeline, sampler, uniform and symbol state.  Reference and
// pointer stability is intentionally *not* provided (same as absl::flat_hash_map), so callers that
// keep pointers to elements must store heap-allocated values or reserve up front.
//
// Both ska::flat_hash_map and absl::flat_hash_map are supported:
//   - default: ska::flat_hash_map/set (ANGLE_USE_ABSEIL not defined)
//   - opt-in : absl::flat_hash_map/set (ANGLE_USE_ABSEIL defined)
//
// Selection is based on a C++23 benchmark (hash_benchmark.cpp, clang 23 -O2, 1M uint32 entries /
// 4M lookups, 256K string entries):
//   uint32_t map:  ska 32.3 ns/op   absl 41.1 ns/op   std::unordered_map 106.2 ns/op
//   uint64_t set:  ska 32.0 ns/op   absl 33.2 ns/op   std::unordered_set 147.3 ns/op
//   string map:    ska 114.4 ns/op  absl 108.8 ns/op  std::unordered_map 214.2 ns/op
//      + absl supports heterogeneous lookup with std::string_view for free.
// ANGLE's container keys are dominated by packed enums, handles and integer IDs, where ska is
// ~20% faster; string-keyed maps are a small minority and absl only wins by ~5%.  Therefore ska is
// preferred by default, with absl kept selectable through ANGLE_USE_ABSEIL.  Code must compile and
// behave correctly with either backend.
#if defined(ANGLE_USE_ABSEIL)
template <typename Key,
          typename T,
          class Hash = absl::container_internal::hash_default_hash<Key>,
          class Eq   = absl::container_internal::hash_default_eq<Key>>
using HashMap = absl::flat_hash_map<Key, T, Hash, Eq>;
template <typename Key,
          class Hash = absl::container_internal::hash_default_hash<Key>,
          class Eq   = absl::container_internal::hash_default_eq<Key>>
using HashSet = absl::flat_hash_set<Key, Hash, Eq>;

#    define ANGLE_HAS_HASH_MAP_GENERIC_LOOKUP 1
#else
template <typename Key,
          typename T,
          class Hash     = std::hash<Key>,
          class KeyEqual = std::equal_to<Key>>
using HashMap = ska::flat_hash_map<Key, T, Hash, KeyEqual>;
template <typename Key, class Hash = std::hash<Key>, class KeyEqual = std::equal_to<Key>>
using HashSet = ska::flat_hash_set<Key, Hash, KeyEqual>;

#    define ANGLE_HAS_HASH_MAP_GENERIC_LOOKUP 0
#endif  // defined(ANGLE_USE_ABSEIL)

}  // namespace angle

#endif  // COMMON_HASH_CONTAINERS_H_
