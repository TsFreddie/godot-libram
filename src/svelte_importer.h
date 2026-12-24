#pragma once

#include <godot_cpp/classes/editor_import_plugin.hpp>
#include <godot_cpp/classes/editor_plugin.hpp>
#include <godot_cpp/classes/resource.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/string_name.hpp>
#include <godot_cpp/variant/typed_array.hpp>

namespace libram {

class SvelteModule : public godot::Resource {
    GDCLASS(SvelteModule, godot::Resource)

    godot::String compiled_code_;
    godot::String compiled_hmr_code_;
    godot::String source_md5_;

protected:
    static void _bind_methods();

public:
    void set_compiled_code(const godot::String &p_code) { compiled_code_ = p_code; }
    godot::String get_compiled_code() const { return compiled_code_; }

    void set_compiled_hmr_code(const godot::String &p_code) { compiled_hmr_code_ = p_code; }
    godot::String get_compiled_hmr_code() const { return compiled_hmr_code_; }

    void set_source_md5(const godot::String &p_md5) { source_md5_ = p_md5; }
    godot::String get_source_md5() const { return source_md5_; }
};

class SvelteImportPlugin : public godot::EditorImportPlugin {
    GDCLASS(SvelteImportPlugin, godot::EditorImportPlugin)

protected:
    static void _bind_methods() {}

public:
    godot::String _get_importer_name() const override;
    godot::String _get_visible_name() const override;
    int32_t _get_preset_count() const override;
    godot::String _get_preset_name(int32_t p_preset_index) const override;
    godot::PackedStringArray _get_recognized_extensions() const override;
    godot::TypedArray<godot::Dictionary> _get_import_options(const godot::String &p_path, int32_t p_preset_index) const override;
    godot::String _get_save_extension() const override;
    godot::String _get_resource_type() const override;
    float _get_priority() const override;
    int32_t _get_import_order() const override;
    int32_t _get_format_version() const override;
    bool _get_option_visibility(const godot::String &p_path, const godot::StringName &p_option_name, const godot::Dictionary &p_options) const override;
    godot::Error _import(const godot::String &p_source_file, const godot::String &p_save_path, const godot::Dictionary &p_options,
                         const godot::TypedArray<godot::String> &p_platform_variants,
                         const godot::TypedArray<godot::String> &p_gen_files) const override;
    bool _can_import_threaded() const override;
};

class LibramEditorPlugin : public godot::EditorPlugin {
    GDCLASS(LibramEditorPlugin, godot::EditorPlugin)

    godot::Ref<SvelteImportPlugin> svelte_importer_;

protected:
    static void _bind_methods() {}

public:
    void _enter_tree() override;
    void _exit_tree() override;
};

// Attempts to load a Godot-imported SvelteModule for a res://*.svelte path.
// Returns false if unimported, missing, unreadable, or stale relative to the
// raw .svelte source on disk so callers fall back to live compilation.
bool load_precompiled_svelte(const godot::String &path, bool want_hmr, godot::String *out_code);

} // namespace libram
