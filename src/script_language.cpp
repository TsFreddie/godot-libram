#include "script_language.h"

#include "javascript.h"
#include "svelte_control.h"
#include "ts_bridge.h"
#include "v8_debugger.h"

#include <godot_cpp/classes/class_db_singleton.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/engine_debugger.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/classes/resource_saver.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/callable.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/signal.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <algorithm>
#include <cstring>
#include <functional>
#include <memory>
#include <unordered_set>

using namespace godot;

namespace libram {

namespace {

// Every JavaScriptScript resource currently alive. Used by reload_all_scripts
// and by the editor hot-reload watcher.
std::vector<JavaScriptScript *> live_scripts;

v8::Local<v8::String> v8str(v8::Isolate *isolate, const String &text) {
    CharString utf8 = text.utf8();
    return v8::String::NewFromUtf8(isolate, utf8.get_data(), v8::NewStringType::kNormal, utf8.length()).ToLocalChecked();
}

String v8_to_string(v8::Isolate *isolate, v8::Local<v8::Value> value) {
    v8::String::Utf8Value utf8(isolate, value);
    return *utf8 == nullptr ? String() : String::utf8(*utf8, utf8.length());
}

bool get_string_property(v8::Local<v8::Context> context, v8::Local<v8::Object> object, const char *name, String *out) {
    v8::Local<v8::Value> value;
    if (!object->Get(context, v8str(context->GetIsolate(), name)).ToLocal(&value) || !value->IsString()) return false;
    *out = v8_to_string(context->GetIsolate(), value);
    return true;
}

Variant::Type variant_type_from_string(const String &name);

void parse_property_list(V8Engine *engine, v8::Local<v8::Context> context, v8::Local<v8::Value> properties_value, std::vector<JavaScriptProperty> &properties) {
    if (!properties_value->IsObject()) return;
    v8::Isolate *isolate = context->GetIsolate();
    v8::Local<v8::Object> properties_object = properties_value.As<v8::Object>();
    v8::Local<v8::Array> names = properties_object->GetOwnPropertyNames(context).ToLocalChecked();
    for (uint32_t index = 0; index < names->Length(); ++index) {
        v8::Local<v8::Value> name_value;
        v8::Local<v8::Value> property_value;
        if (!names->Get(context, index).ToLocal(&name_value)) continue;
        if (!properties_object->Get(context, name_value).ToLocal(&property_value)) continue;
        JavaScriptProperty property;
        property.name = StringName(v8_to_string(isolate, name_value));
        property.default_value = engine->to_variant(property_value);
        if (property_value->IsObject()) {
            v8::Local<v8::Object> property_object = property_value.As<v8::Object>();
            String type_name;
            if (get_string_property(context, property_object, "type", &type_name)) property.type = variant_type_from_string(type_name);
            v8::Local<v8::Value> default_value_in_property;
            if (property_object->Get(context, v8str(isolate, "default")).ToLocal(&default_value_in_property)) {
                property.default_value = engine->to_variant(default_value_in_property);
            }
            v8::Local<v8::Value> hint_value;
            if (property_object->Get(context, v8str(isolate, "hint")).ToLocal(&hint_value) && hint_value->IsString()) {
                String hint = v8_to_string(isolate, hint_value);
                if (hint == "range") property.hint = 1;
                else if (hint == "enum") property.hint = 2;
                else if (hint == "file") property.hint = 13;
            }
            String hint_string;
            if (get_string_property(context, property_object, "hint_string", &hint_string)) property.hint_string = hint_string;
        }
        if (property.type == Variant::NIL) property.type = property.default_value.get_type();
        properties.push_back(property);
    }
}

void parse_signal_list(v8::Local<v8::Context> context, v8::Local<v8::Value> signals_value, std::vector<StringName> &signals) {
    if (!signals_value->IsObject()) return;
    v8::Isolate *isolate = context->GetIsolate();
    v8::Local<v8::Array> names = signals_value.As<v8::Object>()->GetOwnPropertyNames(context).ToLocalChecked();
    for (uint32_t index = 0; index < names->Length(); ++index) {
        v8::Local<v8::Value> name_value;
        if (names->Get(context, index).ToLocal(&name_value)) signals.push_back(StringName(v8_to_string(isolate, name_value)));
    }
}

void collect_class_methods(v8::Local<v8::Context> context, v8::Local<v8::Object> prototype, std::vector<StringName> &methods) {
    v8::Isolate *isolate = context->GetIsolate();
    v8::Local<v8::Value> current_value = prototype;
    while (current_value->IsObject()) {
        v8::Local<v8::Object> current = current_value.As<v8::Object>();
        v8::Local<v8::Value> tag;
        if (current->HasOwnProperty(context, v8str(isolate, "__godot_class__")).FromMaybe(false) &&
            current->Get(context, v8str(isolate, "__godot_class__")).ToLocal(&tag) && tag->IsString()) break;
        v8::Local<v8::Array> names = current->GetOwnPropertyNames(context, v8::PropertyFilter::ALL_PROPERTIES).ToLocalChecked();
        for (uint32_t index = 0; index < names->Length(); ++index) {
            v8::Local<v8::Value> name_value;
            v8::Local<v8::Value> value;
            if (!names->Get(context, index).ToLocal(&name_value)) continue;
            if (!current->Get(context, name_value).ToLocal(&value)) continue;
            if (!value->IsFunction()) continue;
            String name = v8_to_string(isolate, name_value);
            if (name == "constructor") continue;
            StringName method_name(name);
            if (std::find(methods.begin(), methods.end(), method_name) == methods.end()) methods.push_back(method_name);
        }
        current_value = current->GetPrototypeV2();
    }
}

Variant::Type variant_type_from_string(const String &name) {
    if (name == "bool") return Variant::BOOL;
    if (name == "int") return Variant::INT;
    if (name == "float") return Variant::FLOAT;
    if (name == "String") return Variant::STRING;
    if (name == "StringName") return Variant::STRING_NAME;
    if (name == "NodePath") return Variant::NODE_PATH;
    if (name == "Vector2") return Variant::VECTOR2;
    if (name == "Vector2i") return Variant::VECTOR2I;
    if (name == "Vector3") return Variant::VECTOR3;
    if (name == "Vector3i") return Variant::VECTOR3I;
    if (name == "Vector4") return Variant::VECTOR4;
    if (name == "Color") return Variant::COLOR;
    if (name == "Rect2") return Variant::RECT2;
    if (name == "Array") return Variant::ARRAY;
    if (name == "Dictionary") return Variant::DICTIONARY;
    if (name == "Object") return Variant::OBJECT;
    if (name == "Resource") return Variant::OBJECT;
    if (name == "PackedStringArray") return Variant::PACKED_STRING_ARRAY;
    if (name == "PackedByteArray") return Variant::PACKED_BYTE_ARRAY;
    return Variant::NIL;
}

Dictionary property_to_dict(const JavaScriptProperty &property) {
    Dictionary result;
    result["name"] = property.name;
    result["type"] = static_cast<int64_t>(property.type);
    result["hint"] = static_cast<int64_t>(property.hint);
    result["hint_string"] = property.hint_string;
    result["usage"] = static_cast<int64_t>(property.usage);
    result["class_name"] = String();
    return result;
}

Dictionary method_to_dict(const StringName &name) {
    Dictionary result;
    result["name"] = name;
    Array args;
    Array defaults;
    result["args"] = args;
    result["default_args"] = defaults;
    result["flags"] = 0;
    result["id"] = 0;
    Dictionary return_value;
    return_value["name"] = String();
    return_value["type"] = static_cast<int64_t>(Variant::NIL);
    return_value["class_name"] = String();
    return_value["hint"] = 0;
    return_value["hint_string"] = String();
    return_value["usage"] = 0;
    result["return"] = return_value;
    return result;
}

GDExtensionPropertyInfo make_gdextension_property(const JavaScriptProperty &property) {
    GDExtensionPropertyInfo info;
    info.type = static_cast<GDExtensionVariantType>(property.type);
    info.name = memnew(StringName(property.name));
    info.class_name = memnew(StringName());
    info.hint = static_cast<uint32_t>(property.hint);
    info.hint_string = memnew(String(property.hint_string));
    info.usage = property.usage;
    return info;
}

void destroy_gdextension_property(GDExtensionPropertyInfo &info) {
    if (info.name) memdelete(static_cast<StringName *>(info.name));
    if (info.class_name) memdelete(static_cast<StringName *>(info.class_name));
    if (info.hint_string) memdelete(static_cast<String *>(info.hint_string));
}

GDExtensionMethodInfo make_gdextension_method(const StringName &name) {
    GDExtensionMethodInfo info;
    info.name = memnew(StringName(name));
    info.return_value.type = GDEXTENSION_VARIANT_TYPE_NIL;
    info.return_value.name = memnew(StringName());
    info.return_value.class_name = memnew(StringName());
    info.return_value.hint = 0;
    info.return_value.hint_string = memnew(String());
    info.return_value.usage = 0;
    info.flags = 0;
    info.id = 0;
    info.argument_count = 0;
    info.arguments = nullptr;
    info.default_argument_count = 0;
    info.default_arguments = nullptr;
    return info;
}

void destroy_gdextension_method(GDExtensionMethodInfo &info) {
    if (info.name) memdelete(static_cast<StringName *>(info.name));
    destroy_gdextension_property(info.return_value);
    if (info.arguments) memdelete_arr(info.arguments);
    if (info.default_arguments) memdelete_arr(info.default_arguments);
}

JavaScriptInstance *instance_of(GDExtensionScriptInstanceDataPtr data) {
    return static_cast<JavaScriptInstance *>(data);
}

GDExtensionBool instance_set(GDExtensionScriptInstanceDataPtr data, GDExtensionConstStringNamePtr name_pointer, GDExtensionConstVariantPtr value_pointer) {
    JavaScriptInstance *instance = instance_of(data);
    if (instance == nullptr || instance->object.IsEmpty()) return false;
    const StringName &name = *static_cast<const StringName *>(name_pointer);
    const Variant &value = *static_cast<const Variant *>(value_pointer);
    V8Engine *engine = V8Engine::get();
    if (engine == nullptr) return false;
    v8::Isolate *isolate = engine->isolate();
    v8::HandleScope scope(isolate);
    v8::Context::Scope context_scope(engine->context());
    v8::Local<v8::Object> object = instance->object.Get(isolate);
    v8::Local<v8::Context> context = engine->context();
    v8::Local<v8::Value> js_value = engine->to_js(value);

    for (const JavaScriptProperty &property : instance->script->properties) {
        if (property.name == name) {
            object->CreateDataProperty(context, v8str(isolate, String(name)), js_value).Check();
            return true;
        }
    }
    // Not a script property: let Godot handle native properties itself.
    return false;
}

GDExtensionBool instance_get(GDExtensionScriptInstanceDataPtr data, GDExtensionConstStringNamePtr name_pointer, GDExtensionVariantPtr result_pointer) {
    JavaScriptInstance *instance = instance_of(data);
    if (instance == nullptr || instance->object.IsEmpty()) return false;
    const StringName &name = *static_cast<const StringName *>(name_pointer);
    Variant &result = *static_cast<Variant *>(result_pointer);
    V8Engine *engine = V8Engine::get();
    if (engine == nullptr) return false;
    v8::Isolate *isolate = engine->isolate();
    v8::HandleScope scope(isolate);
    v8::Context::Scope context_scope(engine->context());
    v8::Local<v8::Object> object = instance->object.Get(isolate);
    v8::Local<v8::Context> context = engine->context();

    for (const JavaScriptProperty &property : instance->script->properties) {
        if (property.name == name) {
            v8::Local<v8::Value> value;
            if (object->Get(context, v8str(isolate, String(name))).ToLocal(&value) && !value->IsUndefined()) {
                result = engine->to_variant(value);
            } else {
                result = property.default_value;
            }
            return true;
        }
    }
    if (std::find(instance->script->methods.begin(), instance->script->methods.end(), name) != instance->script->methods.end()) {
        result = Callable(instance->owner, name);
        return true;
    }
    if (std::find(instance->script->signals.begin(), instance->script->signals.end(), name) != instance->script->signals.end()) {
        result = Signal(instance->owner, name);
        return true;
    }
    return false;
}

const GDExtensionPropertyInfo *instance_get_property_list(GDExtensionScriptInstanceDataPtr data, uint32_t *count) {
    JavaScriptInstance *instance = instance_of(data);
    if (instance == nullptr) { *count = 0; return nullptr; }
    const std::vector<JavaScriptProperty> &properties = instance->script->properties;
    *count = static_cast<uint32_t>(properties.size());
    if (properties.empty()) return nullptr;
    GDExtensionPropertyInfo *infos = memnew_arr(GDExtensionPropertyInfo, properties.size());
    for (size_t index = 0; index < properties.size(); ++index) infos[index] = make_gdextension_property(properties[index]);
    return infos;
}

void instance_free_property_list(GDExtensionScriptInstanceDataPtr, const GDExtensionPropertyInfo *list, uint32_t count) {
    if (list == nullptr) return;
    for (uint32_t index = 0; index < count; ++index) {
        GDExtensionPropertyInfo info = list[index];
        destroy_gdextension_property(info);
    }
    memdelete_arr(const_cast<GDExtensionPropertyInfo *>(list));
}

GDExtensionBool instance_property_can_revert(GDExtensionScriptInstanceDataPtr, GDExtensionConstStringNamePtr) { return false; }
GDExtensionBool instance_property_get_revert(GDExtensionScriptInstanceDataPtr, GDExtensionConstStringNamePtr, GDExtensionVariantPtr) { return false; }

GDExtensionObjectPtr instance_get_owner(GDExtensionScriptInstanceDataPtr data) {
    JavaScriptInstance *instance = instance_of(data);
    return instance == nullptr || instance->owner == nullptr ? nullptr : instance->owner->_owner;
}

void instance_get_property_state(GDExtensionScriptInstanceDataPtr data, GDExtensionScriptInstancePropertyStateAdd add, void *userdata) {
    JavaScriptInstance *instance = instance_of(data);
    if (instance == nullptr) return;
    for (const JavaScriptProperty &property : instance->script->properties) {
        Variant value = property.default_value;
        instance_get(data, &property.name, &value);
        add(&property.name, &value, userdata);
    }
}

const GDExtensionMethodInfo *instance_get_method_list(GDExtensionScriptInstanceDataPtr data, uint32_t *count) {
    JavaScriptInstance *instance = instance_of(data);
    if (instance == nullptr) { *count = 0; return nullptr; }
    const std::vector<StringName> &methods = instance->script->methods;
    *count = static_cast<uint32_t>(methods.size());
    if (methods.empty()) return nullptr;
    GDExtensionMethodInfo *infos = memnew_arr(GDExtensionMethodInfo, methods.size());
    for (size_t index = 0; index < methods.size(); ++index) infos[index] = make_gdextension_method(methods[index]);
    return infos;
}

void instance_free_method_list(GDExtensionScriptInstanceDataPtr, const GDExtensionMethodInfo *list, uint32_t count) {
    if (list == nullptr) return;
    for (uint32_t index = 0; index < count; ++index) {
        GDExtensionMethodInfo info = list[index];
        destroy_gdextension_method(info);
    }
    memdelete_arr(const_cast<GDExtensionMethodInfo *>(list));
}

GDExtensionVariantType instance_get_property_type(GDExtensionScriptInstanceDataPtr data, GDExtensionConstStringNamePtr name_pointer, GDExtensionBool *valid) {
    JavaScriptInstance *instance = instance_of(data);
    if (instance != nullptr) {
        const StringName &name = *static_cast<const StringName *>(name_pointer);
        for (const JavaScriptProperty &property : instance->script->properties) {
            if (property.name == name) {
                *valid = true;
                return static_cast<GDExtensionVariantType>(property.type);
            }
        }
    }
    *valid = false;
    return GDEXTENSION_VARIANT_TYPE_NIL;
}

GDExtensionBool instance_validate_property(GDExtensionScriptInstanceDataPtr, GDExtensionPropertyInfo *) { return false; }

GDExtensionBool instance_has_method(GDExtensionScriptInstanceDataPtr data, GDExtensionConstStringNamePtr name_pointer) {
    JavaScriptInstance *instance = instance_of(data);
    if (instance == nullptr) return false;
    const StringName &name = *static_cast<const StringName *>(name_pointer);
    return std::find(instance->script->methods.begin(), instance->script->methods.end(), name) != instance->script->methods.end();
}

GDExtensionInt instance_method_argument_count(GDExtensionScriptInstanceDataPtr data, GDExtensionConstStringNamePtr name_pointer, GDExtensionBool *valid) {
    JavaScriptInstance *instance = instance_of(data);
    const StringName &name = *static_cast<const StringName *>(name_pointer);
    if (instance != nullptr && std::find(instance->script->methods.begin(), instance->script->methods.end(), name) != instance->script->methods.end()) {
        *valid = true;
        return 0;
    }
    *valid = false;
    return 0;
}

void instance_call(GDExtensionScriptInstanceDataPtr data, GDExtensionConstStringNamePtr name_pointer, const GDExtensionConstVariantPtr *arguments, GDExtensionInt count, GDExtensionVariantPtr result, GDExtensionCallError *error) {
    if (result != nullptr) *static_cast<Variant *>(result) = Variant();
    JavaScriptInstance *instance = instance_of(data);
    error->error = GDEXTENSION_CALL_ERROR_INVALID_METHOD;
    error->argument = 0;
    error->expected = 0;
    if (instance == nullptr || instance->object.IsEmpty()) return;
    const StringName &name = *static_cast<const StringName *>(name_pointer);
    if (std::find(instance->script->methods.begin(), instance->script->methods.end(), name) == instance->script->methods.end()) return;
    V8Engine *engine = V8Engine::get();
    if (engine == nullptr) return;
    v8::Isolate *isolate = engine->isolate();
    v8::HandleScope scope(isolate);
    v8::Context::Scope context_scope(engine->context());
    v8::Local<v8::Object> object = instance->object.Get(isolate);
    v8::Local<v8::Context> context = engine->context();
    v8::Local<v8::Value> function_value;
    if (!object->Get(context, v8str(isolate, String(name))).ToLocal(&function_value) || !function_value->IsFunction()) return;
    std::vector<v8::Local<v8::Value>> argv;
    argv.reserve(count);
    for (GDExtensionInt index = 0; index < count; ++index) {
        argv.push_back(engine->to_js(*static_cast<const Variant *>(arguments[index])));
    }
    v8::TryCatch try_catch(isolate);
    v8::Local<v8::Value> return_value;
    if (!function_value.As<v8::Function>()->Call(context, object, static_cast<int>(argv.size()), argv.data()).ToLocal(&return_value)) {
        String exception = try_catch.HasCaught() ? engine->exception_to_string(try_catch) : String("JavaScript call failed");
        UtilityFunctions::push_error("Libram: ", instance->script->get_path(), ": ", name, "\n", exception);
        return;
    }
    error->error = GDEXTENSION_CALL_OK;
    *static_cast<Variant *>(result) = engine->to_variant(return_value);
}

void instance_notification(GDExtensionScriptInstanceDataPtr data, int32_t what, GDExtensionBool) {
    JavaScriptInstance *instance = instance_of(data);
    if (instance == nullptr) return;
    if (std::find(instance->script->methods.begin(), instance->script->methods.end(), StringName("_notification")) == instance->script->methods.end()) return;
    Variant what_value(what);
    const GDExtensionConstVariantPtr arguments[1] = {what_value._native_ptr()};
    Variant result;
    GDExtensionCallError error;
    StringName notification_name("_notification");
    instance_call(data, &notification_name, arguments, 1, result._native_ptr(), &error);
}

void instance_to_string(GDExtensionScriptInstanceDataPtr, GDExtensionBool *valid, GDExtensionStringPtr) { *valid = false; }
void instance_refcount_incremented(GDExtensionScriptInstanceDataPtr) {}
GDExtensionBool instance_refcount_decremented(GDExtensionScriptInstanceDataPtr) { return true; }

GDExtensionObjectPtr instance_get_script(GDExtensionScriptInstanceDataPtr data) {
    JavaScriptInstance *instance = instance_of(data);
    return instance == nullptr || instance->script == nullptr ? nullptr : instance->script->_owner;
}

GDExtensionBool instance_is_placeholder(GDExtensionScriptInstanceDataPtr) { return false; }
GDExtensionScriptLanguagePtr instance_get_language(GDExtensionScriptInstanceDataPtr data) {
    JavaScriptInstance *instance = instance_of(data);
    if (instance == nullptr || instance->script.is_null()) return nullptr;
    JavaScriptLanguage *language = Object::cast_to<JavaScriptLanguage>(instance->script->_get_language());
    return language == nullptr ? nullptr : language->_owner;
}

void instance_free(GDExtensionScriptInstanceDataPtr data) {
    JavaScriptInstance *instance = instance_of(data);
    if (instance == nullptr) return;
    if (instance->script.is_valid()) instance->script->remove_instance(instance);
    instance->object.Reset();
    delete instance;
}

const GDExtensionScriptInstanceInfo3 instance_info = {
    instance_set,
    instance_get,
    instance_get_property_list,
    instance_free_property_list,
    nullptr,
    instance_property_can_revert,
    instance_property_get_revert,
    instance_get_owner,
    instance_get_property_state,
    instance_get_method_list,
    instance_free_method_list,
    instance_get_property_type,
    instance_validate_property,
    instance_has_method,
    instance_method_argument_count,
    instance_call,
    instance_notification,
    instance_to_string,
    instance_refcount_incremented,
    instance_refcount_decremented,
    instance_get_script,
    instance_is_placeholder,
    instance_set,
    instance_get,
    instance_get_language,
    instance_free,
};

} // namespace

JavaScriptLanguage *JavaScriptLanguage::singleton_ = nullptr;

JavaScriptLanguage *JavaScriptLanguage::get_singleton() { return singleton_; }

void JavaScriptLanguage::_bind_methods() {}

String JavaScriptLanguage::_get_name() const { return "JavaScript"; }
void JavaScriptLanguage::_init() {}
String JavaScriptLanguage::_get_type() const { return "JavaScript"; }
String JavaScriptLanguage::_get_extension() const { return "ts"; }
void JavaScriptLanguage::_finish() {}
PackedStringArray JavaScriptLanguage::_get_reserved_words() const {
    return PackedStringArray{"break", "case", "catch", "class", "const", "continue", "debugger", "default", "delete", "do", "else", "enum", "export", "extends", "false", "finally", "for", "function", "if", "import", "in", "instanceof", "let", "new", "null", "return", "static", "super", "switch", "this", "throw", "true", "try", "typeof", "var", "void", "while", "with", "yield"};
}
bool JavaScriptLanguage::_is_control_flow_keyword(const String &p_keyword) const {
    static const char *words[] = {"break", "case", "catch", "continue", "default", "do", "else", "finally", "for", "if", "return", "switch", "throw", "try", "while", "yield"};
    for (const char *word : words) if (p_keyword == word) return true;
    return false;
}
PackedStringArray JavaScriptLanguage::_get_comment_delimiters() const { return PackedStringArray{"//", "/* */"}; }
PackedStringArray JavaScriptLanguage::_get_doc_comment_delimiters() const { return PackedStringArray{"/** */"}; }
PackedStringArray JavaScriptLanguage::_get_string_delimiters() const { return PackedStringArray{"\" \"", "' '"}; }

Ref<Script> JavaScriptLanguage::_make_template(const String &p_template, const String &p_class_name, const String &p_base_class_name) const {
    Ref<JavaScriptScript> script;
    script.instantiate();
    String base = p_base_class_name.is_empty() ? String("Node") : p_base_class_name;
    String class_name = p_class_name.is_empty() ? String("NewScript") : p_class_name;
    if (!class_name.is_valid_identifier()) {
        String sanitized;
        for (int64_t index = 0; index < class_name.length(); ++index) {
            const char32_t character = class_name[index];
            const bool valid = (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
                               (character >= '0' && character <= '9') || character == '_';
            sanitized += valid ? String::chr(character) : String("_");
        }
        if (sanitized.is_empty()) sanitized = "NewScript";
        if (sanitized[0] >= '0' && sanitized[0] <= '9') sanitized = "_" + sanitized;
        class_name = sanitized;
    }
    String source;
    if (!p_template.is_empty()) {
        source = p_template;
    } else {
        if (ClassDB::class_exists(StringName(base))) {
            source += "import { " + base + " } from \"godot\";\n\n";
        }
        source += "export default class " + class_name + " extends " + base + " {\n\n";
        source += "  // Add @tool above the class to run this script in the editor.\n";
        source += "  // Optional exported properties:\n";
        source += "  // @bind({ type: \"float\", default: 0 })\n";
        source += "  // speed: number = 0;\n\n";
        source += "  // Optional signals:\n";
        source += "  // static signals = { hit: {} };\n\n";
        source += "  _ready(): void {\n  }\n}\n";
    }
    script->set_source_code(source);
    return script;
}

TypedArray<Dictionary> JavaScriptLanguage::_get_built_in_templates(const StringName &p_object) const {
    TypedArray<Dictionary> templates;
    Dictionary base_template;
    base_template["inherit"] = String(p_object);
    base_template["id"] = 0;
    base_template["name"] = "default";
    base_template["description"] = "JavaScript/TypeScript node script";
    base_template["origin"] = 0;
    base_template["content"] = "";
    templates.push_back(base_template);

    Dictionary empty_template;
    empty_template["inherit"] = String(p_object);
    empty_template["id"] = 1;
    empty_template["name"] = "empty";
    empty_template["description"] = "Empty template";
    empty_template["origin"] = 0;
    empty_template["content"] = "";
    templates.push_back(empty_template);
    return templates;
}
bool JavaScriptLanguage::_is_using_templates() { return true; }

Dictionary JavaScriptLanguage::_validate(const String &p_script, const String &p_path, bool, bool, bool, bool) const {
    String source = p_script;
    if (is_typescript_path(p_path)) {
        String javascript;
        String source_map;
        String error;
        if (!transpile_typescript(p_path, source, &javascript, &source_map, &error)) {
            Dictionary result;
            result["valid"] = false;
            Array errors;
            Dictionary item;
            item["message"] = error.is_empty() ? String("TypeScript transform failed") : error;
            item["line"] = 1;
            item["column"] = 0;
            errors.push_back(item);
            result["errors"] = errors;
            return result;
        }
        source = javascript;
    }

    Ref<JavaScriptScript> script;
    script.instantiate();
    script->set_source_code(source);
    script->compile();
    Dictionary result;
    result["valid"] = script->compiled;
    Array errors;
    if (!script->compiled) {
        Dictionary error;
        error["message"] = script->compile_error;
        error["line"] = 1;
        error["column"] = 0;
        errors.push_back(error);
    }
    result["errors"] = errors;
    return result;
}

String JavaScriptLanguage::_validate_path(const String &) const { return String(); }
Object *JavaScriptLanguage::_create_script() const {
    Ref<JavaScriptScript> script = memnew(JavaScriptScript());
    script->reference();
    return script.ptr();
}
bool JavaScriptLanguage::_has_named_classes() const { return false; }
PackedStringArray JavaScriptLanguage::_get_recognized_extensions() const { return PackedStringArray{"js", "ts", "tsx"}; }

SvelteLanguage *SvelteLanguage::singleton_ = nullptr;
SvelteLanguage *SvelteLanguage::get_singleton() { return singleton_; }

void SvelteLanguage::_bind_methods() {}

static String svelte_default_template() { return String("<script>\n  let count = $state(0);\n</script>\n\n<vboxcontainer>\n  <label>Hello from Svelte!</label>\n  <button onclick={() => count += 1}>Click me ({count})</button>\n</vboxcontainer>\n"); }

String SvelteLanguage::_get_name() const { return "Svelte"; }
String SvelteLanguage::_get_type() const { return "Svelte"; }
String SvelteLanguage::_get_extension() const { return "svelte"; }
PackedStringArray SvelteLanguage::_get_recognized_extensions() const { return PackedStringArray{"svelte"}; }

Ref<Script> SvelteLanguage::_make_template(const String &p_template, const String &, const String &) const {
    Ref<SvelteScript> script;
    script.instantiate();
    script->set_source_code(p_template.is_empty() ? svelte_default_template() : p_template);
    return script;
}

TypedArray<Dictionary> SvelteLanguage::_get_built_in_templates(const StringName &p_object) const {
    TypedArray<Dictionary> templates;
    Dictionary tmpl;
    tmpl["inherit"] = String(p_object);
    tmpl["id"] = 0;
    tmpl["name"] = "default";
    tmpl["description"] = "Svelte component";
    tmpl["origin"] = 0;
    tmpl["content"] = svelte_default_template();
    templates.push_back(tmpl);

    Dictionary empty_template;
    empty_template["inherit"] = String(p_object);
    empty_template["id"] = 1;
    empty_template["name"] = "empty";
    empty_template["description"] = "Empty Svelte component";
    empty_template["origin"] = 0;
    empty_template["content"] = "";
    templates.push_back(empty_template);
    return templates;
}

Dictionary SvelteLanguage::_validate(const String &p_script, const String &p_path, bool, bool, bool, bool) const {
    Dictionary result;
    V8Engine *engine = V8Engine::get();
    String code;
    String error;
    const bool valid = engine != nullptr && engine->compile_svelte(p_script, p_path, &code, &error);
    result["valid"] = valid;
    Array errors;
    if (!valid) {
        Dictionary item;
        item["message"] = error.is_empty() ? String("Svelte compile failed") : error;
        item["line"] = 1;
        item["column"] = 0;
        errors.push_back(item);
    }
    result["errors"] = errors;
    return result;
}

Object *SvelteLanguage::_create_script() const {
    Ref<SvelteScript> script = memnew(SvelteScript());
    script->reference();
    return script.ptr();
}

void SvelteScript::_bind_methods() {}

ScriptLanguage *SvelteScript::_get_language() const { return SvelteLanguage::get_singleton(); }
bool JavaScriptLanguage::_supports_builtin_mode() const { return false; }
bool JavaScriptLanguage::_supports_documentation() const { return false; }
bool JavaScriptLanguage::_can_inherit_from_file() const { return true; }
int32_t JavaScriptLanguage::_find_function(const String &, const String &) const { return -1; }
String JavaScriptLanguage::_make_function(const String &, const String &, const PackedStringArray &) const { return String(); }
bool JavaScriptLanguage::_can_make_function() const { return false; }
Error JavaScriptLanguage::_open_in_external_editor(const Ref<Script> &, int32_t, int32_t) { return ERR_UNAVAILABLE; }
bool JavaScriptLanguage::_overrides_external_editor() { return false; }
ScriptLanguage::ScriptNameCasing JavaScriptLanguage::_preferred_file_name_casing() const { return ScriptLanguage::SCRIPT_NAME_CASING_SNAKE_CASE; }
Dictionary JavaScriptLanguage::_complete_code(const String &, const String &, Object *) const { return Dictionary(); }
Dictionary JavaScriptLanguage::_lookup_code(const String &, const String &, const String &, Object *) const { return Dictionary(); }
String JavaScriptLanguage::_auto_indent_code(const String &p_code, int32_t, int32_t) const { return p_code; }
void JavaScriptLanguage::_add_global_constant(const StringName &, const Variant &) {}
void JavaScriptLanguage::_add_named_global_constant(const StringName &, const Variant &) {}
void JavaScriptLanguage::_remove_named_global_constant(const StringName &) {}
void JavaScriptLanguage::_thread_enter() {}
void JavaScriptLanguage::_thread_exit() {}
String JavaScriptLanguage::_debug_get_error() const {
    return V8Engine::is_initialized() ? V8Engine::get()->last_error() : String();
}
int32_t JavaScriptLanguage::_debug_get_stack_level_count() const { return static_cast<int32_t>(debug_stack_frames_.size()); }
int32_t JavaScriptLanguage::_debug_get_stack_level_line(int32_t p_level) const {
    return p_level >= 0 && p_level < static_cast<int32_t>(debug_stack_frames_.size()) ? debug_stack_frames_[p_level].line : 0;
}
String JavaScriptLanguage::_debug_get_stack_level_function(int32_t p_level) const {
    return p_level >= 0 && p_level < static_cast<int32_t>(debug_stack_frames_.size()) ? debug_stack_frames_[p_level].function : String();
}
String JavaScriptLanguage::_debug_get_stack_level_source(int32_t p_level) const {
    return p_level >= 0 && p_level < static_cast<int32_t>(debug_stack_frames_.size()) ? debug_stack_frames_[p_level].file : String();
}
Dictionary JavaScriptLanguage::_debug_get_stack_level_locals(int32_t, int32_t, int32_t) { return Dictionary(); }
Dictionary JavaScriptLanguage::_debug_get_stack_level_members(int32_t, int32_t, int32_t) { return Dictionary(); }
void *JavaScriptLanguage::_debug_get_stack_level_instance(int32_t) { return nullptr; }
Dictionary JavaScriptLanguage::_debug_get_globals(int32_t, int32_t) { return Dictionary(); }
String JavaScriptLanguage::_debug_parse_stack_level_expression(int32_t, const String &, int32_t, int32_t) { return String(); }
TypedArray<Dictionary> JavaScriptLanguage::_debug_get_current_stack_info() {
    TypedArray<Dictionary> result;
    V8Engine *engine = V8Engine::is_initialized() ? V8Engine::get() : nullptr;
    if (engine == nullptr) return result;
    v8::HandleScope scope(engine->isolate());
    V8Debugger::get()->ensure_started(engine->isolate(), engine->context());
    debug_stack_frames_ = engine->take_current_stack_info();
    for (const V8Engine::ScriptFrameInfo &frame : debug_stack_frames_) {
        if (frame.file.is_empty() || frame.file == "res://") continue;
        Dictionary item;
        item["file"] = frame.file;
        item["func"] = frame.function;
        item["line"] = frame.line;
        result.push_back(item);
    }
    return result;
}
void JavaScriptLanguage::_reload_all_scripts() {
    std::vector<Ref<JavaScriptScript>> scripts;
    scripts.reserve(live_scripts.size());
    for (JavaScriptScript *script : live_scripts) {
        if (script != nullptr && !script->get_path().is_empty()) scripts.push_back(Ref<JavaScriptScript>(script));
    }
    for (const Ref<JavaScriptScript> &script : scripts) script->reload_from_file(true);
}

void JavaScriptLanguage::_reload_scripts(const Array &p_scripts, bool p_soft_reload) {
    for (int64_t index = 0; index < p_scripts.size(); ++index) {
        Ref<Script> script = p_scripts[index];
        JavaScriptScript *javascript_script = Object::cast_to<JavaScriptScript>(script.ptr());
        if (javascript_script != nullptr) javascript_script->reload_from_file(true);
    }
}

void JavaScriptLanguage::_reload_tool_script(const Ref<Script> &p_script, bool p_soft_reload) {
    JavaScriptScript *script = Object::cast_to<JavaScriptScript>(p_script.ptr());
    if (script != nullptr) script->reload_from_file(true);
}
TypedArray<Dictionary> JavaScriptLanguage::_get_public_functions() const { return TypedArray<Dictionary>(); }
Dictionary JavaScriptLanguage::_get_public_constants() const { return Dictionary(); }
TypedArray<Dictionary> JavaScriptLanguage::_get_public_annotations() const { return TypedArray<Dictionary>(); }
namespace {

// Workaround for upstream Godot 4.8 ABI mismatch (godotengine/godot#121078):
// Godot's internal ScriptLanguage::ProfilingInfo is 40 bytes (adds uint64_t internal_time),
// and ScriptLanguageExtension passes that raw pointer directly to GDExtension without
// converting to the 32-byte ScriptLanguageExtensionProfilingInfo declared in extension_api.json.
// See docs/profiling-abi-workaround.md before modifying or upgrading godot-cpp.
struct EngineProfilingInfo40 {
    godot::StringName signature;
    uint64_t call_count;
    uint64_t total_time;
    uint64_t self_time;
    uint64_t internal_time;
};

static_assert(sizeof(EngineProfilingInfo40) == 40, "Expected 40-byte Godot ScriptLanguage::ProfilingInfo layout");
static_assert(
    sizeof(godot::ScriptLanguageExtensionProfilingInfo) == 32 ||
        sizeof(godot::ScriptLanguageExtensionProfilingInfo) == 40,
    "Unexpected ScriptLanguageExtensionProfilingInfo size; see docs/profiling-abi-workaround.md");

template <typename InfoT = godot::ScriptLanguageExtensionProfilingInfo>
void write_profiling_entry(
    InfoT *p_info_array,
    int32_t index,
    const godot::String &signature,
    uint64_t call_count,
    uint64_t total_time,
    uint64_t self_time,
    uint64_t internal_time) {
    if constexpr (sizeof(InfoT) == 32) {
        EngineProfilingInfo40 &entry = reinterpret_cast<EngineProfilingInfo40 *>(p_info_array)[index];
        entry.signature = godot::StringName(signature);
        entry.call_count = call_count;
        entry.total_time = total_time;
        entry.self_time = self_time;
        entry.internal_time = internal_time;
    } else {
        InfoT &entry = p_info_array[index];
        entry.signature = godot::StringName(signature);
        entry.call_count = call_count;
        entry.total_time = total_time;
        entry.self_time = self_time;
        if constexpr (requires(InfoT &e) { e.internal_time; }) {
            entry.internal_time = internal_time;
        }
    }
}

} // namespace

void JavaScriptLanguage::_profiling_start() {
    if (this != JavaScriptLanguage::get_singleton() || !V8Engine::is_initialized()) return;
    v8::Isolate *isolate = V8Engine::get()->isolate();
    v8::HandleScope scope(isolate);
    if (cpu_profiler_ == nullptr) cpu_profiler_ = v8::CpuProfiler::New(isolate);
    if (cpu_profiler_ == nullptr) return;
    if (cpu_profile_ != nullptr) {
        cpu_profile_->Delete();
        cpu_profile_ = nullptr;
    }
    v8::Local<v8::String> title = v8::String::NewFromUtf8(isolate, "libram", v8::NewStringType::kNormal).ToLocalChecked();
    cpu_profiler_->StartProfiling(title, v8::CpuProfilingOptions());
    profiling_ = true;
}

void JavaScriptLanguage::_profiling_stop() {
    if (this != JavaScriptLanguage::get_singleton() || !profiling_ || cpu_profiler_ == nullptr) return;
    v8::Isolate *isolate = V8Engine::get()->isolate();
    v8::HandleScope scope(isolate);
    v8::Local<v8::String> title = v8::String::NewFromUtf8(isolate, "libram", v8::NewStringType::kNormal).ToLocalChecked();
    cpu_profile_ = cpu_profiler_->StopProfiling(title);
    profiling_ = false;
}

void JavaScriptLanguage::_profiling_set_save_native_calls(bool p_enable) { profile_native_calls_ = p_enable; }

int32_t JavaScriptLanguage::_profiling_get_accumulated_data(ScriptLanguageExtensionProfilingInfo *p_info_array, int32_t p_info_max) {
    if (this != JavaScriptLanguage::get_singleton() || p_info_array == nullptr || p_info_max <= 0 || !V8Engine::is_initialized()) return 0;
    v8::Isolate *isolate = V8Engine::get()->isolate();
    v8::HandleScope scope(isolate);
    if (cpu_profile_ == nullptr && profiling_ && cpu_profiler_ != nullptr) {
        // Godot's local profiler requests accumulated data before calling
        // profiling_stop(); materialize the in-progress profile here.
        v8::Local<v8::String> title = v8::String::NewFromUtf8(isolate, "libram", v8::NewStringType::kNormal).ToLocalChecked();
        cpu_profile_ = cpu_profiler_->StopProfiling(title);
        profiling_ = false;
    }
    if (cpu_profile_ == nullptr) return 0;
    const int32_t sample_count = cpu_profile_->GetSamplesCount();
    const uint64_t duration = cpu_profile_->GetEndTime() > cpu_profile_->GetStartTime() ? static_cast<uint64_t>(cpu_profile_->GetEndTime() - cpu_profile_->GetStartTime()) : 0;
    const uint64_t per_sample = sample_count > 0 ? duration / static_cast<uint64_t>(sample_count) : 0;
    int32_t count = 0;

    std::function<void(const v8::CpuProfileNode *)> visit = [&](const v8::CpuProfileNode *node) {
        if (node == nullptr || count >= p_info_max) return;
        String function_name = node->GetFunctionNameStr() != nullptr ? String(node->GetFunctionNameStr()) : String("(anonymous)");
        if (function_name.is_empty()) function_name = "(anonymous)";
        const String source = node->GetScriptResourceNameStr() != nullptr ? String(node->GetScriptResourceNameStr()) : String();
        if (source.is_empty()) {
            for (int index = 0; index < node->GetChildrenCount() && count < p_info_max; ++index) visit(node->GetChild(index));
            return;
        }
        const String signature = source + String("::") + String::num_int64(node->GetLineNumber()) + String("::") + function_name;
        const uint64_t hit_count = static_cast<uint64_t>(node->GetHitCount());
        const uint64_t self_time = hit_count * per_sample;
        write_profiling_entry(p_info_array, count++, signature, hit_count, self_time, self_time, self_time);
        for (int index = 0; index < node->GetChildrenCount() && count < p_info_max; ++index) visit(node->GetChild(index));
    };
    visit(cpu_profile_->GetTopDownRoot());
    return count;
}

// Per-frame (delta) samples are not tracked yet; the accumulated view is populated above.
// Any future implementation must also populate entries via write_profiling_entry(...) — see docs/profiling-abi-workaround.md.
int32_t JavaScriptLanguage::_profiling_get_frame_data(ScriptLanguageExtensionProfilingInfo *, int32_t) { return 0; }

void JavaScriptLanguage::sync_debugger_breakpoints() {
    std::vector<std::pair<String, int>> breakpoints;
    for (JavaScriptScript *script : live_scripts) {
        if (script == nullptr || script->get_path().is_empty()) continue;
        const String path = script->get_path();
        const PackedStringArray lines = script->get_source_code().split("\n");
        for (int line = 1; line <= lines.size(); ++line) {
            if (EngineDebugger::get_singleton()->is_breakpoint(line, StringName(path))) breakpoints.emplace_back(path, line);
        }
    }
    V8Debugger::get()->set_godot_breakpoints(breakpoints);
}

void JavaScriptLanguage::_frame() {
    if (!V8Engine::is_initialized()) return;
    V8Engine *engine = V8Engine::get();
    engine->frame();
    // Debug stack frames are only valid for the immediate error/debug event.
    debug_stack_frames_.clear();

    if (EngineDebugger::get_singleton() != nullptr && EngineDebugger::get_singleton()->is_active()) {
        v8::HandleScope debug_scope(engine->isolate());
        V8Debugger::get()->ensure_started(engine->isolate(), engine->context());
        const uint64_t breakpoint_now = Time::get_singleton()->get_ticks_msec();
        if (breakpoint_now - last_breakpoint_check_ >= 250) {
            last_breakpoint_check_ = breakpoint_now;
            sync_debugger_breakpoints();
        }
    }

    // Hot reload is a development feature: enabled in editor and debug builds
    // and off in release exports. Custom loaders can use JavaScript.compile_svelte(..., true).
    if (!V8Engine::is_hot_reload_enabled()) return;
    const uint64_t now = Time::get_singleton()->get_ticks_msec();
    if (now - last_hot_reload_check_ < 250) return;
    last_hot_reload_check_ = now;

    std::vector<String> changed = engine->poll_changed_modules();
    if (changed.empty()) return;
    std::unordered_set<std::string> affected;
    for (const String &path : changed) {
        for (const String &invalidated : engine->invalidate_module(path)) affected.insert(invalidated.utf8().get_data());
    }

    std::vector<Ref<JavaScriptScript>> scripts_to_reload;
    for (JavaScriptScript *script : live_scripts) {
        if (script == nullptr || script->get_path().is_empty()) continue;
        if (affected.find(script->get_path().utf8().get_data()) == affected.end()) continue;
        scripts_to_reload.push_back(Ref<JavaScriptScript>(script));
    }
    for (const Ref<JavaScriptScript> &script : scripts_to_reload) {
        const Error error = script->reload_from_file(true);
        if (error != OK && error != ERR_ALREADY_IN_USE) {
            UtilityFunctions::push_error("Libram: hot reload failed for ", script->get_path(), " (error ", static_cast<int>(error), ")");
        }
    }

    bool hmr_handled = false;
    for (const String &path : changed) {
        if (path.ends_with(".svelte") && engine->hmr_reload_module(path)) hmr_handled = true;
    }
    if (!hmr_handled) {
        std::vector<String> affected_paths;
        affected_paths.reserve(affected.size());
        for (const std::string &path : affected) affected_paths.push_back(String(path.c_str()));
        SvelteControl::reload_changed(affected_paths);
    }
}
bool JavaScriptLanguage::_handles_global_class_type(const String &) const { return false; }
Dictionary JavaScriptLanguage::_get_global_class_name(const String &) const { return Dictionary(); }

void JavaScriptScript::_bind_methods() {}

JavaScriptScript::JavaScriptScript() {
    live_scripts.push_back(this);
}

JavaScriptScript::~JavaScriptScript() {
    live_scripts.erase(std::remove(live_scripts.begin(), live_scripts.end(), this), live_scripts.end());
    if (V8Engine::is_initialized()) {
        module_namespace.Reset();
        default_export.Reset();
        constructor.Reset();
    }
}

void JavaScriptScript::clear_all_v8_handles() {
    for (JavaScriptScript *script : live_scripts) {
        script->module_namespace.Reset();
        script->default_export.Reset();
        script->constructor.Reset();
    }
}

bool JavaScriptScript::compile() {
    compile_attempted_ = true;
    CompiledState state;
    String error;
    if (!compile_state(&state, &error)) {
        compile_error = error.is_empty() ? String("Failed to compile module") : error;
        UtilityFunctions::push_error("Libram: ", get_path().is_empty() ? String("<javascript>") : get_path(), ": ", compile_error);
        return false;
    }
    apply_state(std::move(state));
    compiled = true;
    compile_error = String();
    return true;
}

bool JavaScriptScript::compile_state(CompiledState *p_state, String *p_error) {
    if (p_error != nullptr) *p_error = String();

    V8Engine *engine = V8Engine::get();
    if (engine == nullptr) {
        if (p_error != nullptr) *p_error = "V8 is not available";
        return false;
    }
    const String path = get_path().is_empty() ? String("<javascript>") : get_path();
    String error;
    engine->invalidate_module(path);
    v8::Global<v8::Object> module = engine->compile_module(source_code, path, &error);
    if (module.IsEmpty()) {
        if (p_error != nullptr) *p_error = error.is_empty() ? String("Failed to compile module") : error;
        return false;
    }

    v8::Isolate *isolate = engine->isolate();
    v8::HandleScope scope(isolate);
    v8::Context::Scope context_scope(engine->context());
    p_state->source_map = engine->get_source_map(path);
    v8::Local<v8::Context> context = engine->context();
    v8::Local<v8::Object> namespace_object = module.Get(isolate);
    v8::Local<v8::Value> default_value;
    if (!namespace_object->Get(context, v8str(isolate, "default")).ToLocal(&default_value) ||
        (!default_value->IsObject() && !default_value->IsFunction())) {
        if (p_error != nullptr) *p_error = "the script must export a class or a metadata object as its default export";
        return false;
    }

    if (default_value->IsFunction()) {
        // export default class MyNode extends Node { ... }
        v8::Local<v8::Function> class_constructor = default_value.As<v8::Function>();
        p_state->constructor.Reset(isolate, class_constructor);
        p_state->definition_is_class = true;

        v8::Local<v8::Value> prototype_value;
        if (!class_constructor->Get(context, v8str(isolate, "prototype")).ToLocal(&prototype_value) || !prototype_value->IsObject()) {
            if (p_error != nullptr) *p_error = "the exported class has no prototype";
            return false;
        }
        v8::Local<v8::Object> prototype = prototype_value.As<v8::Object>();

        String extends_name;
        v8::Local<v8::Value> current = prototype;
        while (current->IsObject()) {
            v8::Local<v8::Object> current_object = current.As<v8::Object>();
            v8::Local<v8::Value> class_tag;
            if (current_object->HasOwnProperty(context, v8str(isolate, "__godot_class__")).FromMaybe(false) &&
                current_object->Get(context, v8str(isolate, "__godot_class__")).ToLocal(&class_tag) && class_tag->IsString()) {
                extends_name = v8_to_string(isolate, class_tag);
                break;
            }
            current = current_object->GetPrototypeV2();
        }
        if (extends_name.is_empty()) {
            if (p_error != nullptr) *p_error = "the exported class must extend a Godot class, for example: class MyNode extends Node {}";
            return false;
        }
        StringName extends_string(extends_name);
        if (!ClassDB::class_exists(extends_string) || !ClassDB::is_parent_class(extends_string, StringName("Object"))) {
            if (p_error != nullptr) *p_error = "'" + extends_name + "' is not a Godot Object class";
            return false;
        }
        p_state->base_type = extends_string;

        v8::Local<v8::Value> tool_value;
        if (class_constructor->Get(context, v8str(isolate, "tool")).ToLocal(&tool_value)) {
            p_state->tool = tool_value->BooleanValue(isolate);
        }

        v8::Local<v8::Value> properties_value;
        if (class_constructor->Get(context, v8str(isolate, "properties")).ToLocal(&properties_value)) {
            parse_property_list(engine, context, properties_value, p_state->properties);
        }
        collect_class_methods(context, prototype, p_state->methods);

        v8::Local<v8::Value> signals_value;
        if (class_constructor->Get(context, v8str(isolate, "signals")).ToLocal(&signals_value)) {
            parse_signal_list(context, signals_value, p_state->signals);
        }
        p_state->default_export.Reset(isolate, class_constructor);
    } else {
        v8::Local<v8::Object> definition = default_value.As<v8::Object>();

        String extends_name;
        if (!get_string_property(context, definition, "extends", &extends_name) || extends_name.is_empty()) {
            if (p_error != nullptr) *p_error = "the default export needs an 'extends' string naming a Godot class";
            return false;
        }
        StringName extends_string(extends_name);
        if (!ClassDB::class_exists(extends_string) || !ClassDB::is_parent_class(extends_string, StringName("Object"))) {
            if (p_error != nullptr) *p_error = "'" + extends_name + "' is not a Godot Object class";
            return false;
        }
        p_state->base_type = extends_string;

        v8::Local<v8::Value> tool_value;
        if (definition->Get(context, v8str(isolate, "tool")).ToLocal(&tool_value)) {
            p_state->tool = tool_value->BooleanValue(isolate);
        }

        v8::Local<v8::Value> properties_value;
        if (definition->Get(context, v8str(isolate, "properties")).ToLocal(&properties_value)) {
            parse_property_list(engine, context, properties_value, p_state->properties);
        }
        v8::Local<v8::Array> names = definition->GetOwnPropertyNames(context).ToLocalChecked();
        for (uint32_t index = 0; index < names->Length(); ++index) {
            v8::Local<v8::Value> name_value;
            v8::Local<v8::Value> value;
            if (!names->Get(context, index).ToLocal(&name_value)) continue;
            if (!definition->Get(context, name_value).ToLocal(&value)) continue;
            if (!value->IsFunction()) continue;
            String name = v8_to_string(isolate, name_value);
            if (name == "constructor") continue;
            p_state->methods.push_back(StringName(name));
        }
        v8::Local<v8::Value> signals_value;
        if (definition->Get(context, v8str(isolate, "signals")).ToLocal(&signals_value)) {
            parse_signal_list(context, signals_value, p_state->signals);
        }
        p_state->default_export.Reset(isolate, definition);
    }

    p_state->module_namespace = std::move(module);
    return true;
}

void JavaScriptScript::apply_state(CompiledState &&p_state) {
    base_type = p_state.base_type;
    source_map = std::move(p_state.source_map);
    module_namespace = std::move(p_state.module_namespace);
    default_export = std::move(p_state.default_export);
    constructor = std::move(p_state.constructor);
    definition_is_class = p_state.definition_is_class;
    tool = p_state.tool;
    properties = std::move(p_state.properties);
    methods = std::move(p_state.methods);
    signals = std::move(p_state.signals);
}

godot::Error JavaScriptScript::reload_from_file(bool p_keep_state) {
    const String path = get_path();
    if (!path.is_empty() && FileAccess::file_exists(path)) {
        Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ);
        if (file.is_null()) {
            compile_error = "cannot open " + path;
            return ERR_FILE_CANT_READ;
        }
        const String disk_source = file->get_as_text();
        if (disk_source != source_code) source_code = disk_source;
    }

    if (!compiled) return compile() ? OK : ERR_PARSE_ERROR;
    if (!p_keep_state && !instances_.empty()) return ERR_ALREADY_IN_USE;

    CompiledState state;
    String error;
    if (!compile_state(&state, &error)) {
        compile_error = error.is_empty() ? String("Failed to compile module") : error;
        UtilityFunctions::push_error("Libram: ", path, ": ", compile_error);
        return ERR_PARSE_ERROR;
    }
    if (!instances_.empty()) {
        if (state.base_type != base_type) {
            compile_error = "cannot change the base Godot class while instances are alive";
            UtilityFunctions::push_error("Libram: ", path, ": ", compile_error);
            return ERR_INVALID_DATA;
        }
        if (state.definition_is_class != definition_is_class) {
            compile_error = "cannot switch between class and metadata definitions while instances are alive";
            UtilityFunctions::push_error("Libram: ", path, ": ", compile_error);
            return ERR_INVALID_DATA;
        }
    }

    const std::vector<StringName> previous_methods = methods;
    const bool previous_was_class = definition_is_class;
    apply_state(std::move(state));
    compiled = true;
    compile_error = String();
    rebind_instances(previous_methods, previous_was_class);
    update_placeholders();
    return OK;
}

void JavaScriptScript::bind_instance_object(v8::Local<v8::Object> p_wrapper, const std::vector<godot::StringName> &p_previous_methods, bool p_previous_was_class) const {
    if (p_wrapper.IsEmpty()) return;
    V8Engine *engine = V8Engine::get();
    if (engine == nullptr) return;
    v8::Isolate *isolate = engine->isolate();
    v8::HandleScope scope(isolate);
    v8::Context::Scope context_scope(engine->context());
    v8::Local<v8::Context> context = engine->context();

    v8::Local<v8::Array> own_names = p_wrapper->GetOwnPropertyNames(context).ToLocalChecked();
    std::unordered_set<std::string> own_properties;
    for (uint32_t index = 0; index < own_names->Length(); ++index) {
        v8::Local<v8::Value> name_value;
        if (own_names->Get(context, index).ToLocal(&name_value)) own_properties.insert(v8_to_string(isolate, name_value).utf8().get_data());
    }
    v8::Local<v8::Value> old_prototype = p_wrapper->GetPrototypeV2();
    for (const StringName &name : p_previous_methods) {
        v8::Local<v8::String> key = v8str(isolate, String(name));
        if (own_properties.find(String(name).utf8().get_data()) == own_properties.end()) continue;
        v8::Local<v8::Value> own_value;
        if (!p_wrapper->GetRealNamedProperty(context, key).ToLocal(&own_value) || !own_value->IsFunction()) continue;
        bool copied_method = !p_previous_was_class;
        if (p_previous_was_class && old_prototype->IsObject()) {
            v8::Local<v8::Value> prototype_value;
            if (old_prototype.As<v8::Object>()->Get(context, key).ToLocal(&prototype_value) && prototype_value->StrictEquals(own_value)) copied_method = true;
        }
        if (copied_method) p_wrapper->Delete(context, key).FromMaybe(false);
    }

    if (definition_is_class) {
        v8::Local<v8::Function> class_constructor = constructor.Get(isolate);
        v8::Local<v8::Value> prototype_value;
        if (!class_constructor.IsEmpty() &&
            class_constructor->Get(context, v8str(isolate, "prototype")).ToLocal(&prototype_value) && prototype_value->IsObject()) {
            v8::Local<v8::Object> prototype = prototype_value.As<v8::Object>();
            p_wrapper->SetPrototypeV2(context, prototype).FromMaybe(false);
            for (const StringName &name : methods) {
                v8::Local<v8::String> key = v8str(isolate, String(name));
                v8::Local<v8::Value> function_value;
                if (prototype->Get(context, key).ToLocal(&function_value) && function_value->IsFunction()) {
                    p_wrapper->Set(context, key, function_value).Check();
                }
            }
        }
    } else if (!default_export.IsEmpty()) {
        v8::Local<v8::Object> definition = default_export.Get(isolate);
        for (const StringName &name : methods) {
            v8::Local<v8::String> key = v8str(isolate, String(name));
            v8::Local<v8::Value> function_value;
            if (definition->Get(context, key).ToLocal(&function_value) && function_value->IsFunction()) {
                p_wrapper->Set(context, key, function_value).Check();
            }
        }
    }

    for (const JavaScriptProperty &property : properties) {
        if (own_properties.find(String(property.name).utf8().get_data()) != own_properties.end()) continue;
        p_wrapper->CreateDataProperty(context, v8str(isolate, String(property.name)), engine->to_js(property.default_value)).Check();
    }
}

void JavaScriptScript::rebind_instances(const std::vector<godot::StringName> &p_previous_methods, bool p_previous_was_class) {
    V8Engine *engine = V8Engine::get();
    if (engine == nullptr) return;
    v8::Isolate *isolate = engine->isolate();
    v8::HandleScope scope(isolate);
    for (JavaScriptInstance *instance : instances_) {
        if (instance != nullptr && !instance->object.IsEmpty()) {
            bind_instance_object(instance->object.Get(isolate), p_previous_methods, p_previous_was_class);
            if (instance->owner != nullptr) instance->owner->notify_property_list_changed();
        }
    }
}

void JavaScriptScript::add_instance(JavaScriptInstance *p_instance) const {
    if (p_instance != nullptr && std::find(instances_.begin(), instances_.end(), p_instance) == instances_.end()) instances_.push_back(p_instance);
}

void JavaScriptScript::remove_instance(JavaScriptInstance *p_instance) const {
    instances_.erase(std::remove(instances_.begin(), instances_.end(), p_instance), instances_.end());
}

void JavaScriptScript::add_placeholder(void *p_instance, Object *p_owner) const {
    if (p_instance == nullptr) return;
    for (const JavaScriptPlaceholder &placeholder : placeholders_) {
        if (placeholder.instance == p_instance) return;
    }
    JavaScriptPlaceholder placeholder;
    placeholder.instance = p_instance;
    placeholder.owner = p_owner;
    placeholders_.push_back(placeholder);
}

void JavaScriptScript::remove_placeholder(void *p_instance) const {
    for (auto it = placeholders_.begin(); it != placeholders_.end();) {
        if (it->instance == p_instance) it = placeholders_.erase(it);
        else ++it;
    }
}

void JavaScriptScript::update_placeholders() const {
    Array property_list;
    Dictionary property_values;
    for (const JavaScriptProperty &property : properties) {
        property_list.push_back(property_to_dict(property));
        property_values[property.name] = property.default_value;
    }
    for (const JavaScriptPlaceholder &placeholder : placeholders_) {
        if (placeholder.instance == nullptr) continue;
        gdextension_interface::placeholder_script_instance_update(placeholder.instance, &property_list, &property_values);
        if (placeholder.owner != nullptr) placeholder.owner->notify_property_list_changed();
    }
}

void JavaScriptScript::collect_metadata() {}

bool JavaScriptScript::_editor_can_reload_from_file() { return true; }
void JavaScriptScript::_placeholder_erased(void *p_placeholder) { remove_placeholder(p_placeholder); }
bool JavaScriptScript::_can_instantiate() const {
    if (!compiled) const_cast<JavaScriptScript *>(this)->compile();
    if (!compiled) return false;
    // In the editor, only @tool scripts get a real script instance. Normal
    // scripts fall back to a placeholder instance (currently none, so this
    // at least prevents them from executing editor callbacks).
    return tool || !Engine::get_singleton()->is_editor_hint();
}
Ref<Script> JavaScriptScript::_get_base_script() const { return Ref<Script>(); }
StringName JavaScriptScript::_get_global_name() const { return StringName(); }
bool JavaScriptScript::_inherits_script(const Ref<Script> &) const { return false; }
StringName JavaScriptScript::_get_instance_base_type() const {
    if (!compiled) const_cast<JavaScriptScript *>(this)->compile();
    return base_type;
}

void *JavaScriptScript::_instance_create(Object *p_for_object) const {
    if (!compiled) const_cast<JavaScriptScript *>(this)->compile();
    if (!compiled || p_for_object == nullptr) return nullptr;
    if (!p_for_object->is_class(base_type)) {
        UtilityFunctions::push_error("Libram: script ", get_path(), " extends ", base_type, " but was attached to ", p_for_object->get_class());
        return nullptr;
    }
    JavaScriptInstance *instance = new JavaScriptInstance();
    instance->owner = p_for_object;
    instance->script = godot::Ref<JavaScriptScript>(const_cast<JavaScriptScript *>(this));

    V8Engine *engine = V8Engine::get();
    if (engine == nullptr) {
        delete instance;
        return nullptr;
    }
    v8::Isolate *isolate = engine->isolate();
    v8::HandleScope scope(isolate);
    v8::Context::Scope context_scope(engine->context());
    v8::Local<v8::Context> context = engine->context();
    v8::Local<v8::Object> wrapper;

    if (definition_is_class) {
        v8::Local<v8::Function> class_constructor = constructor.Get(isolate);
        engine->set_construct_owner(p_for_object);
        v8::TryCatch try_catch(isolate);
        v8::Local<v8::Object> constructed;
        bool ok = class_constructor->NewInstance(context).ToLocal(&constructed);
        engine->clear_construct_owner();
        if (!ok) {
            String exception = try_catch.HasCaught() ? engine->exception_to_string(try_catch) : String("constructor failed");
            UtilityFunctions::push_error("Libram: ", get_path(), ": ", exception);
            delete instance;
            return nullptr;
        }
        wrapper = constructed;
    } else {
        wrapper = engine->wrap_object(p_for_object);
    }

    std::vector<StringName> field_signals = engine->bind_instance_signals(wrapper);
    JavaScriptScript *mutable_this = const_cast<JavaScriptScript *>(this);
    for (const StringName &field_signal : field_signals) {
        if (std::find(mutable_this->signals.begin(), mutable_this->signals.end(), field_signal) == mutable_this->signals.end()) {
            mutable_this->signals.push_back(field_signal);
        }
    }

    bind_instance_object(wrapper, {}, false);

    instance->object.Reset(isolate, wrapper);
    GDExtensionScriptInstancePtr script_instance = gdextension_interface::script_instance_create3(&instance_info, instance);
    if (script_instance == nullptr) {
        instance->object.Reset();
        delete instance;
        return nullptr;
    }
    add_instance(instance);
    gdextension_interface::object_set_script_instance(p_for_object->_owner, script_instance);
    return script_instance;
}
void *JavaScriptScript::_placeholder_instance_create(Object *p_for_object) const {
    JavaScriptLanguage *language = Object::cast_to<JavaScriptLanguage>(_get_language());
    if (language == nullptr || p_for_object == nullptr) return nullptr;
    if (!compiled) const_cast<JavaScriptScript *>(this)->compile();

    GDExtensionScriptInstancePtr placeholder = gdextension_interface::placeholder_script_instance_create(
        language->_owner, _owner, p_for_object->_owner);
    if (placeholder == nullptr) return nullptr;

    Array property_list;
    Dictionary property_values;
    for (const JavaScriptProperty &property : properties) {
        property_list.push_back(property_to_dict(property));
        property_values[property.name] = property.default_value;
    }
    gdextension_interface::placeholder_script_instance_update(placeholder, &property_list, &property_values);
    add_placeholder(placeholder, p_for_object);
    return placeholder;
}

bool JavaScriptScript::_instance_has(Object *p_object) const {
    JavaScriptLanguage *language = Object::cast_to<JavaScriptLanguage>(_get_language());
    if (language == nullptr || p_object == nullptr) return false;
    return gdextension_interface::object_get_script_instance(p_object->_owner, language->_owner) != nullptr;
}

bool JavaScriptScript::_has_source_code() const { return !source_code.is_empty(); }
String JavaScriptScript::_get_source_code() const { return source_code; }
void JavaScriptScript::_set_source_code(const String &p_code) {
    source_code = p_code;
    source_map = String();
    compiled = false;
    compile_attempted_ = false;
    module_namespace.Reset();
    default_export.Reset();
    constructor.Reset();
    definition_is_class = false;
    tool = false;
    properties.clear();
    methods.clear();
    signals.clear();
    base_type = StringName("Object");
}
Error JavaScriptScript::_reload(bool p_keep_state) { return reload_from_file(p_keep_state); }
StringName JavaScriptScript::_get_doc_class_name() const { return StringName(); }
TypedArray<Dictionary> JavaScriptScript::_get_documentation() const { return TypedArray<Dictionary>(); }
String JavaScriptScript::_get_class_icon_path() const { return String(); }

bool JavaScriptScript::_has_method(const StringName &p_method) const {
    if (!compiled) const_cast<JavaScriptScript *>(this)->compile();
    return std::find(methods.begin(), methods.end(), p_method) != methods.end();
}
bool JavaScriptScript::_has_static_method(const StringName &) const { return false; }
Variant JavaScriptScript::_get_script_method_argument_count(const StringName &p_method) const {
    return _has_method(p_method) ? Variant(0) : Variant();
}
Dictionary JavaScriptScript::_get_method_info(const StringName &p_method) const {
    return _has_method(p_method) ? method_to_dict(p_method) : Dictionary();
}
bool JavaScriptScript::_is_tool() const {
    if (!compiled) const_cast<JavaScriptScript *>(this)->compile();
    return compiled && tool;
}
bool JavaScriptScript::_is_valid() const { return compiled; }
bool JavaScriptScript::_is_abstract() const { return false; }
ScriptLanguage *JavaScriptScript::_get_language() const { return JavaScriptLanguage::get_singleton(); }
bool JavaScriptScript::_has_script_signal(const StringName &p_signal) const {
    if (!compiled) const_cast<JavaScriptScript *>(this)->compile();
    return std::find(signals.begin(), signals.end(), p_signal) != signals.end();
}
TypedArray<Dictionary> JavaScriptScript::_get_script_signal_list() const {
    if (!compiled) const_cast<JavaScriptScript *>(this)->compile();
    TypedArray<Dictionary> result;
    for (const StringName &signal : signals) {
        Dictionary entry;
        entry["name"] = signal;
        entry["args"] = Array();
        result.push_back(entry);
    }
    return result;
}
bool JavaScriptScript::_has_property_default_value(const StringName &p_property) const {
    if (!compiled) const_cast<JavaScriptScript *>(this)->compile();
    for (const JavaScriptProperty &property : properties) if (property.name == p_property) return true;
    return false;
}
Variant JavaScriptScript::_get_property_default_value(const StringName &p_property) const {
    if (!compiled) const_cast<JavaScriptScript *>(this)->compile();
    for (const JavaScriptProperty &property : properties) if (property.name == p_property) return property.default_value;
    return Variant();
}
void JavaScriptScript::_update_exports() {}
TypedArray<Dictionary> JavaScriptScript::_get_script_method_list() const {
    if (!compiled) const_cast<JavaScriptScript *>(this)->compile();
    TypedArray<Dictionary> result;
    for (const StringName &method : methods) result.push_back(method_to_dict(method));
    return result;
}
TypedArray<Dictionary> JavaScriptScript::_get_script_property_list() const {
    if (!compiled) const_cast<JavaScriptScript *>(this)->compile();
    TypedArray<Dictionary> result;
    for (const JavaScriptProperty &property : properties) result.push_back(property_to_dict(property));
    return result;
}
int32_t JavaScriptScript::_get_member_line(const StringName &) const { return -1; }
Dictionary JavaScriptScript::_get_constants() const { return Dictionary(); }
TypedArray<StringName> JavaScriptScript::_get_members() const {
    if (!compiled) const_cast<JavaScriptScript *>(this)->compile();
    TypedArray<StringName> result;
    for (const JavaScriptProperty &property : properties) result.push_back(property.name);
    return result;
}
bool JavaScriptScript::_is_placeholder_fallback_enabled() const { return false; }
Variant JavaScriptScript::_get_rpc_config() const { return Variant(); }

PackedStringArray JavaScriptResourceFormatLoader::_get_recognized_extensions() const { return PackedStringArray{"js", "ts", "tsx", "svelte"}; }
bool JavaScriptResourceFormatLoader::_handles_type(const StringName &p_type) const {
    return p_type == StringName("Script") || p_type == StringName("JavaScriptScript");
}
String JavaScriptResourceFormatLoader::_get_resource_type(const String &) const { return "Script"; }
Variant JavaScriptResourceFormatLoader::_load(const String &p_path, const String &, bool, int32_t) const {
    Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
    if (file.is_null()) return FileAccess::get_open_error();
    Ref<JavaScriptScript> script;
    if (p_path.get_extension().to_lower() == "svelte") {
        Ref<SvelteScript> svelte_script;
        svelte_script.instantiate();
        script = svelte_script;
    } else {
        script.instantiate();
    }
    script->set_source_code(file->get_as_text());
    return script;
}

Error JavaScriptResourceFormatSaver::_save(const Ref<Resource> &p_resource, const String &p_path, uint32_t) {
    Ref<JavaScriptScript> script = p_resource;
    if (script.is_null()) return ERR_INVALID_PARAMETER;
    Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
    if (file.is_null()) return ERR_CANT_OPEN;
    file->store_string(script->source_code);
    return OK;
}
bool JavaScriptResourceFormatSaver::_recognize(const Ref<Resource> &p_resource) const {
    return Object::cast_to<JavaScriptScript>(p_resource.ptr()) != nullptr;
}
PackedStringArray JavaScriptResourceFormatSaver::_get_recognized_extensions(const Ref<Resource> &p_resource) const {
    return _recognize(p_resource) ? PackedStringArray{"js", "ts", "tsx", "svelte"} : PackedStringArray();
}

namespace {
JavaScriptLanguage *registered_language = nullptr;
SvelteLanguage *registered_svelte_language = nullptr;
Ref<JavaScriptResourceFormatLoader> registered_loader;
Ref<JavaScriptResourceFormatSaver> registered_saver;
}

void register_libram_language() {
    if (registered_language != nullptr) return;
    registered_language = memnew(JavaScriptLanguage());
    JavaScriptLanguage::set_singleton(registered_language);
    Engine::get_singleton()->register_script_language(registered_language);

    registered_svelte_language = memnew(SvelteLanguage());
    SvelteLanguage::set_singleton(registered_svelte_language);
    Engine::get_singleton()->register_script_language(registered_svelte_language);

    registered_loader.instantiate();
    ResourceLoader::get_singleton()->add_resource_format_loader(registered_loader);
    registered_saver.instantiate();
    ResourceSaver::get_singleton()->add_resource_format_saver(registered_saver);
}

void unregister_libram_language() {
    if (registered_language == nullptr) return;
    ResourceLoader::get_singleton()->remove_resource_format_loader(registered_loader);
    ResourceSaver::get_singleton()->remove_resource_format_saver(registered_saver);
    registered_loader.unref();
    registered_saver.unref();
    Engine::get_singleton()->unregister_script_language(registered_language);
    JavaScriptLanguage::set_singleton(nullptr);
    memdelete(registered_language);
    registered_language = nullptr;

    Engine::get_singleton()->unregister_script_language(registered_svelte_language);
    SvelteLanguage::set_singleton(nullptr);
    memdelete(registered_svelte_language);
    registered_svelte_language = nullptr;
}

} // namespace libram
