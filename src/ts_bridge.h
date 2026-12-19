#pragma once

#include <godot_cpp/variant/string.hpp>

namespace libram {

// Transpiles TypeScript/TSX source to JavaScript using the bundled Oxc bridge.
// Returns false and fills p_error on failure. p_source_map receives the JSON
// source map produced by Oxc.
bool transpile_typescript(const godot::String &p_path, const godot::String &p_source,
                          godot::String *p_code, godot::String *p_source_map, godot::String *p_error);

bool is_typescript_path(const godot::String &p_path);

// Maps a generated JavaScript line/column (0-based) through an Oxc source map.
// Returns false when the map has no mapping for that position.
bool map_typescript_location(const godot::String &p_source_map, uint32_t p_line, uint32_t p_column,
                             uint32_t *p_out_line, uint32_t *p_out_column);

} // namespace libram
