#include "ts_bridge.h"

#include <godot_cpp/variant/char_string.hpp>

#include <cstdlib>

extern "C" {
struct V8JsTsResult {
    char *code;
    char *source_map;
    char *error;
};

V8JsTsResult *libram_ts_compile(const char *filename, const char *source);
void libram_ts_free_result(V8JsTsResult *result);
int libram_ts_map_location(const char *source_map, uint32_t line, uint32_t column, uint32_t *out_line, uint32_t *out_column);
}

namespace libram {

using namespace godot;

bool is_typescript_path(const godot::String &p_path) {
    const String extension = p_path.get_extension().to_lower();
    return extension == "ts" || extension == "tsx";
}

bool map_typescript_location(const godot::String &p_source_map, uint32_t p_line, uint32_t p_column,
                             uint32_t *p_out_line, uint32_t *p_out_column) {
    if (p_out_line == nullptr || p_out_column == nullptr) return false;
    CharString map_utf8 = p_source_map.utf8();
    uint32_t line = 0;
    uint32_t column = 0;
    if (libram_ts_map_location(map_utf8.get_data(), p_line, p_column, &line, &column) == 0) return false;
    *p_out_line = line;
    *p_out_column = column;
    return true;
}

bool transpile_typescript(const godot::String &p_path, const godot::String &p_source,
                          String *p_code, String *p_source_map, String *p_error) {
    if (p_code == nullptr) return false;
    CharString path_utf8 = p_path.utf8();
    CharString source_utf8 = p_source.utf8();
    V8JsTsResult *result = libram_ts_compile(path_utf8.get_data(), source_utf8.get_data());
    if (result == nullptr) {
        if (p_error != nullptr) *p_error = "Oxc bridge returned no result";
        return false;
    }
    const bool success = result->error != nullptr && result->error[0] == '\0';
    if (success) {
        *p_code = String::utf8(result->code != nullptr ? result->code : "");
        if (p_source_map != nullptr) *p_source_map = String::utf8(result->source_map != nullptr ? result->source_map : "");
        if (p_error != nullptr) *p_error = String();
    } else if (p_error != nullptr) {
        *p_error = result->error != nullptr ? String::utf8(result->error) : String("Oxc transform failed");
    }
    libram_ts_free_result(result);
    return success;
}

} // namespace libram
