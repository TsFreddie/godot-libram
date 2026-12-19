#include "javascript.h"

#include "script_language.h"
#include "v8_engine.h"

#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

using namespace godot;

namespace libram {

JavaScript *JavaScript::singleton_ = nullptr;

void JavaScript::_bind_methods() {
    ClassDB::bind_method(D_METHOD("eval", "code", "source_name"), &JavaScript::eval, DEFVAL("<eval>"));
    ClassDB::bind_method(D_METHOD("eval_file", "path"), &JavaScript::eval_file);
    ClassDB::bind_method(D_METHOD("call_function", "function", "arguments"), &JavaScript::call_function, DEFVAL(Array()));
    ClassDB::bind_method(D_METHOD("get_global", "name"), &JavaScript::get_global);
    ClassDB::bind_method(D_METHOD("set_global", "name", "value"), &JavaScript::set_global);
    ClassDB::bind_method(D_METHOD("get_last_error"), &JavaScript::get_last_error);
    ClassDB::bind_method(D_METHOD("reload_script", "path"), &JavaScript::reload_script);
    ClassDB::bind_method(D_METHOD("reload_all"), &JavaScript::reload_all);
    ClassDB::bind_method(D_METHOD("get_source_map", "path"), &JavaScript::get_source_map);
    ClassDB::bind_method(D_METHOD("compile_svelte", "source", "path", "hmr"), &JavaScript::compile_svelte, DEFVAL(false));
}

JavaScript *JavaScript::get_singleton() {
    return singleton_;
}

Variant JavaScript::eval(const String &code, const String &source_name) {
    V8Engine *engine = V8Engine::get();
    if (engine == nullptr) return Variant();
    engine->clear_error();
    return engine->eval(code, source_name);
}

Variant JavaScript::eval_file(const String &path) {
    Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ);
    if (file.is_null()) {
        UtilityFunctions::push_error("Libram: cannot open ", path);
        return Variant();
    }
    V8Engine *engine = V8Engine::get();
    return engine == nullptr ? Variant() : engine->eval_module(file->get_as_text(), path);
}

Variant JavaScript::call_function(const String &function, const Array &arguments) {
    V8Engine *engine = V8Engine::get();
    if (engine == nullptr) return Variant();
    engine->clear_error();
    v8::Isolate *isolate = engine->isolate();
    v8::HandleScope scope(isolate);
    v8::Context::Scope context_scope(engine->context());
    v8::TryCatch try_catch(isolate);
    v8::Local<v8::Value> callable;
    if (!engine->context()->Global()->Get(engine->context(), v8::String::NewFromUtf8(isolate, function.utf8().get_data()).ToLocalChecked()).ToLocal(&callable) ||
        !callable->IsFunction()) {
        UtilityFunctions::push_error("Libram: no global function named ", function);
        return Variant();
    }
    std::vector<v8::Local<v8::Value>> argv;
    argv.reserve(arguments.size());
    for (int64_t index = 0; index < arguments.size(); ++index) argv.push_back(engine->to_js(arguments[index]));
    v8::Local<v8::Value> result;
    if (!callable.As<v8::Function>()->Call(engine->context(), v8::Undefined(isolate), static_cast<int>(argv.size()), argv.data()).ToLocal(&result)) {
        UtilityFunctions::push_error("Libram: call to ", function, " failed: ", engine->exception_to_string(try_catch));
        return Variant();
    }
    return engine->to_variant(result);
}

Variant JavaScript::get_global(const StringName &name) const {
    V8Engine *engine = V8Engine::get();
    if (engine == nullptr) return Variant();
    v8::Isolate *isolate = engine->isolate();
    v8::HandleScope scope(isolate);
    v8::Context::Scope context_scope(engine->context());
    v8::Local<v8::Value> value;
    if (!engine->context()->Global()->Get(engine->context(), v8::String::NewFromUtf8(isolate, String(name).utf8().get_data()).ToLocalChecked()).ToLocal(&value)) return Variant();
    return engine->to_variant(value);
}

void JavaScript::set_global(const StringName &name, const Variant &value) {
    V8Engine *engine = V8Engine::get();
    if (engine == nullptr) return;
    v8::Isolate *isolate = engine->isolate();
    v8::HandleScope scope(isolate);
    v8::Context::Scope context_scope(engine->context());
    engine->context()->Global()->Set(engine->context(), v8::String::NewFromUtf8(isolate, String(name).utf8().get_data()).ToLocalChecked(), engine->to_js(value)).Check();
}

String JavaScript::get_last_error() const {
    V8Engine *engine = V8Engine::get();
    return engine == nullptr ? String("V8 is not initialized") : engine->last_error();
}

bool JavaScript::reload_script(const String &path) {
    if (V8Engine::is_initialized()) {
        V8Engine *engine = V8Engine::get();
        for (const String &changed : engine->poll_changed_modules()) engine->invalidate_module(changed);
    }
    Ref<Resource> resource = ResourceLoader::get_singleton()->load(path);
    JavaScriptScript *script = Object::cast_to<JavaScriptScript>(resource.ptr());
    if (script == nullptr) {
        UtilityFunctions::push_error("Libram: cannot reload ", path, ": not a JavaScript script");
        return false;
    }
    const Error error = script->reload_from_file(true);
    if (error != OK) UtilityFunctions::push_error("Libram: reload ", path, " failed (error ", static_cast<int>(error), ")");
    return error == OK;
}

void JavaScript::reload_all() {
    if (V8Engine::is_initialized()) {
        V8Engine *engine = V8Engine::get();
        for (const String &changed : engine->poll_changed_modules()) engine->invalidate_module(changed);
    }
    JavaScriptLanguage *language = JavaScriptLanguage::get_singleton();
    if (language != nullptr) language->_reload_all_scripts();
}

String JavaScript::get_source_map(const String &path) const {
    V8Engine *engine = V8Engine::get();
    return engine == nullptr ? String() : engine->get_source_map(path);
}

String JavaScript::compile_svelte(const String &source, const String &path, bool hmr) {
    V8Engine *engine = V8Engine::get();
    if (engine == nullptr) return String();
    engine->clear_error();
    String code;
    String error;
    if (!engine->compile_svelte(source, path, &code, &error, hmr)) {
        UtilityFunctions::push_error("Libram: Svelte compile failed: ", error);
        return String();
    }
    return code;
}

} // namespace libram
