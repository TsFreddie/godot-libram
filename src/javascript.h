#pragma once

#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/string_name.hpp>
#include <godot_cpp/variant/variant.hpp>

namespace libram {

class JavaScript : public godot::Object {
    GDCLASS(JavaScript, godot::Object)

    static JavaScript *singleton_;

protected:
    static void _bind_methods();

public:
    static JavaScript *get_singleton();

    godot::Variant eval(const godot::String &code, const godot::String &source_name = "<eval>");
    godot::Variant eval_file(const godot::String &path);
    godot::Variant call_function(const godot::String &function, const godot::Array &arguments = godot::Array());
    godot::Variant get_global(const godot::StringName &name) const;
    void set_global(const godot::StringName &name, const godot::Variant &value);
    godot::String get_last_error() const;
    bool reload_script(const godot::String &path);
    void reload_all();
    godot::String get_source_map(const godot::String &path) const;
    godot::String compile_svelte(const godot::String &source, const godot::String &path, bool hmr = false);
};

} // namespace libram
