#include "svelte_importer.h"

#include "v8_engine.h"

#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/classes/resource_saver.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

using namespace godot;

namespace libram {

void SvelteModule::_bind_methods() {
    ClassDB::bind_method(D_METHOD("set_compiled_code", "code"), &SvelteModule::set_compiled_code);
    ClassDB::bind_method(D_METHOD("get_compiled_code"), &SvelteModule::get_compiled_code);
    ClassDB::bind_method(D_METHOD("set_compiled_hmr_code", "code"), &SvelteModule::set_compiled_hmr_code);
    ClassDB::bind_method(D_METHOD("get_compiled_hmr_code"), &SvelteModule::get_compiled_hmr_code);
    ClassDB::bind_method(D_METHOD("set_source_md5", "md5"), &SvelteModule::set_source_md5);
    ClassDB::bind_method(D_METHOD("get_source_md5"), &SvelteModule::get_source_md5);

    ADD_PROPERTY(PropertyInfo(Variant::STRING, "compiled_code"), "set_compiled_code", "get_compiled_code");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "compiled_hmr_code"), "set_compiled_hmr_code", "get_compiled_hmr_code");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "source_md5"), "set_source_md5", "get_source_md5");
}

String SvelteImportPlugin::_get_importer_name() const { return "libram.svelte"; }
String SvelteImportPlugin::_get_visible_name() const { return "Svelte Component"; }
int32_t SvelteImportPlugin::_get_preset_count() const { return 1; }
String SvelteImportPlugin::_get_preset_name(int32_t) const { return "Default"; }
PackedStringArray SvelteImportPlugin::_get_recognized_extensions() const { return PackedStringArray{"svelte"}; }
TypedArray<Dictionary> SvelteImportPlugin::_get_import_options(const String &, int32_t) const { return TypedArray<Dictionary>(); }
String SvelteImportPlugin::_get_save_extension() const { return "res"; }
String SvelteImportPlugin::_get_resource_type() const { return "SvelteModule"; }
float SvelteImportPlugin::_get_priority() const { return 1.0f; }
int32_t SvelteImportPlugin::_get_import_order() const { return 0; }
int32_t SvelteImportPlugin::_get_format_version() const { return 1; }
bool SvelteImportPlugin::_get_option_visibility(const String &, const StringName &, const Dictionary &) const { return true; }
bool SvelteImportPlugin::_can_import_threaded() const { return false; }

Error SvelteImportPlugin::_import(const String &p_source_file, const String &p_save_path, const Dictionary &,
                                  const TypedArray<String> &, const TypedArray<String> &) const {
    if (!FileAccess::file_exists(p_source_file)) {
        return ERR_FILE_NOT_FOUND;
    }

    const String source = FileAccess::get_file_as_string(p_source_file);
    V8Engine *engine = V8Engine::get();
    if (engine == nullptr) {
        UtilityFunctions::push_error("Libram: V8Engine unavailable while importing ", p_source_file);
        return ERR_UNAVAILABLE;
    }

    String compiled_code;
    String compiled_hmr_code;
    String error;

    if (!engine->compile_svelte(source, p_source_file, &compiled_code, &error, false)) {
        UtilityFunctions::push_error("Libram: failed to import ", p_source_file, ": ", error);
        return ERR_COMPILATION_FAILED;
    }
    if (!engine->compile_svelte(source, p_source_file, &compiled_hmr_code, &error, true)) {
        UtilityFunctions::push_error("Libram: failed to import (hmr) ", p_source_file, ": ", error);
        return ERR_COMPILATION_FAILED;
    }

    const String source_md5 = FileAccess::get_md5(p_source_file);

    Ref<SvelteModule> mod;
    mod.instantiate();
    mod->set_compiled_code(compiled_code);
    mod->set_compiled_hmr_code(compiled_hmr_code);
    mod->set_source_md5(source_md5);

    return ResourceSaver::get_singleton()->save(mod, p_save_path + String(".res"));
}

void LibramEditorPlugin::_enter_tree() {
    svelte_importer_.instantiate();
    add_import_plugin(svelte_importer_);
}

void LibramEditorPlugin::_exit_tree() {
    if (svelte_importer_.is_valid()) {
        remove_import_plugin(svelte_importer_);
        svelte_importer_.unref();
    }
}

bool load_precompiled_svelte(const String &path, bool want_hmr, String *out_code) {
    if (out_code == nullptr) return false;
    if (!path.ends_with(".svelte") || !path.begins_with("res://")) return false;
    if (!FileAccess::file_exists(path + String(".import"))) return false;

    Ref<Resource> res = ResourceLoader::get_singleton()->load(path, "SvelteModule");
    if (res.is_null()) return false;
    SvelteModule *mod = Object::cast_to<SvelteModule>(res.ptr());
    if (mod == nullptr) return false;

    if (FileAccess::file_exists(path)) {
        const String disk_md5 = FileAccess::get_md5(path);
        const String stored_md5 = mod->get_source_md5();
        if (!disk_md5.is_empty() && !stored_md5.is_empty() && disk_md5 != stored_md5) {
            return false;
        }
    }

    const String code = (want_hmr && !mod->get_compiled_hmr_code().is_empty())
        ? mod->get_compiled_hmr_code()
        : mod->get_compiled_code();
    if (code.is_empty()) return false;

    *out_code = code;
    return true;
}

} // namespace libram
