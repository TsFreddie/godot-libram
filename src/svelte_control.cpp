#include "svelte_control.h"

#include "v8_engine.h"

#include <algorithm>
#include <utility>

#include <godot_cpp/classes/resource_uid.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

using namespace godot;

namespace libram {

namespace {
std::vector<SvelteControl *> live_svelte_controls;

String resolve_svelte_path(const String &path) {
    if (!path.begins_with("uid://")) return path;
    const String resolved = ResourceUID::uid_to_path(path);
    return resolved.is_empty() ? path : resolved;
}
} // namespace

SvelteControl::SvelteControl() {
    live_svelte_controls.push_back(this);
}

SvelteControl::~SvelteControl() {
    unmount_svelte();
    live_svelte_controls.erase(std::remove(live_svelte_controls.begin(), live_svelte_controls.end(), this), live_svelte_controls.end());
}

void SvelteControl::_bind_methods() {
    ClassDB::bind_method(D_METHOD("set_svelte_file", "path"), &SvelteControl::set_svelte_file);
    ClassDB::bind_method(D_METHOD("get_svelte_file"), &SvelteControl::get_svelte_file);
    ClassDB::bind_method(D_METHOD("mount_svelte"), &SvelteControl::mount_svelte);
    ClassDB::bind_method(D_METHOD("unmount_svelte"), &SvelteControl::unmount_svelte);
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "svelte_file", PROPERTY_HINT_FILE, "*.svelte"), "set_svelte_file", "get_svelte_file");
}

void SvelteControl::set_svelte_file(const godot::String &p_file) {
    if (svelte_file == p_file) return;
    unmount_svelte();
    svelte_file = p_file;
    if (is_node_ready()) mount_svelte();
}

void SvelteControl::mount_svelte() {
    if (svelte_file.is_empty() || !is_inside_tree()) return;
    unmount_svelte();
    String error;
    v8::Global<v8::Value> mounted;
    V8Engine *engine = V8Engine::get();
    if (engine != nullptr && engine->mount_svelte(this, svelte_file, &mounted, &error)) {
        mounted_ = std::move(mounted);
    } else {
        UtilityFunctions::push_error("SvelteControl: failed to mount ", svelte_file, ": ", error);
    }
}

void SvelteControl::unmount_svelte() {
    if (mounted_.IsEmpty()) return;
    V8Engine *engine = V8Engine::get();
    if (engine != nullptr) engine->unmount_svelte(&mounted_);
    mounted_.Reset();
}

void SvelteControl::reload_changed(const std::vector<godot::String> &changed_paths) {
    for (SvelteControl *control : live_svelte_controls) {
        if (control == nullptr) continue;
        const String path = resolve_svelte_path(control->get_svelte_file());
        bool affected = false;
        for (const String &changed : changed_paths) {
            if (changed == path) {
                affected = true;
                break;
            }
        }
        if (affected) {
            control->unmount_svelte();
            control->mount_svelte();
        }
    }
}

void SvelteControl::_notification(int p_what) {
    if (p_what == NOTIFICATION_READY) {
        mount_svelte();
    } else if (p_what == NOTIFICATION_EXIT_TREE) {
        unmount_svelte();
    }
}

} // namespace libram
