#pragma once

#include <godot_cpp/classes/control.hpp>
#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/string_name.hpp>
#include <godot_cpp/variant/variant.hpp>

#include <v8.h>

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace libram {

class V8Engine {
public:
    // Lazily creates the V8 platform, isolate and context. Must be called on
    // Godot's main thread. Returns nullptr (and pushes an error) otherwise.
    static V8Engine *get();
    static void shutdown();
    static bool is_initialized();
    static bool is_hot_reload_enabled();
    // Worker runtime support. create_worker() creates a fresh V8Engine whose
    // isolate/context are owned by the calling worker thread; poll_workers()
    // drains messages from worker threads (main engine only).
    static V8Engine *create_worker();
    static void destroy_worker(V8Engine *engine);
    static void poll_workers();
    static void stop_all_workers();

    v8::Isolate *isolate() const { return isolate_; }
    v8::Local<v8::Context> context() const { return context_.Get(isolate_); }

    // Variant <-> JavaScript conversion. Object values become wrapped Godot
    // objects with dynamic method/property access.
    v8::Local<v8::Value> to_js(const godot::Variant &value);
    godot::Variant to_variant(v8::Local<v8::Value> value);
    v8::Local<v8::Object> wrap_object(godot::Object *object);
    godot::Object *unwrap_object(v8::Local<v8::Value> value);

    // Evaluates a classic script (expressions and statements both return their
    // completion value). Errors are printed and stored in last_error().
    godot::Variant eval(const godot::String &code, const godot::String &source_name);

    // Evaluates an ES module and returns its default export, or null if there
    // is none. Used by JavaScript.eval_file for .js files.
    godot::Variant eval_module(const godot::String &code, const godot::String &path);

    // Compiles a .svelte component source to JavaScript using the bundled
    // Svelte compiler module. Returns false on compile error.
    bool compile_svelte(const godot::String &source, const godot::String &path, godot::String *out_code, godot::String *error, bool p_hmr = false);

    // Compiles/loads a .svelte component and mounts it into a Control with
    // the LibramUI custom renderer. out_mounted holds the mount result.
    bool mount_svelte(godot::Control *target, const godot::String &path, v8::Global<v8::Value> *out_mounted, godot::String *error);
    bool unmount_svelte(v8::Global<v8::Value> *mounted);

    // Compiles and evaluates an ES module, returning its namespace object.
    // Used by the .js ScriptLanguage integration. Empty on error.
    v8::Global<v8::Object> compile_module(const godot::String &code, const godot::String &path, godot::String *error, bool precompiled = false);

    // Drops a cached module, its transitive dependents, and everything keyed
    // to their paths, so editing any module in the graph recompiles the whole
    // import chain instead of reusing stale module objects. Returns every
    // invalidated module path.
    std::vector<godot::String> invalidate_module(const godot::String &path);

    // Checks the content hashes of all cached file modules and returns the
    // paths whose source file changed since the module was compiled. Called by
    // the script language once per hot-reload tick.
    std::vector<godot::String> poll_changed_modules();

    // Re-evaluates a module with a registered import.meta.hot.accept callback
    // (Svelte components compiled with hmr). The accept callback applies the
    // new component in place, preserving state. Returns false if no callback
    // is registered for the path.
    bool hmr_reload_module(const godot::String &path);

    // Returns the source map produced for a transpiled TypeScript module.
    godot::String get_source_map(const godot::String &path) const;

    // Called once per frame by the script language to run microtasks.
    void frame();

    // Dynamic object access used by the object wrapper and script instances.
    bool object_has_property(godot::Object *object, const godot::StringName &name) const;
    bool object_has_method(godot::Object *object, const godot::StringName &name) const;
    bool set_object_property(godot::Object *object, const godot::StringName &name, v8::Local<v8::Value> value);
    v8::Local<v8::Value> get_object_property(godot::Object *object, const godot::StringName &name, bool *found);
    v8::Local<v8::Function> make_method_function(uint64_t id, const godot::StringName &method);

    // Finds signal objects created by godot.signal() on an instance, binds
    // their field names, and returns those names.
    std::vector<godot::StringName> bind_instance_signals(v8::Local<v8::Object> object);

    // Script class construction: while a .js class is being created by the
    // engine, its base constructor must return the existing owner object
    // instead of creating a new one.
    void set_construct_owner(godot::Object *owner) { construct_owner_ = owner; }
    void clear_construct_owner() { construct_owner_ = nullptr; }

    const godot::String &last_error() const { return last_error_; }
    void clear_error() { last_error_ = godot::String(); }

    // Formats a caught JS exception: message + optional stack trace (mapped
    // back through the TypeScript source map) in debug/editor builds.
    struct ScriptFrameInfo {
        godot::String file;
        godot::String function;
        int32_t line = 0;
        int32_t column = 0;
    };
    godot::String exception_to_string(v8::TryCatch &try_catch, const godot::String &where = godot::String()) const;
    godot::String current_stack_trace() const;
    std::vector<ScriptFrameInfo> take_current_stack_info();
    bool debug_stack_traces_enabled() const;

    static godot::String from_v8_string(v8::Isolate *isolate, v8::Local<v8::Value> value);

private:
    V8Engine();
    ~V8Engine();

    bool initialize();
    bool initialize_worker();
    void dispose_worker();
    void install_worker_bindings();
    void build_globals();
    void install_godot_object();
    void install_console();
    void install_value_constructors(v8::Local<v8::Object> godot_object);
    void install_global_enums(v8::Local<v8::Object> godot_object);
    void report_exception(v8::TryCatch &try_catch, const godot::String &where);
    void set_last_error(const godot::String &message);
    godot::String map_stack_trace(const godot::String &stack_trace) const;
    std::vector<ScriptFrameInfo> stack_frames_from_trace(v8::Local<v8::StackTrace> trace) const;
    std::vector<ScriptFrameInfo> stack_frames_from_text(const godot::String &stack_text) const;
    mutable std::vector<ScriptFrameInfo> error_stack_info_;

    struct ObjectBinding;
    struct MethodTarget;
    struct SignalTarget;

    static void weak_binding_callback(const v8::WeakCallbackInfo<ObjectBinding> &info);
    void forget_binding(ObjectBinding *binding);

    v8::Local<v8::ObjectTemplate> make_object_template();
    v8::Local<v8::Function> make_class_constructor(const std::string &class_name);

    // ES modules: compile a file and resolve its imports (relative paths and
    // res://user:// paths). The returned module is owned by the module cache.
    v8::MaybeLocal<v8::Module> compile_single_module(const godot::String &code, const godot::String &path, godot::String *error, bool precompiled = false);
    v8::MaybeLocal<v8::Module> compile_module_internal(const godot::String &code, const godot::String &path, godot::String *error, bool precompiled = false);
    void cache_module_entry(const std::string &key, v8::Local<v8::Module> module);
    bool find_module_path(v8::Local<v8::Module> module, std::string *out_path) const;
    void record_module_dependency(const std::string &referrer, const std::string &imported);
    void erase_module_cache_entry(const std::string &key);
    v8::Local<v8::Module> get_godot_module(v8::Local<v8::Context> context);
    static v8::MaybeLocal<v8::Value> synthetic_godot_evaluation(v8::Local<v8::Context> context, v8::Local<v8::Module> module);
    void ensure_godot_export_names();
    godot::String resolve_specifier(const godot::String &referrer_path, const godot::String &specifier) const;
    static v8::MaybeLocal<v8::Module> resolve_module_callback(v8::Local<v8::Context> context, v8::Local<v8::String> specifier,
                                                              v8::Local<v8::FixedArray> import_attributes, v8::Local<v8::Module> referrer);
    static v8::MaybeLocal<v8::Promise> host_import_module_dynamically_callback(
        v8::Local<v8::Context> context, v8::Local<v8::Data> host_defined_options,
        v8::Local<v8::Value> resource_name, v8::Local<v8::String> specifier,
        v8::Local<v8::FixedArray> import_attributes);
    static void host_initialize_import_meta_object_callback(v8::Local<v8::Context> context, v8::Local<v8::Module> module, v8::Local<v8::Object> meta);
    static void hmr_accept_callback(const v8::FunctionCallbackInfo<v8::Value> &info);

    static v8::Intercepted object_getter(v8::Local<v8::Name> property, const v8::PropertyCallbackInfo<v8::Value> &info);
    static v8::Intercepted object_setter(v8::Local<v8::Name> property, v8::Local<v8::Value> value, const v8::PropertyCallbackInfo<void> &info);
    static v8::Intercepted object_query(v8::Local<v8::Name> property, const v8::PropertyCallbackInfo<v8::Integer> &info);
    static void object_enumerator(const v8::PropertyCallbackInfo<v8::Array> &info);
    static void method_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void class_constructor_callback(const v8::FunctionCallbackInfo<v8::Value> &info);

    static v8::Intercepted global_getter(v8::Local<v8::Name> property, const v8::PropertyCallbackInfo<v8::Value> &info);
    static v8::Intercepted global_setter(v8::Local<v8::Name> property, v8::Local<v8::Value> value, const v8::PropertyCallbackInfo<void> &info);
    static void godot_create_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void godot_signal_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void signal_emit_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void signal_connect_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void signal_disconnect_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void signal_is_connected_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void godot_singleton_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void godot_load_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void godot_print_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void godot_push_error_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void godot_push_warning_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void queue_microtask_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void console_log_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void console_warn_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void console_error_callback(const v8::FunctionCallbackInfo<v8::Value> &info);
    static void value_constructor_callback(const v8::FunctionCallbackInfo<v8::Value> &info);

    static V8Engine *instance_;
    static bool shutting_down_;

    v8::Isolate *isolate_ = nullptr;
    v8::Global<v8::Context> context_;
    v8::Global<v8::Object> godot_global_;
    std::unique_ptr<v8::Platform> platform_;
    v8::ArrayBuffer::Allocator *allocator_ = nullptr;

    std::unordered_map<uint64_t, ObjectBinding *> bindings_;
    v8::Global<v8::ObjectTemplate> object_template_;
    mutable std::unordered_map<std::string, std::unordered_set<std::string>> class_properties_;
    std::unordered_map<std::string, v8::Global<v8::Function>> class_constructors_;
    std::unordered_map<std::string, v8::Global<v8::Module>> module_cache_;
    std::unordered_multimap<int, std::string> module_identity_paths_;
    std::unordered_map<std::string, std::vector<std::string>> module_dependencies_;
    std::unordered_map<std::string, std::vector<std::string>> module_dependents_;
    std::unordered_map<std::string, uint64_t> module_mtimes_;
    std::unordered_map<std::string, std::string> module_hashes_;
    std::unordered_map<std::string, std::string> source_maps_;
    std::unordered_map<std::string, v8::Global<v8::Function>> hmr_accept_callbacks_;
    v8::Global<v8::Module> godot_module_;
    std::vector<std::string> godot_export_names_;
    godot::Object *construct_owner_ = nullptr;
    std::unordered_map<std::string, v8::Global<v8::Function>> value_constructors_;
    std::vector<std::unique_ptr<MethodTarget>> method_targets_;
    std::vector<std::unique_ptr<SignalTarget>> signal_targets_;
    godot::String last_error_;
};

} // namespace libram
