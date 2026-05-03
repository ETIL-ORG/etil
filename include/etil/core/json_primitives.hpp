#pragma once

// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause


#include "etil/core/dictionary.hpp"

#include <nlohmann/json.hpp>

namespace etil::core {

class ExecutionContext;
class HeapMap;
class HeapArray;

void register_json_primitives(Dictionary& dict);

// JSON ↔ ETIL value bridges. Both helpers transfer ownership into the
// returned object: heap_map_to_json takes a const ref and produces a
// detached nlohmann::json; json_to_heap_map allocates a fresh HeapMap
// with refcount=1 (caller owns).
nlohmann::json heap_map_to_json(const HeapMap& map);
HeapMap*       json_to_heap_map(const nlohmann::json& j);

bool prim_json_parse(ExecutionContext& ctx);
bool prim_json_dump(ExecutionContext& ctx);
bool prim_json_pretty(ExecutionContext& ctx);
bool prim_json_get(ExecutionContext& ctx);
bool prim_json_length(ExecutionContext& ctx);
bool prim_json_type(ExecutionContext& ctx);
bool prim_json_keys(ExecutionContext& ctx);
bool prim_json_to_map(ExecutionContext& ctx);
bool prim_json_to_array(ExecutionContext& ctx);
bool prim_map_to_json(ExecutionContext& ctx);
bool prim_array_to_json(ExecutionContext& ctx);
bool prim_json_to_value(ExecutionContext& ctx);

} // namespace etil::core
