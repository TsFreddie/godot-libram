#pragma once

#include <godot_cpp/classes/control.hpp>
#include <godot_cpp/variant/string.hpp>

#include <v8.h>

#include <vector>

namespace libram {

class SvelteControl : public godot::Control {
    GDCLASS(SvelteControl, godot::Control)

    godot::String svelte_file;
    v8::Global<v8::Value> mounted_;

protected:
    static void _bind_methods();
    void _notification(int p_what);

public:
    SvelteControl();
    ~SvelteControl() override;

    void set_svelte_file(const godot::String &p_file);
    godot::String get_svelte_file() const { return svelte_file; }

    void mount_svelte();
    void unmount_svelte();

    static void reload_changed(const std::vector<godot::String> &changed_paths);
};

} // namespace libram
