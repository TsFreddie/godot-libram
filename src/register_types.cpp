#include "javascript.h"
#include "script_language.h"
#include "svelte_control.h"
#include "svelte_importer.h"
#include "v8_engine.h"

#include <godot_cpp/classes/editor_plugin_registration.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/godot.hpp>

using namespace godot;

namespace {

libram::JavaScript *javascript_singleton = nullptr;

void initialize_libram(ModuleInitializationLevel level) {
    if (level == MODULE_INITIALIZATION_LEVEL_SCENE) {
        ClassDB::register_class<libram::JavaScript>();
        ClassDB::register_class<libram::SvelteControl>();
        ClassDB::register_class<libram::SvelteModule>();
        ClassDB::register_class<libram::JavaScriptScript>();
        ClassDB::register_abstract_class<libram::JavaScriptLanguage>();
        ClassDB::register_class<libram::SvelteScript>();
        ClassDB::register_abstract_class<libram::SvelteLanguage>();
        ClassDB::register_abstract_class<libram::JavaScriptResourceFormatLoader>();
        ClassDB::register_abstract_class<libram::JavaScriptResourceFormatSaver>();

        javascript_singleton = memnew(libram::JavaScript());
        Engine::get_singleton()->register_singleton("JavaScript", javascript_singleton);

        libram::register_libram_language();
    } else if (level == MODULE_INITIALIZATION_LEVEL_EDITOR) {
        ClassDB::register_class<libram::SvelteImportPlugin>();
        ClassDB::register_class<libram::LibramEditorPlugin>();
        EditorPlugins::add_by_type<libram::LibramEditorPlugin>();
    }
}

void deinitialize_libram(ModuleInitializationLevel level) {
    if (level != MODULE_INITIALIZATION_LEVEL_SCENE) return;

    libram::unregister_libram_language();
    if (javascript_singleton != nullptr) {
        Engine::get_singleton()->unregister_singleton("JavaScript");
        memdelete(javascript_singleton);
        javascript_singleton = nullptr;
    }
    // The isolate is intentionally left to process teardown. Script resources
    // may still hold v8::Global handles while Godot frees them, and disposing
    // the isolate before those handles are reset would abort the process.
    // reloadable = false means this extension never unloads in a live process.
}

} // namespace

extern "C" {

GDExtensionBool GDE_EXPORT libram_library_init(GDExtensionInterfaceGetProcAddress p_get_proc_address, GDExtensionClassLibraryPtr p_library, GDExtensionInitialization *r_initialization) {
    GDExtensionBinding::InitObject init_object(p_get_proc_address, p_library, r_initialization);
    init_object.register_initializer(initialize_libram);
    init_object.register_terminator(deinitialize_libram);
    init_object.set_minimum_library_initialization_level(MODULE_INITIALIZATION_LEVEL_SCENE);
    return init_object.init();
}

} // extern "C"
