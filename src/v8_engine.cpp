#include "v8_engine.h"

#include "svelte_embedded.gen.h"
#include "svelte_importer.h"
#include "godot_enums.gen.h"
#include "ts_bridge.h"
#include "v8_debugger.h"
#include "icu_bridge.h"

#include <godot_cpp/classes/class_db_singleton.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/engine_debugger.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/classes/resource_uid.hpp>
#include <godot_cpp/classes/resource.hpp>
#include <godot_cpp/classes/script.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/callable.hpp>
#include <godot_cpp/variant/callable_custom.hpp>
#include <godot_cpp/variant/color.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/packed_float32_array.hpp>
#include <godot_cpp/variant/packed_float64_array.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_int64_array.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/packed_vector2_array.hpp>
#include <godot_cpp/variant/packed_vector3_array.hpp>
#include <godot_cpp/variant/plane.hpp>
#include <godot_cpp/variant/quaternion.hpp>
#include <godot_cpp/variant/rect2.hpp>
#include <godot_cpp/variant/rect2i.hpp>
#include <godot_cpp/variant/utility_functions.hpp>
#include <godot_cpp/variant/vector2.hpp>
#include <godot_cpp/variant/vector2i.hpp>
#include <godot_cpp/variant/vector3.hpp>
#include <godot_cpp/variant/vector3i.hpp>
#include <godot_cpp/variant/vector4.hpp>
#include <godot_cpp/variant/vector4i.hpp>

#include <libplatform/libplatform.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_set>

using namespace godot;

namespace libram {

class JSCallable : public CallableCustom {
public:
    JSCallable(v8::Isolate *isolate, v8::Local<v8::Function> function) : isolate_(isolate), function_(isolate, function) {}
    ~JSCallable() override { function_.Reset(); }

    uint32_t hash() const override { return static_cast<uint32_t>(function_.Get(isolate_)->GetIdentityHash()); }
    String get_as_text() const override { return String("<JavaScriptFunction>"); }

    static bool compare_equal(const CallableCustom *a, const CallableCustom *b) {
        const JSCallable *ja = static_cast<const JSCallable *>(a);
        const JSCallable *jb = static_cast<const JSCallable *>(b);
        if (ja->isolate_ != jb->isolate_) return false;
        return ja->function_.Get(ja->isolate_)->StrictEquals(jb->function_.Get(jb->isolate_));
    }
    static bool compare_less(const CallableCustom *a, const CallableCustom *b) { return reinterpret_cast<uintptr_t>(a) < reinterpret_cast<uintptr_t>(b); }
    CompareEqualFunc get_compare_equal_func() const override { return &JSCallable::compare_equal; }
    CompareLessFunc get_compare_less_func() const override { return &JSCallable::compare_less; }

    bool is_valid() const override { return true; }
    ObjectID get_object() const override { return ObjectID(); }

    void call(const Variant **p_arguments, int p_argcount, Variant &r_return_value, GDExtensionCallError &r_call_error) const override {
        r_call_error.error = GDEXTENSION_CALL_ERROR_INVALID_METHOD;
        r_call_error.argument = 0;
        r_call_error.expected = 0;
        V8Engine *engine = isolate_ == nullptr ? nullptr : static_cast<V8Engine *>(isolate_->GetData(0));
        if (engine == nullptr) return;
        v8::Isolate *isolate = isolate_;
        v8::HandleScope scope(isolate);
        v8::Context::Scope context_scope(engine->context());
        std::vector<v8::Local<v8::Value>> argv;
        argv.reserve(p_argcount);
        for (int index = 0; index < p_argcount; ++index) argv.push_back(engine->to_js(*p_arguments[index]));
        v8::TryCatch try_catch(isolate);
        v8::Local<v8::Value> result;
        if (!function_.Get(isolate)->Call(engine->context(), v8::Undefined(isolate), p_argcount, argv.data()).ToLocal(&result)) {
            UtilityFunctions::push_error("Libram: JavaScript callback failed: ", engine->exception_to_string(try_catch));
            return;
        }
        r_return_value = engine->to_variant(result);
        r_call_error.error = GDEXTENSION_CALL_OK;
    }

private:
    v8::Isolate *isolate_;
    v8::Global<v8::Function> function_;
};

namespace {

std::thread::id g_engine_thread;
V8Engine *g_engine_instance = nullptr;

v8::Local<v8::String> v8str(v8::Isolate *isolate, const String &text) {
    CharString utf8 = text.utf8();
    return v8::String::NewFromUtf8(isolate, utf8.get_data(), v8::NewStringType::kNormal, utf8.length()).ToLocalChecked();
}

v8::Local<v8::String> v8str(v8::Isolate *isolate, const std::string &text) {
    return v8::String::NewFromUtf8(isolate, text.data(), v8::NewStringType::kNormal, static_cast<int>(text.size())).ToLocalChecked();
}

v8::Local<v8::String> v8str(v8::Isolate *isolate, const char *text) {
    return v8::String::NewFromUtf8(isolate, text, v8::NewStringType::kNormal, static_cast<int>(std::strlen(text))).ToLocalChecked();
}

String godot_string(v8::Isolate *isolate, v8::Local<v8::Value> value) {
    if (value.IsEmpty() || value->IsNull() || value->IsUndefined()) return String();
    v8::String::Utf8Value utf8(isolate, value);
    if (*utf8 == nullptr) return String();
    return String::utf8(*utf8, utf8.length());
}

std::string std_string(v8::Isolate *isolate, v8::Local<v8::Value> value) {
    v8::String::Utf8Value utf8(isolate, value);
    return *utf8 == nullptr ? std::string() : std::string(*utf8);
}

String callback_args_to_string(v8::Isolate *isolate, const v8::FunctionCallbackInfo<v8::Value> &info) {
    String line;
    for (int index = 0; index < info.Length(); ++index) {
        if (index > 0) line += " ";
        line += godot_string(isolate, info[index]);
    }
    return line;
}

bool get_number_property(v8::Local<v8::Context> context, v8::Local<v8::Object> object, const char *name, double *out) {
    v8::Local<v8::Value> value;
    if (!object->Get(context, v8str(context->GetIsolate(), name)).ToLocal(&value)) return false;
    if (!value->IsNumber()) return false;
    *out = value.As<v8::Number>()->Value();
    return true;
}

v8::Local<v8::Object> make_plain_object(v8::Local<v8::Context> context,
                                        const char *type,
                                        std::initializer_list<std::pair<const char *, double>> fields) {
    v8::Isolate *isolate = context->GetIsolate();
    v8::Local<v8::Object> object = v8::Object::New(isolate);
    object->Set(context, v8str(isolate, "__godot_type"), v8str(isolate, type)).Check();
    for (const auto &field : fields) {
        object->Set(context, v8str(isolate, field.first), v8::Number::New(isolate, field.second)).Check();
    }
    return object;
}

bool read_embedded_svelte_source(const String &path, String *out_source) {
    if (path == "__svelte-compiler__") { *out_source = String(embedded::svelte_compiler_js); return true; }
    if (path == "__svelte-renderer__") { *out_source = String(embedded::svelte_renderer_js); return true; }
    if (path == "__svelte-internal__") { *out_source = String(embedded::svelte_internal_js); return true; }
    return false;
}

bool read_module_source(const String &path, String *out_source) {
    if (read_embedded_svelte_source(path, out_source)) return true;
    if (!FileAccess::file_exists(path)) return false;
    *out_source = FileAccess::get_file_as_string(path);
    return true;
}

bool read_module_source_or_precompiled(const String &path, String *out_source, bool *out_precompiled) {
    if (out_precompiled != nullptr) *out_precompiled = false;
    if (read_embedded_svelte_source(path, out_source)) return true;
    if (path.ends_with(".svelte") && load_precompiled_svelte(path, V8Engine::is_hot_reload_enabled(), out_source)) {
        if (out_precompiled != nullptr) *out_precompiled = true;
        return true;
    }
    if (!FileAccess::file_exists(path)) return false;
    *out_source = FileAccess::get_file_as_string(path);
    return true;
}


V8Engine *engine_from_isolate(v8::Isolate *isolate) {
    return isolate == nullptr ? nullptr : static_cast<V8Engine *>(isolate->GetData(0));
}

V8Engine *current_engine() {
    return engine_from_isolate(v8::Isolate::GetCurrent());
}

bool enable_shared_array_buffer(v8::Local<v8::Context>) { return true; }

struct WorkerMessage {
    std::vector<uint8_t> bytes;
    std::vector<std::shared_ptr<v8::BackingStore>> shared_buffers;
    std::vector<std::shared_ptr<v8::BackingStore>> transferred_buffers;
    bool is_error = false;
    std::string error_message;
};

struct WorkerState {
    int id = 0;
    std::string path;
    std::string source;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<WorkerMessage> to_worker;
    std::deque<WorkerMessage> to_main;
    bool stop_requested = false;
    bool finished = false;
    std::atomic<v8::Isolate *> isolate{nullptr};
    v8::Global<v8::Object> owner; // the main-thread Worker object
    std::vector<v8::Global<v8::Function>> main_listeners;
    std::vector<v8::Global<v8::Function>> main_error_listeners;
    std::vector<v8::Global<v8::Function>> worker_listeners;
    std::vector<v8::Global<v8::Function>> worker_error_listeners;
};

std::mutex g_worker_map_mutex;
std::unordered_map<int, std::shared_ptr<WorkerState>> g_worker_states;
int g_next_worker_id = 1;

void worker_thread_main(std::shared_ptr<WorkerState> state);

std::shared_ptr<WorkerState> worker_by_id(int id) {
    std::lock_guard<std::mutex> lock(g_worker_map_mutex);
    auto it = g_worker_states.find(id);
    return it == g_worker_states.end() ? std::shared_ptr<WorkerState>() : it->second;
}

class WorkerSerializerDelegate final : public v8::ValueSerializer::Delegate {
public:
    explicit WorkerSerializerDelegate(v8::Isolate *isolate) : isolate_(isolate) {}

    void ThrowDataCloneError(v8::Local<v8::String> message) override {
        isolate_->ThrowException(v8::Exception::Error(message));
    }

    v8::Maybe<uint32_t> GetSharedArrayBufferId(v8::Isolate *, v8::Local<v8::SharedArrayBuffer> shared_array_buffer) override {
        std::shared_ptr<v8::BackingStore> store = shared_array_buffer->GetBackingStore();
        for (size_t index = 0; index < shared_buffers.size(); ++index) {
            if (shared_buffers[index].get() == store.get()) return v8::Just(static_cast<uint32_t>(index));
        }
        shared_buffers.push_back(std::move(store));
        return v8::Just(static_cast<uint32_t>(shared_buffers.size() - 1));
    }

    std::vector<std::shared_ptr<v8::BackingStore>> shared_buffers;

private:
    v8::Isolate *isolate_;
};

class WorkerDeserializerDelegate final : public v8::ValueDeserializer::Delegate {
public:
    explicit WorkerDeserializerDelegate(std::vector<std::shared_ptr<v8::BackingStore>> shared) : shared_buffers(std::move(shared)) {}

    v8::MaybeLocal<v8::SharedArrayBuffer> GetSharedArrayBufferFromId(v8::Isolate *isolate, uint32_t id) override {
        if (id >= shared_buffers.size()) return v8::MaybeLocal<v8::SharedArrayBuffer>();
        return v8::SharedArrayBuffer::New(isolate, shared_buffers[id]);
    }

private:
    std::vector<std::shared_ptr<v8::BackingStore>> shared_buffers;
};

bool serialize_worker_value(V8Engine *engine, v8::Local<v8::Value> value, v8::Local<v8::Value> transfer, WorkerMessage *message) {
    v8::Isolate *isolate = engine->isolate();
    v8::Local<v8::Context> context = engine->context();
    v8::HandleScope scope(isolate);
    WorkerSerializerDelegate delegate(isolate);
    v8::ValueSerializer serializer(isolate, &delegate);
    serializer.WriteHeader();

    std::vector<v8::Local<v8::ArrayBuffer>> transfer_buffers;
    if (!transfer.IsEmpty() && transfer->IsArray()) {
        v8::Local<v8::Array> array = transfer.As<v8::Array>();
        for (uint32_t index = 0; index < array->Length(); ++index) {
            v8::Local<v8::Value> item;
            if (!array->Get(context, index).ToLocal(&item) || !item->IsArrayBuffer()) {
                isolate->ThrowException(v8::Exception::TypeError(v8str(isolate, "Worker.postMessage transfer list only supports ArrayBuffer")));
                return false;
            }
            v8::Local<v8::ArrayBuffer> buffer = item.As<v8::ArrayBuffer>();
            serializer.TransferArrayBuffer(index, buffer);
            message->transferred_buffers.push_back(buffer->GetBackingStore());
            transfer_buffers.push_back(buffer);
        }
    }

    v8::Maybe<bool> wrote = serializer.WriteValue(context, value);
    if (wrote.IsNothing() || !wrote.FromJust()) return false;
    auto [data, size] = serializer.Release();
    if (size > 0) message->bytes.assign(data, data + size);
    delegate.FreeBufferMemory(data);
    message->shared_buffers = std::move(delegate.shared_buffers);
    for (v8::Local<v8::ArrayBuffer> &buffer : transfer_buffers) {
        v8::Maybe<bool> detached = buffer->Detach(v8::Local<v8::Value>());
        (void)detached;
    }
    return true;
}

bool deserialize_worker_value(V8Engine *engine, const WorkerMessage &message, v8::Local<v8::Value> *out) {
    v8::Isolate *isolate = engine->isolate();
    // Caller owns the active HandleScope: the returned Local must outlive this call.
    WorkerDeserializerDelegate delegate(message.shared_buffers);
    v8::ValueDeserializer deserializer(isolate, message.bytes.data(), message.bytes.size(), &delegate);
    for (size_t index = 0; index < message.transferred_buffers.size(); ++index) {
        v8::Local<v8::ArrayBuffer> buffer = v8::ArrayBuffer::New(isolate, message.transferred_buffers[index]);
        deserializer.TransferArrayBuffer(static_cast<uint32_t>(index), buffer);
    }
    v8::Maybe<bool> header = deserializer.ReadHeader(engine->context());
    if (header.IsNothing() || !header.FromJust()) return false;
    v8::Local<v8::Value> value;
    if (!deserializer.ReadValue(engine->context()).ToLocal(&value)) return false;
    *out = value;
    return true;
}

v8::Local<v8::Object> make_worker_event(v8::Isolate *isolate, v8::Local<v8::Value> data) {
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    v8::Local<v8::Object> event = v8::Object::New(isolate);
    event->CreateDataProperty(context, v8str(isolate, "data"), data).Check();
    return event;
}

v8::Local<v8::Object> make_worker_error_event(v8::Isolate *isolate, const std::string &message) {
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    v8::Local<v8::Object> event = v8::Object::New(isolate);
    event->CreateDataProperty(context, v8str(isolate, "message"), v8str(isolate, message.c_str())).Check();
    event->CreateDataProperty(context, v8str(isolate, "filename"), v8str(isolate, "")).Check();
    event->CreateDataProperty(context, v8str(isolate, "lineno"), v8::Integer::New(isolate, 0)).Check();
    event->CreateDataProperty(context, v8str(isolate, "colno"), v8::Integer::New(isolate, 0)).Check();
    event->CreateDataProperty(context, v8str(isolate, "error"), v8::Exception::Error(v8str(isolate, message.c_str()))).Check();
    return event;
}

void worker_queue_error(WorkerState *state, const String &message) {
    WorkerMessage error;
    error.is_error = true;
    error.error_message = message.utf8().get_data();
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->to_main.push_back(std::move(error));
    }
    state->cv.notify_one();
}

void listener_add(std::vector<v8::Global<v8::Function>> &listeners, v8::Isolate *isolate, v8::Local<v8::Function> function) {
    for (v8::Global<v8::Function> &listener : listeners) {
        if (listener.Get(isolate)->StrictEquals(function)) return;
    }
    listeners.emplace_back(isolate, function);
}

void listener_remove(std::vector<v8::Global<v8::Function>> &listeners, v8::Isolate *isolate, v8::Local<v8::Function> function) {
    for (size_t index = 0; index < listeners.size(); ++index) {
        if (listeners[index].Get(isolate)->StrictEquals(function)) {
            listeners.erase(listeners.begin() + index);
            return;
        }
    }
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static std::string percent_decode(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            int hi = hex_value(in[i + 1]);
            int lo = hex_value(in[i + 2]);
            if (hi >= 0 && lo >= 0) { out.push_back(static_cast<char>((hi << 4) | lo)); i += 2; continue; }
        }
        out.push_back(in[i]);
    }
    return out;
}

static std::string base64_decode(const std::string &in) {
    static const signed char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    (void)table;
    std::string out;
    int value = 0, bits = -8;
    for (unsigned char c : in) {
        int index = -1;
        if (c >= 'A' && c <= 'Z') index = c - 'A';
        else if (c >= 'a' && c <= 'z') index = c - 'a' + 26;
        else if (c >= '0' && c <= '9') index = c - '0' + 52;
        else if (c == '+' || c == '-') index = 62;
        else if (c == '/' || c == '_') index = 63;
        else continue;
        value = (value << 6) | index;
        bits += 6;
        if (bits >= 0) { out.push_back(static_cast<char>((value >> bits) & 0xFF)); bits -= 8; }
    }
    return out;
}

static bool decode_worker_data_url(const String &url, String *out_source, bool *out_typescript) {
    std::string raw = url.utf8().get_data();
    if (raw.rfind("data:", 0) != 0) return false;
    size_t comma = raw.find(',');
    if (comma == std::string::npos) return false;
    std::string meta = raw.substr(5, comma - 5);
    std::string payload = raw.substr(comma + 1);
    bool is_base64 = meta.find(";base64") != std::string::npos;
    std::string bytes = is_base64 ? base64_decode(payload) : percent_decode(payload);
    if (out_typescript != nullptr) *out_typescript = meta.find("typescript") != std::string::npos || meta.find("ts") != std::string::npos;
    *out_source = String::utf8(bytes.data(), static_cast<int>(bytes.size()));
    return true;
}

static String resolve_worker_entry_path(v8::Isolate *isolate, const String &specifier) {
    String spec = specifier.strip_edges();
    if (spec.begins_with("res://") || spec.begins_with("user://")) return spec.simplify_path();
    if (spec.begins_with("./") || spec.begins_with("../")) {
        v8::Local<v8::String> current = v8::StackTrace::CurrentScriptNameOrSourceURL(isolate);
        String from = V8Engine::from_v8_string(isolate, current);
        String base = from.get_base_dir();
        if (!base.is_empty()) return base.path_join(spec).simplify_path();
    }
    return spec;
}

std::shared_ptr<WorkerState> worker_from_receiver(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Local<v8::Value> id_value;
    if (!info.This()->Get(info.GetIsolate()->GetCurrentContext(), v8str(info.GetIsolate(), "__libram_worker_id")).ToLocal(&id_value) || !id_value->IsInt32()) return std::shared_ptr<WorkerState>();
    return worker_by_id(id_value.As<v8::Int32>()->Value());
}

void worker_constructor_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    if (!info.IsConstructCall() || info.Length() < 1) {
        isolate->ThrowException(v8::Exception::TypeError(v8str(isolate, "Worker requires a module path: new Worker(\"res://...\")")));
        return;
    }
    v8::Local<v8::Value> path_value = info[0];
    if (!path_value->IsString() && !path_value->ToString(context).ToLocal(&path_value)) return;
    const String spec = godot_string(isolate, path_value);

    String source;
    String path = spec;
    bool is_data = spec.begins_with("data:");
    bool is_typescript = false;
    if (is_data) {
        if (!decode_worker_data_url(spec, &source, &is_typescript) || source.is_empty()) {
            isolate->ThrowException(v8::Exception::SyntaxError(v8str(isolate, "Libram: invalid data URL for Worker")));
            return;
        }
    } else {
        path = resolve_worker_entry_path(isolate, spec);
        source = FileAccess::get_file_as_string(path);
        if (source.is_empty()) {
            isolate->ThrowException(v8::Exception::Error(v8str(isolate, String("Libram: worker module not found: ") + path)));
            return;
        }
    }

    auto state = std::make_shared<WorkerState>();
    {
        std::lock_guard<std::mutex> lock(g_worker_map_mutex);
        state->id = g_next_worker_id++;
        g_worker_states[state->id] = state;
    }
    if (is_data) path = String("data:worker-") + String(std::to_string(state->id).c_str()) + (is_typescript ? ".ts" : ".js");
    state->path = path.utf8().get_data();
    state->source = source.utf8().get_data();
    state->owner.Reset(isolate, info.This());
    info.This()->Set(context, v8str(isolate, "__libram_worker_id"), v8::Integer::New(isolate, state->id)).Check();
    std::thread([state]() { worker_thread_main(state); }).detach();
}

void worker_post_message_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (info.Length() < 1) return;
    auto state = worker_from_receiver(info);
    if (state == nullptr) return;
    V8Engine *engine = engine_from_isolate(info.GetIsolate());
    if (engine == nullptr) return;
    WorkerMessage message;
    v8::Local<v8::Value> transfer;
    if (info.Length() > 1) transfer = info[1];
    if (!serialize_worker_value(engine, info[0], transfer, &message)) return;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->to_worker.push_back(std::move(message));
    }
    state->cv.notify_one();
}

void worker_terminate_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    auto state = worker_from_receiver(info);
    if (state == nullptr) return;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->stop_requested = true;
    }
    v8::Isolate *isolate = state->isolate.load();
    if (isolate != nullptr) isolate->TerminateExecution();
    state->cv.notify_all();
}


void worker_add_event_listener_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (info.Length() < 2 || !info[0]->IsString() || !info[1]->IsFunction()) return;
    auto state = worker_from_receiver(info);
    if (state == nullptr) return;
    String type = godot_string(info.GetIsolate(), info[0]);
    if (type == "message") listener_add(state->main_listeners, info.GetIsolate(), info[1].As<v8::Function>());
    else if (type == "error") listener_add(state->main_error_listeners, info.GetIsolate(), info[1].As<v8::Function>());
}

void worker_self_add_event_listener_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (info.Length() < 2 || !info[0]->IsString() || !info[1]->IsFunction()) return;
    v8::Isolate *isolate = info.GetIsolate();
    WorkerState *state = static_cast<WorkerState *>(isolate->GetData(1));
    if (state == nullptr) return;
    String type = godot_string(isolate, info[0]);
    if (type == "message") listener_add(state->worker_listeners, isolate, info[1].As<v8::Function>());
    else if (type == "error") listener_add(state->worker_error_listeners, isolate, info[1].As<v8::Function>());
}

void worker_remove_event_listener_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (info.Length() < 2 || !info[0]->IsString() || !info[1]->IsFunction()) return;
    auto state = worker_from_receiver(info);
    if (state == nullptr) return;
    String type = godot_string(info.GetIsolate(), info[0]);
    if (type == "message") listener_remove(state->main_listeners, info.GetIsolate(), info[1].As<v8::Function>());
    else if (type == "error") listener_remove(state->main_error_listeners, info.GetIsolate(), info[1].As<v8::Function>());
}

void worker_self_remove_event_listener_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (info.Length() < 2 || !info[0]->IsString() || !info[1]->IsFunction()) return;
    v8::Isolate *isolate = info.GetIsolate();
    WorkerState *state = static_cast<WorkerState *>(isolate->GetData(1));
    if (state == nullptr) return;
    String type = godot_string(isolate, info[0]);
    if (type == "message") listener_remove(state->worker_listeners, isolate, info[1].As<v8::Function>());
    else if (type == "error") listener_remove(state->worker_error_listeners, isolate, info[1].As<v8::Function>());
}

void worker_self_post_message_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (info.Length() < 1) return;
    v8::Isolate *isolate = info.GetIsolate();
    V8Engine *engine = engine_from_isolate(isolate);
    WorkerState *state = static_cast<WorkerState *>(isolate->GetData(1));
    if (engine == nullptr || state == nullptr) return;
    WorkerMessage message;
    v8::Local<v8::Value> transfer;
    if (info.Length() > 1) transfer = info[1];
    if (!serialize_worker_value(engine, info[0], transfer, &message)) return;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->to_main.push_back(std::move(message));
    }
    state->cv.notify_one();
}

void worker_thread_main(std::shared_ptr<WorkerState> state);

} // namespace

struct V8Engine::MethodTarget {
    uint64_t object_id;
    StringName method;
};

struct V8Engine::ObjectBinding {
    uint64_t object_id;
    v8::Global<v8::Object> handle;
    Ref<RefCounted> ref;
    std::unordered_map<std::string, v8::Global<v8::Function>> methods;
    std::vector<std::unique_ptr<MethodTarget>> method_targets;
};

struct V8Engine::SignalTarget {
    uint64_t owner_id = 0;
    std::string name;
    std::vector<v8::Global<v8::Function>> listeners;
};

V8Engine *V8Engine::instance_ = nullptr;
bool V8Engine::shutting_down_ = false;

V8Engine::V8Engine() = default;

V8Engine::~V8Engine() = default;

bool V8Engine::is_initialized() {
    return instance_ != nullptr;
}

bool V8Engine::is_hot_reload_enabled() {
    return OS::get_singleton() != nullptr && (OS::get_singleton()->is_debug_build() || OS::get_singleton()->has_feature("editor"));
}

V8Engine *V8Engine::get() {
    if (shutting_down_) return nullptr;
    if (instance_ == nullptr) {
        instance_ = new V8Engine();
        if (!instance_->initialize()) {
            delete instance_;
            instance_ = nullptr;
            return nullptr;
        }
    }
    return instance_;
}

bool V8Engine::initialize() {
    g_engine_thread = std::this_thread::get_id();

    v8::V8::InitializeICU();
    // V8 treats a C++ stack deeper than --stack-size as a non-central (fiber)
    // stack and aborts on object allocation. Godot's scene-processing call
    // chain can be deep, so give V8 the same order of magnitude as the OS
    // thread stack instead of V8's 984 KB default.
    v8::V8::SetFlagsFromString("--stack-size=16384");

    platform_ = v8::platform::NewDefaultPlatform();
    if (!platform_) {
        UtilityFunctions::push_error("Libram: failed to create the V8 platform");
        return false;
    }
    v8::V8::InitializePlatform(platform_.get());
    if (!v8::V8::Initialize()) {
        UtilityFunctions::push_error("Libram: V8::Initialize failed");
        return false;
    }

    allocator_ = v8::ArrayBuffer::Allocator::NewDefaultAllocator();
    v8::Isolate::CreateParams params;
    params.array_buffer_allocator = allocator_;
    isolate_ = v8::Isolate::New(params);
    if (!isolate_) {
        UtilityFunctions::push_error("Libram: failed to create an isolate");
        return false;
    }
    isolate_->SetData(0, this);
    isolate_->SetSharedArrayBufferConstructorEnabledCallback(enable_shared_array_buffer);

    isolate_->Enter();
    isolate_->SetHostImportModuleDynamicallyCallback(host_import_module_dynamically_callback);
    isolate_->SetHostInitializeImportMetaObjectCallback(host_initialize_import_meta_object_callback);
    v8::HandleScope scope(isolate_);
    v8::Local<v8::ObjectTemplate> global_template = v8::ObjectTemplate::New(isolate_);
    global_template->SetHandler(v8::NamedPropertyHandlerConfiguration(
        global_getter, global_setter, nullptr, nullptr, nullptr,
        v8::Local<v8::Value>(), v8::PropertyHandlerFlags::kNonMasking));
    v8::Local<v8::Context> context = v8::Context::New(isolate_, nullptr, global_template);
    context_.Reset(isolate_, context);
    context->Enter();
    build_globals();
    install_worker_bindings();
    if (EngineDebugger::get_singleton() != nullptr && EngineDebugger::get_singleton()->is_active()) {
        V8Debugger::get()->ensure_started(isolate_, context);
    }
    return true;
}

void V8Engine::shutdown() {
    if (instance_ == nullptr) return;
    stop_all_workers();
    shutting_down_ = true;
    V8Engine *engine = instance_;

    for (auto &entry : engine->bindings_) {
        entry.second->handle.Reset();
        delete entry.second;
    }
    engine->bindings_.clear();
    engine->module_cache_.clear();
    engine->module_identity_paths_.clear();
    engine->module_dependencies_.clear();
    engine->module_dependents_.clear();
    engine->module_mtimes_.clear();
    engine->module_hashes_.clear();
    engine->source_maps_.clear();
    engine->hmr_accept_callbacks_.clear();
    engine->godot_module_.Reset();
    engine->godot_global_.Reset();
    engine->object_template_.Reset();
    engine->class_properties_.clear();
    engine->class_constructors_.clear();
    engine->value_constructors_.clear();
    engine->method_targets_.clear();
    engine->signal_targets_.clear();

    if (engine->isolate_) {
        engine->context_.Reset();
        engine->isolate_->Exit();
        engine->isolate_->Dispose();
        engine->isolate_ = nullptr;
    }
    delete engine->allocator_;
    engine->allocator_ = nullptr;
    v8::V8::Dispose();
    v8::V8::DisposePlatform();
    engine->platform_.reset();

    delete engine;
    instance_ = nullptr;
}


void V8Engine::destroy_worker(V8Engine *engine) {
    if (engine == nullptr) return;
    engine->dispose_worker();
    delete engine;
}

V8Engine *V8Engine::create_worker() {
    V8Engine *engine = new V8Engine();
    if (!engine->initialize_worker()) {
        delete engine;
        return nullptr;
    }
    return engine;
}

bool V8Engine::initialize_worker() {
    allocator_ = v8::ArrayBuffer::Allocator::NewDefaultAllocator();
    v8::Isolate::CreateParams params;
    params.array_buffer_allocator = allocator_;
    isolate_ = v8::Isolate::New(params);
    if (!isolate_) {
        UtilityFunctions::push_error("Libram: failed to create a worker isolate");
        delete allocator_;
        allocator_ = nullptr;
        return false;
    }

    isolate_->SetData(0, this);
    isolate_->SetSharedArrayBufferConstructorEnabledCallback(enable_shared_array_buffer);
    isolate_->Enter();
    isolate_->SetHostImportModuleDynamicallyCallback(host_import_module_dynamically_callback);
    isolate_->SetHostInitializeImportMetaObjectCallback(host_initialize_import_meta_object_callback);

    v8::HandleScope scope(isolate_);
    v8::Local<v8::ObjectTemplate> global_template = v8::ObjectTemplate::New(isolate_);
    global_template->SetHandler(v8::NamedPropertyHandlerConfiguration(
        global_getter, global_setter, nullptr, nullptr, nullptr,
        v8::Local<v8::Value>(), v8::PropertyHandlerFlags::kNonMasking));
    v8::Local<v8::Context> context = v8::Context::New(isolate_, nullptr, global_template);
    context_.Reset(isolate_, context);
    context->Enter();
    build_globals();

    // Worker-side globals: self is the global object and postMessage sends to
    // the main thread. The main thread sets global onmessage to a function.
    context->Global()->Set(context, v8str(isolate_, "self"), context->Global()).Check();
    context->Global()->Set(context, v8str(isolate_, "postMessage"),
                           v8::Function::New(context, worker_self_post_message_callback).ToLocalChecked()).Check();
    context->Global()->Set(context, v8str(isolate_, "addEventListener"),
                           v8::Function::New(context, worker_self_add_event_listener_callback).ToLocalChecked()).Check();
    context->Global()->Set(context, v8str(isolate_, "removeEventListener"),
                           v8::Function::New(context, worker_self_remove_event_listener_callback).ToLocalChecked()).Check();
    return true;
}

void V8Engine::dispose_worker() {
    for (auto &entry : bindings_) {
        entry.second->handle.Reset();
        delete entry.second;
    }
    bindings_.clear();
    module_cache_.clear();
    module_identity_paths_.clear();
    module_dependencies_.clear();
    module_dependents_.clear();
    module_mtimes_.clear();
    module_hashes_.clear();
    source_maps_.clear();
    hmr_accept_callbacks_.clear();
    godot_module_.Reset();
    godot_global_.Reset();
    object_template_.Reset();
    class_properties_.clear();
    class_constructors_.clear();
    value_constructors_.clear();
    method_targets_.clear();
    signal_targets_.clear();

    if (isolate_) {
        context_.Reset();
        isolate_->Exit();
        isolate_->Dispose();
        isolate_ = nullptr;
    }
    delete allocator_;
    allocator_ = nullptr;
}

void V8Engine::install_worker_bindings() {
    v8::HandleScope scope(isolate_);
    v8::Local<v8::Context> context = this->context();
    v8::Local<v8::Function> constructor = v8::Function::New(context, worker_constructor_callback).ToLocalChecked();
    constructor->SetName(v8str(isolate_, "Worker"));
    v8::Local<v8::Value> prototype_value;
    if (constructor->Get(context, v8str(isolate_, "prototype")).ToLocal(&prototype_value) && prototype_value->IsObject()) {
        v8::Local<v8::Object> prototype = prototype_value.As<v8::Object>();
        prototype->Set(context, v8str(isolate_, "postMessage"), v8::Function::New(context, worker_post_message_callback).ToLocalChecked()).Check();
        prototype->Set(context, v8str(isolate_, "terminate"), v8::Function::New(context, worker_terminate_callback).ToLocalChecked()).Check();
        prototype->Set(context, v8str(isolate_, "addEventListener"), v8::Function::New(context, worker_add_event_listener_callback).ToLocalChecked()).Check();
        prototype->Set(context, v8str(isolate_, "removeEventListener"), v8::Function::New(context, worker_remove_event_listener_callback).ToLocalChecked()).Check();
    }
    context->Global()->Set(context, v8str(isolate_, "Worker"), constructor).Check();
}

void V8Engine::poll_workers() {
    V8Engine *engine = instance_;
    if (engine == nullptr) return;

    std::vector<std::pair<std::shared_ptr<WorkerState>, WorkerMessage>> pending;
    {
        std::lock_guard<std::mutex> map_lock(g_worker_map_mutex);
        for (auto &entry : g_worker_states) {
            std::shared_ptr<WorkerState> state = entry.second;
            std::lock_guard<std::mutex> lock(state->mutex);
            while (!state->to_main.empty()) {
                pending.emplace_back(state, std::move(state->to_main.front()));
                state->to_main.pop_front();
            }
        }
    }

    for (auto &item : pending) {
        std::shared_ptr<WorkerState> state = item.first;
        WorkerMessage &message = item.second;
        v8::HandleScope scope(engine->isolate());
        v8::Context::Scope context_scope(engine->context());
        if (state->owner.IsEmpty()) continue;
        v8::Local<v8::Object> owner = state->owner.Get(engine->isolate());
        if (message.is_error) {
            v8::Local<v8::Object> event = make_worker_error_event(engine->isolate(), message.error_message);
            v8::Local<v8::Value> onerror;
            bool has_onerror = owner->Get(engine->context(), v8str(engine->isolate(), "onerror")).ToLocal(&onerror) && onerror->IsFunction();
            v8::Local<v8::Value> call_args[1] = {event};
            v8::TryCatch try_catch(engine->isolate());
            v8::Local<v8::Value> result;
            if (has_onerror && !onerror.As<v8::Function>()->Call(engine->context(), owner, 1, call_args).ToLocal(&result)) {
                UtilityFunctions::push_error("Libram: worker onerror failed: ", engine->exception_to_string(try_catch));
            }
            for (v8::Global<v8::Function> &listener : state->main_error_listeners) {
                if (!listener.Get(engine->isolate())->Call(engine->context(), owner, 1, call_args).ToLocal(&result)) {
                    UtilityFunctions::push_error("Libram: worker error listener failed: ", engine->exception_to_string(try_catch));
                }
            }
            continue;
        }
        v8::Local<v8::Value> value;
        if (!deserialize_worker_value(engine, message, &value)) continue;
        v8::Local<v8::Value> handler;
        bool has_handler = owner->Get(engine->context(), v8str(engine->isolate(), "onmessage")).ToLocal(&handler) && handler->IsFunction();
        if (!has_handler && state->main_listeners.empty()) continue;
        v8::Local<v8::Object> event = make_worker_event(engine->isolate(), value);
        v8::Local<v8::Value> call_args[1] = {event};
        v8::TryCatch try_catch(engine->isolate());
        v8::Local<v8::Value> result;
        if (has_handler && !handler.As<v8::Function>()->Call(engine->context(), owner, 1, call_args).ToLocal(&result)) {
            UtilityFunctions::push_error("Libram: worker onmessage failed: ", engine->exception_to_string(try_catch));
        }
        for (v8::Global<v8::Function> &listener : state->main_listeners) {
            if (!listener.Get(engine->isolate())->Call(engine->context(), owner, 1, call_args).ToLocal(&result)) {
                UtilityFunctions::push_error("Libram: worker message listener failed: ", engine->exception_to_string(try_catch));
            }
        }
    }
}

void V8Engine::stop_all_workers() {
    std::lock_guard<std::mutex> map_lock(g_worker_map_mutex);
    for (auto &entry : g_worker_states) {
        std::shared_ptr<WorkerState> state = entry.second;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->stop_requested = true;
        }
        v8::Isolate *isolate = state->isolate.load();
        if (isolate != nullptr) isolate->TerminateExecution();
        state->cv.notify_all();
    }
}

namespace {
void worker_thread_main(std::shared_ptr<WorkerState> state) {
    V8Engine *engine = V8Engine::create_worker();
    if (engine == nullptr) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->finished = true;
        state->cv.notify_all();
        return;
    }
    state->isolate.store(engine->isolate());
    engine->isolate()->SetData(1, state.get());

    String error;
    v8::Global<v8::Object> module_namespace = engine->compile_module(String(state->source.c_str()), String(state->path.c_str()), &error);
    if (module_namespace.IsEmpty()) {
        UtilityFunctions::push_error("Libram: worker failed to load ", String(state->path.c_str()), ": ", error);
        worker_queue_error(state.get(), error);
    }

    while (true) {
        std::deque<WorkerMessage> batch;
        {
            std::unique_lock<std::mutex> lock(state->mutex);
            state->cv.wait(lock, [&state]() { return state->stop_requested || !state->to_worker.empty(); });
            if (state->stop_requested) break;
            batch.swap(state->to_worker);
        }
        for (auto &message : batch) {
            v8::HandleScope scope(engine->isolate());
            v8::Context::Scope context_scope(engine->context());
            v8::Local<v8::Value> value;
            if (!deserialize_worker_value(engine, message, &value)) continue;
            v8::Local<v8::Value> handler;
            bool has_handler = engine->context()->Global()->Get(engine->context(), v8str(engine->isolate(), "onmessage")).ToLocal(&handler) && handler->IsFunction();
            if (!has_handler && state->worker_listeners.empty()) continue;
            v8::Local<v8::Object> event = make_worker_event(engine->isolate(), value);
            v8::Local<v8::Value> call_args[1] = {event};
            v8::TryCatch try_catch(engine->isolate());
            v8::Local<v8::Value> result;
            bool handler_failed = has_handler && !handler.As<v8::Function>()->Call(engine->context(), engine->context()->Global(), 1, call_args).ToLocal(&result);
            if (handler_failed) {
                const String message_text = engine->exception_to_string(try_catch);
                UtilityFunctions::push_error("Libram: worker handler failed: ", message_text);
                worker_queue_error(state.get(), message_text);
            }
            if (!handler_failed) {
                for (v8::Global<v8::Function> &listener : state->worker_listeners) {
                    if (!listener.Get(engine->isolate())->Call(engine->context(), engine->context()->Global(), 1, call_args).ToLocal(&result)) {
                        const String message_text = engine->exception_to_string(try_catch);
                        UtilityFunctions::push_error("Libram: worker listener failed: ", message_text);
                        worker_queue_error(state.get(), message_text);
                        break;
                    }
                }
            }
        }
        engine->frame();
    }

    module_namespace.Reset();
    state->worker_listeners.clear();
    V8Engine::destroy_worker(engine);
    state->isolate.store(nullptr);
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->finished = true;
    }
    state->cv.notify_all();
}

} // namespace

void V8Engine::build_globals() {
    install_godot_object();
    install_console();
#ifdef LIBRAM_WITH_ICU
    install_icu_bindings(isolate_, context());
#endif
    context()->Global()->Set(context(), v8str(isolate_, "queueMicrotask"),
                              v8::Function::New(context(), queue_microtask_callback).ToLocalChecked()).Check();
    v8::Local<v8::FunctionTemplate> event_target_tmpl = v8::FunctionTemplate::New(isolate_);
    event_target_tmpl->SetClassName(v8str(isolate_, "EventTarget"));
    context()->Global()->Set(context(), v8str(isolate_, "EventTarget"),
                              event_target_tmpl->GetFunction(context()).ToLocalChecked()).Check();
}

void V8Engine::queue_microtask_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    if (info.Length() < 1 || !info[0]->IsFunction()) {
        isolate->ThrowException(v8::Exception::TypeError(v8str(isolate, "queueMicrotask expects a function")));
        return;
    }
    isolate->EnqueueMicrotask(info[0].As<v8::Function>());
}

void V8Engine::install_godot_object() {
    v8::HandleScope scope(isolate_);
    v8::Local<v8::Context> context = this->context();

    v8::Local<v8::Object> godot_object = v8::Object::New(isolate_);

    auto add_function = [&](const char *name, v8::FunctionCallback callback) {
        godot_object->CreateDataProperty(context, v8str(isolate_, name),
                                         v8::Function::New(context, callback).ToLocalChecked()).Check();
    };
    add_function("create", godot_create_callback);
    add_function("load", godot_load_callback);
    add_function("print", godot_print_callback);
    add_function("push_error", godot_push_error_callback);
    add_function("push_warning", godot_push_warning_callback);
    add_function("singleton", godot_singleton_callback);
    add_function("signal", godot_signal_callback);

    // Expose all Godot classes as constructors on the godot object so
    // `new godot.Node()` works the same way as `new Node()` from the module.
    PackedStringArray class_names = ClassDB::get_class_list();
    for (int64_t index = 0; index < class_names.size(); ++index) {
        String class_name = class_names[index];
        godot_object->CreateDataProperty(context, v8str(isolate_, class_name),
                                         make_class_constructor(std::string(class_name.utf8().get_data()))).Check();
    }

    // Populate engine singletons as plain properties. This keeps lookup
    // deterministic and avoids consulting Engine for arbitrary names.
    PackedStringArray singleton_names = Engine::get_singleton()->get_singleton_list();
    for (int64_t index = 0; index < singleton_names.size(); ++index) {
        StringName singleton_name = singleton_names[index];
        Object *singleton = Engine::get_singleton()->get_singleton(singleton_name);
        if (singleton != nullptr) {
            godot_object->CreateDataProperty(context, v8str(isolate_, String(singleton_name)), wrap_object(singleton)).Check();
        }
    }

    install_value_constructors(godot_object);
    install_global_enums(godot_object);
    context->Global()->Set(context, v8str(isolate_, "godot"), godot_object).Check();
    context->Global()->Set(context, v8str(isolate_, "print"), godot_object->Get(context, v8str(isolate_, "print")).ToLocalChecked()).Check();
    godot_global_.Reset(isolate_, godot_object);
}

void V8Engine::install_console() {
    v8::HandleScope scope(isolate_);
    v8::Local<v8::Context> context = this->context();
    v8::Local<v8::Object> console = v8::Object::New(isolate_);
    console->Set(context, v8str(isolate_, "log"), v8::Function::New(context, console_log_callback).ToLocalChecked()).Check();
    console->Set(context, v8str(isolate_, "info"), v8::Function::New(context, console_log_callback).ToLocalChecked()).Check();
    console->Set(context, v8str(isolate_, "warn"), v8::Function::New(context, console_warn_callback).ToLocalChecked()).Check();
    console->Set(context, v8str(isolate_, "error"), v8::Function::New(context, console_error_callback).ToLocalChecked()).Check();
    context->Global()->Set(context, v8str(isolate_, "console"), console).Check();
}

void V8Engine::install_value_constructors(v8::Local<v8::Object> godot_object) {
    v8::HandleScope scope(isolate_);
    v8::Local<v8::Context> context = this->context();
    const char *types[] = {"Vector2", "Vector2i", "Vector3", "Vector3i", "Vector4", "Vector4i", "Color", "Rect2", "Quaternion"};
    for (const char *type : types) {
        v8::Local<v8::Function> function = v8::Function::New(
            context, value_constructor_callback, v8::External::New(isolate_, const_cast<char *>(type))).ToLocalChecked();
        godot_object->CreateDataProperty(context, v8str(isolate_, type), function).Check();
    }
}

void V8Engine::install_global_enums(v8::Local<v8::Object> godot_object) {
    v8::HandleScope scope(isolate_);
    v8::Local<v8::Context> ctx = this->context();
    const auto ro_attr = static_cast<v8::PropertyAttribute>(v8::ReadOnly | v8::DontDelete);

    std::unordered_map<std::string, v8::Local<v8::Object>> enum_objects;
    std::unordered_map<std::string, v8::Local<v8::Object>> ns_objects;

    for (std::size_t i = 0; i < embedded::kGlobalEnumCount; ++i) {
        const auto &entry = embedded::kGlobalEnums[i];
        std::string full_name(entry.enum_name);
        v8::Local<v8::Object> enum_obj;
        auto it = enum_objects.find(full_name);
        if (it == enum_objects.end()) {
            enum_obj = v8::Object::New(isolate_);
            enum_objects.emplace(full_name, enum_obj);
            const size_t dot = full_name.find('.');
            if (dot != std::string::npos) {
                const std::string ns_name = full_name.substr(0, dot);
                const std::string sub_name = full_name.substr(dot + 1);
                v8::Local<v8::Object> ns_obj;
                auto ns_it = ns_objects.find(ns_name);
                if (ns_it == ns_objects.end()) {
                    ns_obj = v8::Object::New(isolate_);
                    ns_objects.emplace(ns_name, ns_obj);
                } else {
                    ns_obj = ns_it->second;
                }
                ns_obj->DefineOwnProperty(ctx, v8str(isolate_, sub_name), enum_obj, ro_attr).Check();
            }
        } else {
            enum_obj = it->second;
        }

        v8::Local<v8::Number> js_val = v8::Number::New(isolate_, static_cast<double>(entry.value));
        enum_obj->DefineOwnProperty(ctx, v8str(isolate_, entry.value_name), js_val, ro_attr).Check();
        // Also expose flat @GlobalScope constant on godot (e.g. godot.KEY_MENU).
        godot_object->DefineOwnProperty(ctx, v8str(isolate_, entry.value_name), js_val, ro_attr).Check();
    }

    for (auto &pair : enum_objects) {
        pair.second->SetIntegrityLevel(ctx, v8::IntegrityLevel::kFrozen).Check();
        if (pair.first.find('.') == std::string::npos) {
            godot_object->DefineOwnProperty(ctx, v8str(isolate_, pair.first), pair.second, ro_attr).Check();
        }
    }
    for (auto &pair : ns_objects) {
        pair.second->SetIntegrityLevel(ctx, v8::IntegrityLevel::kFrozen).Check();
        godot_object->DefineOwnProperty(ctx, v8str(isolate_, pair.first), pair.second, ro_attr).Check();
    }
}

v8::Local<v8::ObjectTemplate> V8Engine::make_object_template() {
    if (object_template_.IsEmpty()) {
        v8::Local<v8::ObjectTemplate> object_template = v8::ObjectTemplate::New(isolate_);
        object_template->SetInternalFieldCount(1);
        const auto flags = static_cast<v8::PropertyHandlerFlags>(
            static_cast<int>(v8::PropertyHandlerFlags::kNonMasking) |
            static_cast<int>(v8::PropertyHandlerFlags::kOnlyInterceptStrings));
        object_template->SetHandler(v8::NamedPropertyHandlerConfiguration(
            object_getter, object_setter, object_query, nullptr, object_enumerator,
            v8::Local<v8::Value>(), flags));
        object_template_.Reset(isolate_, object_template);
    }
    return object_template_.Get(isolate_);
}

v8::Local<v8::Object> V8Engine::wrap_object(Object *object) {
    if (object == nullptr) return v8::Local<v8::Object>();
    uint64_t object_id = object->get_instance_id();
    auto found = bindings_.find(object_id);
    if (found != bindings_.end()) {
        if (!found->second->handle.IsEmpty()) return found->second->handle.Get(isolate_);
    }

    v8::Local<v8::Context> context = this->context();
    v8::Local<v8::Object> handle = make_object_template()->NewInstance(context).ToLocalChecked();
    String class_name = object->get_class();
    v8::Local<v8::Function> class_constructor = make_class_constructor(std::string(class_name.utf8().get_data()));
    v8::Local<v8::Value> prototype_value;
    if (class_constructor->Get(context, v8str(isolate_, "prototype")).ToLocal(&prototype_value) && prototype_value->IsObject()) {
        handle->SetPrototype(context, prototype_value).Check();
    }

    auto *binding = new ObjectBinding();
    binding->object_id = object_id;
    if (RefCounted *ref_counted = Object::cast_to<RefCounted>(object)) {
        binding->ref = Ref<RefCounted>(ref_counted);
    }
    handle->SetAlignedPointerInInternalField(0, binding);
    binding->handle.Reset(isolate_, handle);
    binding->handle.SetWeak(binding, weak_binding_callback, v8::WeakCallbackType::kParameter);
    bindings_[object_id] = binding;
    return handle;
}

void V8Engine::weak_binding_callback(const v8::WeakCallbackInfo<ObjectBinding> &info) {
    ObjectBinding *binding = info.GetParameter();
    V8Engine *engine = engine_from_isolate(info.GetIsolate());
    if (engine != nullptr) engine->forget_binding(binding);
}

void V8Engine::forget_binding(ObjectBinding *binding) {
    if (binding == nullptr) return;
    bindings_.erase(binding->object_id);
    binding->handle.Reset();
    delete binding;
}

Object *V8Engine::unwrap_object(v8::Local<v8::Value> value) {
    if (value.IsEmpty() || !value->IsObject()) return nullptr;
    v8::Local<v8::Object> object = value.As<v8::Object>();
    if (object->InternalFieldCount() < 1) return nullptr;
    auto *binding = static_cast<ObjectBinding *>(object->GetAlignedPointerFromInternalField(0));
    if (binding == nullptr) return nullptr;
    return ObjectDB::get_instance(ObjectID(binding->object_id));
}

bool V8Engine::object_has_property(Object *object, const StringName &name) const {
    if (object == nullptr) return false;
    // Fast path: cache native ClassDB properties per class to avoid rebuilding
    // a TypedArray<Dictionary> on every property lookup or miss.
    const String class_str = object->get_class();
    CharString class_utf8 = class_str.utf8();
    std::string class_key(class_utf8.get_data(), static_cast<size_t>(class_utf8.length()));
    auto cached = class_properties_.find(class_key);
    if (cached == class_properties_.end()) {
        std::unordered_set<std::string> prop_set;
        TypedArray<Dictionary> properties = ClassDB::class_get_property_list(class_str, false);
        prop_set.reserve(static_cast<size_t>(properties.size()));
        for (int64_t index = 0; index < properties.size(); ++index) {
            Dictionary property = properties[index];
            String prop_name = property["name"];
            if (prop_name.is_empty()) continue;
            CharString prop_utf8 = prop_name.utf8();
            prop_set.emplace(prop_utf8.get_data(), static_cast<size_t>(prop_utf8.length()));
        }
        cached = class_properties_.emplace(std::move(class_key), std::move(prop_set)).first;
    }

    const String name_str(name);
    CharString name_utf8 = name_str.utf8();
    std::string name_key(name_utf8.get_data(), static_cast<size_t>(name_utf8.length()));
    if (cached->second.find(name_key) != cached->second.end()) return true;

    // Safe fallbacks on ClassDB miss: keep non-JS script properties and dynamic
    // '/'-scoped per-instance properties (e.g. shader_parameter/*, theme_override_*/*)
    // discoverable without ever calling Object::get_property_list() on JS/Svelte
    // script instances (which would recurse into the script instance).
    Variant script_var = object->get_script();
    bool is_js_script = false;
    if (script_var.get_type() == Variant::OBJECT) {
        Script *script = Object::cast_to<Script>(script_var);
        if (script != nullptr) {
            is_js_script = script->is_class("JavaScriptScript") || script->is_class("SvelteScript");
            if (!is_js_script) {
                TypedArray<Dictionary> script_props = script->get_script_property_list();
                for (int64_t index = 0; index < script_props.size(); ++index) {
                    Dictionary property = script_props[index];
                    if (StringName(property["name"]) == name) return true;
                }
            }
        }
    }

    if (!is_js_script && name_key.find('/') != std::string::npos) {
        TypedArray<Dictionary> instance_props = object->get_property_list();
        for (int64_t index = 0; index < instance_props.size(); ++index) {
            Dictionary property = instance_props[index];
            if (StringName(property["name"]) == name) return true;
        }
    }

    return false;
}

bool V8Engine::object_has_method(Object *object, const StringName &name) const {
    return object != nullptr && object->has_method(name);
}

bool V8Engine::set_object_property(Object *object, const StringName &name, v8::Local<v8::Value> value) {
    if (object == nullptr) return false;
    if (!object_has_property(object, name)) return false;
    object->set(name, to_variant(value));
    return true;
}

v8::Local<v8::Value> V8Engine::get_object_property(Object *object, const StringName &name, bool *found) {
    *found = false;
    if (object == nullptr) return v8::Undefined(isolate_);
    if (object_has_method(object, name)) {
        *found = true;
        return make_method_function(object->get_instance_id(), name);
    }
    if (object_has_property(object, name)) {
        *found = true;
        return to_js(object->get(name));
    }
    return v8::Undefined(isolate_);
}

v8::Local<v8::Function> V8Engine::make_method_function(uint64_t object_id, const StringName &method) {
    auto binding_found = bindings_.find(object_id);
    ObjectBinding *binding = binding_found == bindings_.end() ? nullptr : binding_found->second;
    if (binding == nullptr) {
        Object *object = ObjectDB::get_instance(ObjectID(object_id));
        if (object != nullptr) {
            wrap_object(object);
            binding_found = bindings_.find(object_id);
            binding = binding_found == bindings_.end() ? nullptr : binding_found->second;
        }
    }
    if (binding == nullptr) return v8::Local<v8::Function>();

    std::string key = String(method).utf8().get_data();
    auto method_found = binding->methods.find(key);
    if (method_found != binding->methods.end()) return method_found->second.Get(isolate_);

    auto target = std::make_unique<MethodTarget>();
    target->object_id = object_id;
    target->method = method;
    MethodTarget *target_pointer = target.get();
    method_targets_.push_back(std::move(target));

    v8::Local<v8::Function> function = v8::Function::New(
        context(), method_callback, v8::External::New(isolate_, target_pointer)).ToLocalChecked();
    binding->methods.emplace(key, v8::Global<v8::Function>(isolate_, function));
    return function;
}

v8::Intercepted V8Engine::object_getter(v8::Local<v8::Name> property, const v8::PropertyCallbackInfo<v8::Value> &info) {
    if (current_engine() == nullptr || !property->IsString()) return v8::Intercepted::kNo;
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Object> holder = info.Holder();
    if (holder->InternalFieldCount() < 1) return v8::Intercepted::kNo;
    auto *binding = static_cast<ObjectBinding *>(holder->GetAlignedPointerFromInternalField(0));
    if (binding == nullptr) return v8::Intercepted::kNo;
    Object *object = ObjectDB::get_instance(ObjectID(binding->object_id));
    if (object == nullptr) return v8::Intercepted::kNo;

    v8::Local<v8::Value> own;
    if (holder->GetRealNamedProperty(isolate->GetCurrentContext(), property).ToLocal(&own)) {
        info.GetReturnValue().Set(own);
        return v8::Intercepted::kYes;
    }
    std::string name = std_string(isolate, property);
    if (name == "then" || name == "toJSON") return v8::Intercepted::kNo;
    if (name == "prototype") {
        info.GetReturnValue().Set(holder->GetPrototypeV2());
        return v8::Intercepted::kYes;
    }
    if (name == "class_name") {
        info.GetReturnValue().Set(v8str(isolate, object->get_class()));
        return v8::Intercepted::kYes;
    }
    if (name == "__godot__") {
        info.GetReturnValue().Set(v8::Boolean::New(isolate, true));
        return v8::Intercepted::kYes;
    }

    bool found = false;
    v8::Local<v8::Value> value = current_engine()->get_object_property(object, StringName(name.c_str()), &found);
    if (found) {
        info.GetReturnValue().Set(value);
        return v8::Intercepted::kYes;
    }
    return v8::Intercepted::kNo;
}

v8::Intercepted V8Engine::object_setter(v8::Local<v8::Name> property, v8::Local<v8::Value> value, const v8::PropertyCallbackInfo<void> &info) {
    if (current_engine() == nullptr || !property->IsString()) return v8::Intercepted::kNo;
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Object> holder = info.Holder();
    if (holder->InternalFieldCount() < 1) return v8::Intercepted::kNo;
    auto *binding = static_cast<ObjectBinding *>(holder->GetAlignedPointerFromInternalField(0));
    if (binding == nullptr) return v8::Intercepted::kNo;
    Object *object = ObjectDB::get_instance(ObjectID(binding->object_id));
    if (object == nullptr) return v8::Intercepted::kNo;

    std::string name = std_string(isolate, property);
    if (current_engine()->set_object_property(object, StringName(name.c_str()), value)) return v8::Intercepted::kYes;
    return v8::Intercepted::kNo;
}

v8::Intercepted V8Engine::object_query(v8::Local<v8::Name> property, const v8::PropertyCallbackInfo<v8::Integer> &info) {
    if (current_engine() == nullptr || !property->IsString()) return v8::Intercepted::kNo;
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Object> holder = info.Holder();
    if (holder->InternalFieldCount() < 1) return v8::Intercepted::kNo;
    auto *binding = static_cast<ObjectBinding *>(holder->GetAlignedPointerFromInternalField(0));
    if (binding == nullptr) return v8::Intercepted::kNo;
    Object *object = ObjectDB::get_instance(ObjectID(binding->object_id));
    if (object == nullptr) return v8::Intercepted::kNo;
    std::string name = std_string(isolate, property);
    if (current_engine()->object_has_method(object, StringName(name.c_str())) ||
        current_engine()->object_has_property(object, StringName(name.c_str()))) {
        info.GetReturnValue().Set(v8::Integer::New(isolate, 0));
        return v8::Intercepted::kYes;
    }
    return v8::Intercepted::kNo;
}

void V8Engine::object_enumerator(const v8::PropertyCallbackInfo<v8::Array> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Array> names = v8::Array::New(isolate);
    info.GetReturnValue().Set(names);
}

void V8Engine::method_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (current_engine() == nullptr) return;
    v8::Isolate *isolate = info.GetIsolate();
    auto *target = static_cast<MethodTarget *>(info.Data().As<v8::External>()->Value());
    Object *object = ObjectDB::get_instance(ObjectID(target->object_id));
    if (object == nullptr) return;

    Array arguments;
    for (int index = 0; index < info.Length(); ++index) {
        arguments.push_back(current_engine()->to_variant(info[index]));
    }
    Variant result = object->callv(target->method, arguments);
    info.GetReturnValue().Set(current_engine()->to_js(result));
}

void V8Engine::class_constructor_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (current_engine() == nullptr) return;
    v8::Isolate *isolate = info.GetIsolate();
    auto *class_name = static_cast<const char *>(info.Data().As<v8::External>()->Value());
    StringName class_string(class_name);
    if (current_engine()->construct_owner_ != nullptr && current_engine()->construct_owner_->is_class(class_string)) {
        info.GetReturnValue().Set(current_engine()->wrap_object(current_engine()->construct_owner_));
        return;
    }
    if (!ClassDB::class_exists(class_string) || !ClassDB::can_instantiate(class_string)) {
        isolate->ThrowException(v8::Exception::TypeError(v8str(isolate, String("Cannot instantiate class: ") + String(class_name))));
        return;
    }
    Variant instance = ClassDB::instantiate(class_string);
    Object *object = instance;
    if (object == nullptr) return;
    info.GetReturnValue().Set(current_engine()->wrap_object(object));
}

v8::Intercepted V8Engine::global_getter(v8::Local<v8::Name> property, const v8::PropertyCallbackInfo<v8::Value> &info) {
    if (current_engine() == nullptr || !property->IsString()) return v8::Intercepted::kNo;
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    v8::Local<v8::Value> own;
    if (info.Holder()->GetRealNamedProperty(context, property).ToLocal(&own)) {
        info.GetReturnValue().Set(own);
        return v8::Intercepted::kYes;
    }
    std::string name = std_string(isolate, property);

    if (ClassDB::class_exists(StringName(name.c_str()))) {
        info.GetReturnValue().Set(current_engine()->make_class_constructor(name));
        return v8::Intercepted::kYes;
    }
    Engine *engine = Engine::get_singleton();
    if (engine != nullptr && engine->get_singleton_list().has(String(name.c_str()))) {
        Object *singleton = engine->get_singleton(StringName(name.c_str()));
        if (singleton != nullptr) {
            info.GetReturnValue().Set(current_engine()->wrap_object(singleton));
            return v8::Intercepted::kYes;
        }
    }
    return v8::Intercepted::kNo;
}

v8::Intercepted V8Engine::global_setter(v8::Local<v8::Name> property, v8::Local<v8::Value> value, const v8::PropertyCallbackInfo<void> &info) {
    if (!property->IsString()) return v8::Intercepted::kNo;
    info.Holder()->CreateDataProperty(info.GetIsolate()->GetCurrentContext(), property, value).Check();
    return v8::Intercepted::kYes;
}

v8::Local<v8::Function> V8Engine::make_class_constructor(const std::string &class_name) {
    auto found = class_constructors_.find(class_name);
    if (found != class_constructors_.end()) return found->second.Get(isolate_);
    v8::EscapableHandleScope scope(isolate_);
    v8::Local<v8::Context> ctx = this->context();
    char *name_copy = new char[class_name.size() + 1];
    std::memcpy(name_copy, class_name.data(), class_name.size());
    name_copy[class_name.size()] = '\0';
    v8::Local<v8::Function> function = v8::Function::New(
        ctx, class_constructor_callback, v8::External::New(isolate_, name_copy)).ToLocalChecked();
    function->SetName(v8str(isolate_, class_name));
    class_constructors_.emplace(class_name, v8::Global<v8::Function>(isolate_, function));

    const StringName class_string(class_name.c_str());
    v8::Local<v8::Object> prototype_obj;
    v8::Local<v8::Value> prototype_value;
    const bool has_prototype = function->Get(ctx, v8str(isolate_, "prototype")).ToLocal(&prototype_value) && prototype_value->IsObject();
    if (has_prototype) {
        prototype_obj = prototype_value.As<v8::Object>();
        prototype_obj->Set(ctx, v8str(isolate_, "__godot_class__"), v8str(isolate_, class_name)).Check();
        prototype_obj->Set(ctx, v8str(isolate_, "name"), v8str(isolate_, class_name)).Check();
        StringName parent_name = ClassDB::get_parent_class(class_string);
        if (!parent_name.is_empty()) {
            String parent_string = parent_name;
            v8::Local<v8::Function> parent_constructor = make_class_constructor(std::string(parent_string.utf8().get_data()));
            function->SetPrototype(ctx, parent_constructor).Check();
            v8::Local<v8::Value> parent_prototype;
            if (parent_constructor->Get(ctx, v8str(isolate_, "prototype")).ToLocal(&parent_prototype) && parent_prototype->IsObject()) {
                prototype_obj->SetPrototype(ctx, parent_prototype).Check();
            }
        }
    }

    // Expose class-owned integer constants and nested enum objects on both the
    // constructor (e.g. Control.SIZE_EXPAND_FILL, Control.SizeFlags.SIZE_EXPAND_FILL)
    // and non-enumerably on the prototype so singletons/instances inherit them too.
    const auto ctor_attr = static_cast<v8::PropertyAttribute>(v8::ReadOnly | v8::DontDelete);
    const auto proto_attr = static_cast<v8::PropertyAttribute>(v8::ReadOnly | v8::DontEnum | v8::DontDelete);

    PackedStringArray constants = ClassDB::class_get_integer_constant_list(class_string, true);
    for (int64_t i = 0; i < constants.size(); ++i) {
        const String const_name = constants[i];
        const int64_t val = ClassDB::class_get_integer_constant(class_string, StringName(const_name));
        v8::Local<v8::String> js_key = v8str(isolate_, const_name);
        v8::Local<v8::Number> js_val = v8::Number::New(isolate_, static_cast<double>(val));
        function->DefineOwnProperty(ctx, js_key, js_val, ctor_attr).Check();
        if (has_prototype) prototype_obj->DefineOwnProperty(ctx, js_key, js_val, proto_attr).Check();
    }

    PackedStringArray enums = ClassDB::class_get_enum_list(class_string, true);
    for (int64_t i = 0; i < enums.size(); ++i) {
        const String enum_name = enums[i];
        const StringName enum_sn(enum_name);
        v8::Local<v8::Object> enum_obj = v8::Object::New(isolate_);
        PackedStringArray members = ClassDB::class_get_enum_constants(class_string, enum_sn, true);
        for (int64_t j = 0; j < members.size(); ++j) {
            const String member_name = members[j];
            const int64_t val = ClassDB::class_get_integer_constant(class_string, StringName(member_name));
            enum_obj->DefineOwnProperty(ctx, v8str(isolate_, member_name), v8::Number::New(isolate_, static_cast<double>(val)), ctor_attr).Check();
        }
        enum_obj->SetIntegrityLevel(ctx, v8::IntegrityLevel::kFrozen).Check();
        v8::Local<v8::String> js_enum_key = v8str(isolate_, enum_name);
        function->DefineOwnProperty(ctx, js_enum_key, enum_obj, ctor_attr).Check();
        if (has_prototype) prototype_obj->DefineOwnProperty(ctx, js_enum_key, enum_obj, proto_attr).Check();
    }

    return scope.Escape(function);
}

void V8Engine::godot_signal_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (current_engine() == nullptr) return;
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();

    auto target = std::make_unique<SignalTarget>();
    if (current_engine()->construct_owner_ != nullptr) target->owner_id = static_cast<uint64_t>(current_engine()->construct_owner_->get_instance_id());
    if (info.Length() > 0 && info[0]->IsString()) target->name = std_string(isolate, info[0]);
    current_engine()->signal_targets_.push_back(std::move(target));
    const int id = static_cast<int>(current_engine()->signal_targets_.size() - 1);

    v8::Local<v8::Object> signal = v8::Object::New(isolate);
    signal->CreateDataProperty(context, v8str(isolate, "__libram_signal_id"), v8::Integer::New(isolate, id)).Check();
    auto add_method = [&](const char *name, v8::FunctionCallback callback) {
        signal->CreateDataProperty(context, v8str(isolate, name),
                                   v8::Function::New(context, callback, v8::Integer::New(isolate, id)).ToLocalChecked()).Check();
    };
    add_method("emit", signal_emit_callback);
    add_method("connect", signal_connect_callback);
    add_method("disconnect", signal_disconnect_callback);
    add_method("is_connected", signal_is_connected_callback);
    info.GetReturnValue().Set(signal);
}

namespace {
int signal_id_from_info(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (info.Data().IsEmpty() || !info.Data()->IsInt32()) return -1;
    return info.Data().As<v8::Int32>()->Value();
}
} // namespace

void V8Engine::signal_emit_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (current_engine() == nullptr) return;
    const int id = signal_id_from_info(info);
    if (id < 0 || id >= static_cast<int>(current_engine()->signal_targets_.size())) return;
    SignalTarget *target = current_engine()->signal_targets_[id].get();
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    std::vector<v8::Local<v8::Value>> args;
    args.reserve(info.Length());
    for (int index = 0; index < info.Length(); ++index) args.push_back(info[index]);

    for (v8::Global<v8::Function> &listener : target->listeners) {
        v8::Local<v8::Function> function = listener.Get(isolate);
        if (function.IsEmpty()) continue;
        v8::Local<v8::Value> return_value;
        (void)function->Call(context, info.This(), static_cast<int>(args.size()), args.data()).ToLocal(&return_value);
    }

    Object *owner = ObjectDB::get_instance(ObjectID(target->owner_id));
    if (owner != nullptr && !target->name.empty()) {
        Array signal_args;
        signal_args.push_back(StringName(target->name.c_str()));
        for (v8::Local<v8::Value> &arg : args) signal_args.push_back(current_engine()->to_variant(arg));
        owner->callv("emit_signal", signal_args);
    }
}

void V8Engine::signal_connect_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (current_engine() == nullptr) return;
    const int id = signal_id_from_info(info);
    if (id < 0 || id >= static_cast<int>(current_engine()->signal_targets_.size())) return;
    if (info.Length() < 1 || !info[0]->IsFunction()) {
        info.GetIsolate()->ThrowException(v8::Exception::TypeError(v8str(info.GetIsolate(), "Signal.connect expects a function")));
        return;
    }
    current_engine()->signal_targets_[id]->listeners.emplace_back(info.GetIsolate(), info[0].As<v8::Function>());
    info.GetReturnValue().Set(0);
}

void V8Engine::signal_disconnect_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (current_engine() == nullptr) return;
    const int id = signal_id_from_info(info);
    if (id < 0 || id >= static_cast<int>(current_engine()->signal_targets_.size())) return;
    if (info.Length() < 1) return;
    std::vector<v8::Global<v8::Function>> &listeners = current_engine()->signal_targets_[id]->listeners;
    for (size_t index = 0; index < listeners.size(); ++index) {
        if (listeners[index].Get(info.GetIsolate())->StrictEquals(info[0])) {
            listeners.erase(listeners.begin() + index);
            break;
        }
    }
}

void V8Engine::signal_is_connected_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (current_engine() == nullptr) return;
    const int id = signal_id_from_info(info);
    if (id < 0 || id >= static_cast<int>(current_engine()->signal_targets_.size())) return;
    bool connected = false;
    if (info.Length() >= 1) {
        for (v8::Global<v8::Function> &listener : current_engine()->signal_targets_[id]->listeners) {
            if (listener.Get(info.GetIsolate())->StrictEquals(info[0])) { connected = true; break; }
        }
    }
    info.GetReturnValue().Set(connected);
}

std::vector<StringName> V8Engine::bind_instance_signals(v8::Local<v8::Object> object) {
    std::vector<StringName> result;
    v8::Local<v8::Context> context = this->context();
    v8::Local<v8::Array> names = object->GetOwnPropertyNames(context).ToLocalChecked();
    for (uint32_t index = 0; index < names->Length(); ++index) {
        v8::Local<v8::Value> name_value;
        v8::Local<v8::Value> value;
        if (!names->Get(context, index).ToLocal(&name_value) || !object->Get(context, name_value).ToLocal(&value)) continue;
        if (!value->IsObject()) continue;
        v8::Local<v8::Value> id_value;
        if (!value.As<v8::Object>()->Get(context, v8str(isolate_, "__libram_signal_id")).ToLocal(&id_value) || !id_value->IsInt32()) continue;
        int id = id_value.As<v8::Int32>()->Value();
        if (id < 0 || id >= static_cast<int>(signal_targets_.size())) continue;
        SignalTarget *target = signal_targets_[id].get();
        String field_name = godot_string(isolate_, name_value);
        if (target->name.empty()) target->name = field_name.utf8().get_data();
        result.push_back(StringName(field_name));
    }
    return result;
}

void V8Engine::godot_create_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (current_engine() == nullptr || info.Length() < 1 || !info[0]->IsString()) return;
    StringName class_name(std_string(info.GetIsolate(), info[0]).c_str());
    if (!ClassDB::class_exists(class_name) || !ClassDB::can_instantiate(class_name)) {
        info.GetIsolate()->ThrowException(v8::Exception::TypeError(v8str(info.GetIsolate(), String("Unknown or abstract class: ") + String(class_name))));
        return;
    }
    Variant instance = ClassDB::instantiate(class_name);
    Object *object = instance;
    if (object != nullptr) info.GetReturnValue().Set(current_engine()->wrap_object(object));
}

void V8Engine::godot_singleton_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (current_engine() == nullptr || info.Length() < 1 || !info[0]->IsString()) return;
    StringName name(std_string(info.GetIsolate(), info[0]).c_str());
    Object *singleton = Engine::get_singleton()->get_singleton(name);
    if (singleton != nullptr) info.GetReturnValue().Set(current_engine()->wrap_object(singleton));
}

void V8Engine::godot_load_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (current_engine() == nullptr || info.Length() < 1 || !info[0]->IsString()) return;
    String path = godot_string(info.GetIsolate(), info[0]);
    Ref<Resource> resource = ResourceLoader::get_singleton()->load(path);
    if (resource.is_valid()) info.GetReturnValue().Set(current_engine()->to_js(Variant(resource)));
}

void V8Engine::godot_print_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    String line;
    for (int index = 0; index < info.Length(); ++index) {
        if (index > 0) line += " ";
        line += godot_string(isolate, info[index]);
    }
    UtilityFunctions::print(line);
}

void V8Engine::godot_push_error_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    String line;
    for (int index = 0; index < info.Length(); ++index) {
        if (index > 0) line += " ";
        line += godot_string(isolate, info[index]);
    }
    UtilityFunctions::push_error(line);
}

void V8Engine::godot_push_warning_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    String line;
    for (int index = 0; index < info.Length(); ++index) {
        if (index > 0) line += " ";
        line += godot_string(isolate, info[index]);
    }
    UtilityFunctions::push_warning(line);
}

void V8Engine::console_log_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    String line = callback_args_to_string(info.GetIsolate(), info);
    if (current_engine() != nullptr && current_engine()->debug_stack_traces_enabled()) {
        const String trace = current_engine()->current_stack_trace();
        if (!trace.is_empty()) line += String("\n") + trace;
    }
    UtilityFunctions::print(line);
}

void V8Engine::console_warn_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    String line = callback_args_to_string(info.GetIsolate(), info);
    if (current_engine() != nullptr && current_engine()->debug_stack_traces_enabled()) {
        const String trace = current_engine()->current_stack_trace();
        if (!trace.is_empty()) line += String("\n") + trace;
    }
    UtilityFunctions::push_warning(line);
}

void V8Engine::console_error_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    String line = callback_args_to_string(info.GetIsolate(), info);
    if (current_engine() != nullptr && current_engine()->debug_stack_traces_enabled()) {
        const String trace = current_engine()->current_stack_trace();
        if (!trace.is_empty()) line += String("\n") + trace;
    }
    UtilityFunctions::push_error(line);
}

void V8Engine::value_constructor_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    v8::Isolate *isolate = info.GetIsolate();
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    const char *type = static_cast<const char *>(info.Data().As<v8::External>()->Value());
    auto number_at = [&](int index, double fallback) -> double {
        return index < info.Length() && info[index]->IsNumber() ? info[index].As<v8::Number>()->Value() : fallback;
    };
    v8::Local<v8::Object> result;
    if (std::strcmp(type, "Vector2") == 0) {
        result = make_plain_object(context, type, {{"x", number_at(0, 0)}, {"y", number_at(1, 0)}});
    } else if (std::strcmp(type, "Vector2i") == 0) {
        result = make_plain_object(context, type, {{"x", number_at(0, 0)}, {"y", number_at(1, 0)}});
    } else if (std::strcmp(type, "Vector3") == 0) {
        result = make_plain_object(context, type, {{"x", number_at(0, 0)}, {"y", number_at(1, 0)}, {"z", number_at(2, 0)}});
    } else if (std::strcmp(type, "Vector3i") == 0) {
        result = make_plain_object(context, type, {{"x", number_at(0, 0)}, {"y", number_at(1, 0)}, {"z", number_at(2, 0)}});
    } else if (std::strcmp(type, "Vector4") == 0) {
        result = make_plain_object(context, type, {{"x", number_at(0, 0)}, {"y", number_at(1, 0)}, {"z", number_at(2, 0)}, {"w", number_at(3, 0)}});
    } else if (std::strcmp(type, "Vector4i") == 0) {
        result = make_plain_object(context, type, {{"x", number_at(0, 0)}, {"y", number_at(1, 0)}, {"z", number_at(2, 0)}, {"w", number_at(3, 0)}});
    } else if (std::strcmp(type, "Color") == 0) {
        result = make_plain_object(context, type, {{"r", number_at(0, 0)}, {"g", number_at(1, 0)}, {"b", number_at(2, 0)}, {"a", number_at(3, 1)}});
    } else if (std::strcmp(type, "Rect2") == 0) {
        result = make_plain_object(context, type, {{"x", number_at(0, 0)}, {"y", number_at(1, 0)}, {"w", number_at(2, 0)}, {"h", number_at(3, 0)}});
    } else if (std::strcmp(type, "Quaternion") == 0) {
        result = make_plain_object(context, type, {{"x", number_at(0, 0)}, {"y", number_at(1, 0)}, {"z", number_at(2, 0)}, {"w", number_at(3, 1)}});
    }
    if (!result.IsEmpty()) info.GetReturnValue().Set(result);
}

v8::Local<v8::Value> V8Engine::to_js(const Variant &value) {
    v8::Local<v8::Context> context = this->context();
    switch (value.get_type()) {
        case Variant::NIL:
            return v8::Null(isolate_);
        case Variant::BOOL:
            return v8::Boolean::New(isolate_, static_cast<bool>(value));
        case Variant::INT:
            return v8::Number::New(isolate_, static_cast<double>(static_cast<int64_t>(value)));
        case Variant::FLOAT:
            return v8::Number::New(isolate_, static_cast<double>(value));
        case Variant::STRING:
            return v8str(isolate_, String(value));
        case Variant::STRING_NAME:
            return v8str(isolate_, String(StringName(value)));
        case Variant::NODE_PATH:
            return v8str(isolate_, String(NodePath(value)));
        case Variant::VECTOR2: {
            Vector2 vector = value;
            return make_plain_object(context, "Vector2", {{"x", vector.x}, {"y", vector.y}});
        }
        case Variant::VECTOR2I: {
            Vector2i vector = value;
            return make_plain_object(context, "Vector2i", {{"x", static_cast<double>(vector.x)}, {"y", static_cast<double>(vector.y)}});
        }
        case Variant::VECTOR3: {
            Vector3 vector = value;
            return make_plain_object(context, "Vector3", {{"x", vector.x}, {"y", vector.y}, {"z", vector.z}});
        }
        case Variant::VECTOR3I: {
            Vector3i vector = value;
            return make_plain_object(context, "Vector3i", {{"x", static_cast<double>(vector.x)}, {"y", static_cast<double>(vector.y)}, {"z", static_cast<double>(vector.z)}});
        }
        case Variant::VECTOR4: {
            Vector4 vector = value;
            return make_plain_object(context, "Vector4", {{"x", vector.x}, {"y", vector.y}, {"z", vector.z}, {"w", vector.w}});
        }
        case Variant::VECTOR4I: {
            Vector4i vector = value;
            return make_plain_object(context, "Vector4i", {{"x", static_cast<double>(vector.x)}, {"y", static_cast<double>(vector.y)}, {"z", static_cast<double>(vector.z)}, {"w", static_cast<double>(vector.w)}});
        }
        case Variant::COLOR: {
            Color color = value;
            return make_plain_object(context, "Color", {{"r", color.r}, {"g", color.g}, {"b", color.b}, {"a", color.a}});
        }
        case Variant::RECT2: {
            Rect2 rect = value;
            return make_plain_object(context, "Rect2", {{"x", rect.position.x}, {"y", rect.position.y}, {"w", rect.size.x}, {"h", rect.size.y}});
        }
        case Variant::RECT2I: {
            Rect2i rect = value;
            return make_plain_object(context, "Rect2i", {{"x", static_cast<double>(rect.position.x)}, {"y", static_cast<double>(rect.position.y)}, {"w", static_cast<double>(rect.size.x)}, {"h", static_cast<double>(rect.size.y)}});
        }
        case Variant::QUATERNION: {
            Quaternion quaternion = value;
            return make_plain_object(context, "Quaternion", {{"x", quaternion.x}, {"y", quaternion.y}, {"z", quaternion.z}, {"w", quaternion.w}});
        }
        case Variant::ARRAY: {
            Array array = value;
            v8::Local<v8::Array> result = v8::Array::New(isolate_, array.size());
            for (int64_t index = 0; index < array.size(); ++index) {
                result->Set(context, static_cast<uint32_t>(index), to_js(array[index])).Check();
            }
            return result;
        }
        case Variant::DICTIONARY: {
            Dictionary dictionary = value;
            v8::Local<v8::Object> result = v8::Object::New(isolate_);
            Array keys = dictionary.keys();
            for (int64_t index = 0; index < keys.size(); ++index) {
                String key = keys[index];
                result->Set(context, v8str(isolate_, key), to_js(dictionary[keys[index]])).Check();
            }
            return result;
        }
        case Variant::PACKED_BYTE_ARRAY: {
            PackedByteArray array = value;
            v8::Local<v8::Array> result = v8::Array::New(isolate_, array.size());
            for (int64_t index = 0; index < array.size(); ++index) result->Set(context, static_cast<uint32_t>(index), v8::Number::New(isolate_, array[index])).Check();
            return result;
        }
        case Variant::PACKED_INT32_ARRAY: {
            PackedInt32Array array = value;
            v8::Local<v8::Array> result = v8::Array::New(isolate_, array.size());
            for (int64_t index = 0; index < array.size(); ++index) result->Set(context, static_cast<uint32_t>(index), v8::Number::New(isolate_, array[index])).Check();
            return result;
        }
        case Variant::PACKED_INT64_ARRAY: {
            PackedInt64Array array = value;
            v8::Local<v8::Array> result = v8::Array::New(isolate_, array.size());
            for (int64_t index = 0; index < array.size(); ++index) result->Set(context, static_cast<uint32_t>(index), v8::Number::New(isolate_, static_cast<double>(array[index]))).Check();
            return result;
        }
        case Variant::PACKED_FLOAT32_ARRAY: {
            PackedFloat32Array array = value;
            v8::Local<v8::Array> result = v8::Array::New(isolate_, array.size());
            for (int64_t index = 0; index < array.size(); ++index) result->Set(context, static_cast<uint32_t>(index), v8::Number::New(isolate_, array[index])).Check();
            return result;
        }
        case Variant::PACKED_FLOAT64_ARRAY: {
            PackedFloat64Array array = value;
            v8::Local<v8::Array> result = v8::Array::New(isolate_, array.size());
            for (int64_t index = 0; index < array.size(); ++index) result->Set(context, static_cast<uint32_t>(index), v8::Number::New(isolate_, array[index])).Check();
            return result;
        }
        case Variant::PACKED_STRING_ARRAY: {
            PackedStringArray array = value;
            v8::Local<v8::Array> result = v8::Array::New(isolate_, array.size());
            for (int64_t index = 0; index < array.size(); ++index) result->Set(context, static_cast<uint32_t>(index), v8str(isolate_, array[index])).Check();
            return result;
        }
        case Variant::PACKED_VECTOR2_ARRAY: {
            PackedVector2Array array = value;
            v8::Local<v8::Array> result = v8::Array::New(isolate_, array.size());
            for (int64_t index = 0; index < array.size(); ++index) result->Set(context, static_cast<uint32_t>(index), to_js(Variant(array[index]))).Check();
            return result;
        }
        case Variant::PACKED_VECTOR3_ARRAY: {
            PackedVector3Array array = value;
            v8::Local<v8::Array> result = v8::Array::New(isolate_, array.size());
            for (int64_t index = 0; index < array.size(); ++index) result->Set(context, static_cast<uint32_t>(index), to_js(Variant(array[index]))).Check();
            return result;
        }
        case Variant::OBJECT: {
            Object *object = value;
            if (object == nullptr) return v8::Null(isolate_);
            v8::Local<v8::Object> wrapped = wrap_object(object);
            return wrapped.IsEmpty() ? v8::Null(isolate_).As<v8::Value>() : wrapped.As<v8::Value>();
        }
        default:
            return v8str(isolate_, UtilityFunctions::var_to_str(value));
    }
}

godot::Variant V8Engine::to_variant(v8::Local<v8::Value> value) {
    v8::HandleScope scope(isolate_);
    if (value.IsEmpty() || value->IsNull() || value->IsUndefined()) return Variant();
    if (value->IsBoolean()) return Variant(value->BooleanValue(isolate_));
    if (value->IsNumber()) {
        double number = value.As<v8::Number>()->Value();
        if (number == static_cast<int64_t>(number) && number >= static_cast<double>(INT64_MIN) && number <= static_cast<double>(INT64_MAX)) {
            return Variant(static_cast<int64_t>(number));
        }
        return Variant(number);
    }
    if (value->IsBigInt()) {
        v8::Local<v8::BigInt> bigint = value.As<v8::BigInt>();
        bool lossless = false;
        int64_t number = bigint->Int64Value(&lossless);
        return Variant(number);
    }
    if (value->IsString()) return Variant(godot_string(isolate_, value));
    if (value->IsArray()) {
        v8::Local<v8::Array> array = value.As<v8::Array>();
        Array result;
        v8::Local<v8::Context> context = this->context();
        for (uint32_t index = 0; index < array->Length(); ++index) {
            v8::Local<v8::Value> item;
            if (array->Get(context, index).ToLocal(&item)) result.push_back(to_variant(item));
        }
        return result;
    }
    if (value->IsFunction()) {
        return Variant(Callable(memnew(JSCallable(isolate_, value.As<v8::Function>()))));
    }
    if (value->IsObject()) {
        v8::Local<v8::Object> object = value.As<v8::Object>();
        v8::Local<v8::Context> context = this->context();

        if (Object *wrapped = unwrap_object(object)) return Variant(wrapped);

        v8::Local<v8::Value> type_value;
        if (object->Get(context, v8str(isolate_, "__godot_type")).ToLocal(&type_value) && type_value->IsString()) {
            std::string type = std_string(isolate_, type_value);
            auto number = [&](const char *name, double fallback) {
                double result = fallback;
                get_number_property(context, object, name, &result);
                return result;
            };
            if (type == "Vector2") return Variant(Vector2(number("x", 0), number("y", 0)));
            if (type == "Vector2i") return Variant(Vector2i(static_cast<int32_t>(number("x", 0)), static_cast<int32_t>(number("y", 0))));
            if (type == "Vector3") return Variant(Vector3(number("x", 0), number("y", 0), number("z", 0)));
            if (type == "Vector3i") return Variant(Vector3i(static_cast<int32_t>(number("x", 0)), static_cast<int32_t>(number("y", 0)), static_cast<int32_t>(number("z", 0))));
            if (type == "Vector4") return Variant(Vector4(number("x", 0), number("y", 0), number("z", 0), number("w", 0)));
            if (type == "Vector4i") return Variant(Vector4i(static_cast<int32_t>(number("x", 0)), static_cast<int32_t>(number("y", 0)), static_cast<int32_t>(number("z", 0)), static_cast<int32_t>(number("w", 0))));
            if (type == "Color") return Variant(Color(number("r", 0), number("g", 0), number("b", 0), number("a", 1)));
            if (type == "Rect2") return Variant(Rect2(number("x", 0), number("y", 0), number("w", 0), number("h", 0)));
            if (type == "Rect2i") return Variant(Rect2i(static_cast<int32_t>(number("x", 0)), static_cast<int32_t>(number("y", 0)), static_cast<int32_t>(number("w", 0)), static_cast<int32_t>(number("h", 0))));
            if (type == "Quaternion") return Variant(Quaternion(number("x", 0), number("y", 0), number("z", 0), number("w", 1)));
        }

        Dictionary dictionary;
        v8::Local<v8::Array> keys;
        if (object->GetOwnPropertyNames(context).ToLocal(&keys)) {
            for (uint32_t index = 0; index < keys->Length(); ++index) {
                v8::Local<v8::Value> key;
                v8::Local<v8::Value> item;
                if (!keys->Get(context, index).ToLocal(&key)) continue;
                if (!object->Get(context, key).ToLocal(&item)) continue;
                dictionary[godot_string(isolate_, key)] = to_variant(item);
            }
        }
        return dictionary;
    }
    return Variant();
}

godot::Variant V8Engine::eval(const String &code, const String &source_name) {
    v8::HandleScope scope(isolate_);
    v8::Context::Scope context_scope(context());
    v8::TryCatch try_catch(isolate_);
    std::string code_utf8 = code.utf8().get_data();
    std::string rewritten = rewrite_unicode_property_escapes(code_utf8);
    v8::Local<v8::String> source = v8str(isolate_, rewritten);
    v8::ScriptOrigin origin(v8str(isolate_, source_name));
    v8::ScriptCompiler::Source script_source(source, origin);
    v8::Local<v8::Script> script;
    if (!v8::ScriptCompiler::Compile(context(), &script_source, v8::ScriptCompiler::kNoCompileOptions).ToLocal(&script)) {
        report_exception(try_catch, source_name);
        return Variant();
    }
    v8::Local<v8::Value> result;
    if (!script->Run(context()).ToLocal(&result)) {
        report_exception(try_catch, source_name);
        return Variant();
    }
    return to_variant(result);
}

void V8Engine::ensure_godot_export_names() {
    if (!godot_export_names_.empty()) return;
    std::unordered_set<std::string> seen;
    auto add = [&](const String &name) {
        std::string key = name.utf8().get_data();
        if (key.empty() || !seen.insert(key).second) return;
        godot_export_names_.push_back(key);
    };
    PackedStringArray classes = ClassDB::get_class_list();
    for (int64_t index = 0; index < classes.size(); ++index) add(classes[index]);
    PackedStringArray singletons = Engine::get_singleton()->get_singleton_list();
    for (int64_t index = 0; index < singletons.size(); ++index) add(singletons[index]);
    for (const char *name : {"Vector2", "Vector2i", "Vector3", "Vector3i", "Vector4", "Vector4i", "Color", "Rect2", "Quaternion", "create", "load", "print", "push_error", "push_warning", "singleton", "signal", "tool", "bind", "Bind", "Export", "exportProperty"}) {
        add(String(name));
    }
    for (std::size_t i = 0; i < embedded::kGlobalEnumCount; ++i) {
        const auto &entry = embedded::kGlobalEnums[i];
        std::string full_name(entry.enum_name);
        const size_t dot = full_name.find('.');
        add(String((dot != std::string::npos ? full_name.substr(0, dot) : full_name).c_str()));
        add(String(entry.value_name));
    }
    add(String("default"));
    add(String("godot"));
}

v8::Local<v8::Module> V8Engine::get_godot_module(v8::Local<v8::Context> context) {
    if (!godot_module_.IsEmpty()) return godot_module_.Get(isolate_);
    ensure_godot_export_names();
    std::vector<v8::Local<v8::String>> names;
    names.reserve(godot_export_names_.size());
    for (const std::string &name : godot_export_names_) names.push_back(v8str(isolate_, name));
    v8::MemorySpan<const v8::Local<v8::String>> span(names.data(), names.size());
    v8::Local<v8::Module> module = v8::Module::CreateSyntheticModule(
        isolate_, v8str(isolate_, "godot"), span, synthetic_godot_evaluation);
    godot_module_.Reset(isolate_, module);
    return module;
}

v8::MaybeLocal<v8::Value> V8Engine::synthetic_godot_evaluation(v8::Local<v8::Context> context, v8::Local<v8::Module> module) {
    V8Engine *engine = current_engine();
    if (engine == nullptr) return v8::MaybeLocal<v8::Value>();
    v8::Isolate *isolate = context->GetIsolate();
    PackedStringArray singletons = Engine::get_singleton()->get_singleton_list();
    for (const std::string &name : engine->godot_export_names_) {
        v8::Local<v8::Value> value;
        if (name == "default" || name == "godot") {
            value = engine->godot_global_.Get(isolate);
        } else if (singletons.has(String(name.c_str()))) {
            value = engine->wrap_object(Engine::get_singleton()->get_singleton(StringName(name.c_str())));
        } else if (ClassDB::class_exists(StringName(name.c_str()))) {
            value = engine->make_class_constructor(name);
        } else {
            v8::Local<v8::Value> member;
            if (!engine->godot_global_.Get(isolate)->Get(context, v8str(isolate, name)).ToLocal(&member)) member = v8::Undefined(isolate);
            value = member;
        }
        if (module->SetSyntheticModuleExport(isolate, v8str(isolate, name), value).IsNothing()) return v8::MaybeLocal<v8::Value>();
    }
    return v8::True(isolate);
}

v8::MaybeLocal<v8::Module> V8Engine::resolve_module_callback(v8::Local<v8::Context> context, v8::Local<v8::String> specifier,
                                                                  v8::Local<v8::FixedArray> import_attributes, v8::Local<v8::Module> referrer) {
    v8::Isolate *isolate = context->GetIsolate();
    V8Engine *engine = current_engine();
    if (engine == nullptr) {
        isolate->ThrowException(v8::Exception::Error(v8str(isolate, "Libram: the JavaScript runtime is not available")));
        return v8::MaybeLocal<v8::Module>();
    }
    std::string referrer_key;
    if (!engine->find_module_path(referrer, &referrer_key)) {
        isolate->ThrowException(v8::Exception::Error(v8str(isolate, "Libram: cannot resolve an import from an unknown module")));
        return v8::MaybeLocal<v8::Module>();
    }
    String referrer_path = String(referrer_key.c_str());
    String requested = from_v8_string(isolate, specifier);
    if (requested == "godot") return engine->get_godot_module(context);
    String resolved = engine->resolve_specifier(referrer_path, requested);
    if (resolved.is_empty()) {
        isolate->ThrowException(v8::Exception::Error(
            v8str(isolate, String("Libram: cannot resolve import \"") + requested + String("\" from ") + referrer_path)));
        return v8::MaybeLocal<v8::Module>();
    }
    std::string resolved_key = resolved.utf8().get_data();
    auto cached = engine->module_cache_.find(resolved_key);
    if (cached == engine->module_cache_.end() || cached->second.IsEmpty()) {
        isolate->ThrowException(v8::Exception::Error(
            v8str(isolate, String("Libram: module was not precompiled: ") + resolved)));
        return v8::MaybeLocal<v8::Module>();
    }
    return cached->second.Get(isolate);
}

void V8Engine::host_initialize_import_meta_object_callback(v8::Local<v8::Context> context, v8::Local<v8::Module> module, v8::Local<v8::Object> meta) {
    V8Engine *engine = current_engine();
    if (engine == nullptr) return;
    v8::Isolate *isolate = context->GetIsolate();
    std::string module_key;
    String path;
    if (engine->find_module_path(module, &module_key)) {
        path = String(module_key.c_str());
    }
    meta->Set(context, v8str(isolate, "url"), v8str(isolate, path)).Check();

    if (V8Engine::is_hot_reload_enabled()) {
        v8::Local<v8::Object> hot = v8::Object::New(isolate);
        v8::Local<v8::Function> accept;
        if (v8::Function::New(context, hmr_accept_callback, v8str(isolate, path)).ToLocal(&accept)) {
            hot->Set(context, v8str(isolate, "accept"), accept).Check();
        }
        meta->Set(context, v8str(isolate, "hot"), hot).Check();
    }
}

void V8Engine::hmr_accept_callback(const v8::FunctionCallbackInfo<v8::Value> &info) {
    if (info.Length() < 1 || !info[0]->IsFunction()) return;
    V8Engine *engine = current_engine();
    if (engine == nullptr) return;
    const String path = godot_string(info.GetIsolate(), info.Data());
    engine->hmr_accept_callbacks_[path.utf8().get_data()] = v8::Global<v8::Function>(info.GetIsolate(), info[0].As<v8::Function>());
}

bool V8Engine::hmr_reload_module(const String &path) {
    const std::string key = path.utf8().get_data();
    auto found = hmr_accept_callbacks_.find(key);
    if (found == hmr_accept_callbacks_.end()) return false;
    v8::Global<v8::Function> callback = std::move(found->second);
    hmr_accept_callbacks_.erase(found);

    String source;
    bool precompiled = false;
    if (!read_module_source_or_precompiled(path, &source, &precompiled) || source.is_empty()) {
        hmr_accept_callbacks_[key] = std::move(callback);
        return true;
    }
    String error;
    v8::Global<v8::Object> namespace_object = compile_module(source, path, &error, precompiled);
    if (namespace_object.IsEmpty()) {
        UtilityFunctions::push_error("Libram: hot reload failed for ", path, ": ", error);
        hmr_accept_callbacks_[key] = std::move(callback);
        return true;
    }

    v8::HandleScope scope(isolate_);
    v8::Context::Scope context_scope(context());
    v8::Local<v8::Value> arguments[1] = {namespace_object.Get(isolate_)};
    v8::TryCatch try_catch(isolate_);
    v8::Local<v8::Value> result;
    if (!callback.Get(isolate_)->Call(context(), v8::Undefined(isolate_), 1, arguments).ToLocal(&result)) {
        UtilityFunctions::push_error("Libram: hot reload failed for ", path, ": ", exception_to_string(try_catch));
    }
    return true;
}

v8::MaybeLocal<v8::Promise> V8Engine::host_import_module_dynamically_callback(
    v8::Local<v8::Context> context, v8::Local<v8::Data> host_defined_options,
    v8::Local<v8::Value> resource_name, v8::Local<v8::String> specifier,
    v8::Local<v8::FixedArray> import_attributes) {
    V8Engine *engine = current_engine();
    v8::Isolate *isolate = context->GetIsolate();
    v8::Local<v8::Promise::Resolver> resolver;
    if (!v8::Promise::Resolver::New(context).ToLocal(&resolver)) return v8::MaybeLocal<v8::Promise>();
    v8::Local<v8::Promise> promise = resolver->GetPromise();

    if (engine == nullptr) {
        resolver->Reject(context, v8::Exception::Error(v8str(isolate, "Libram: the JavaScript runtime is not available"))).Check();
        return promise;
    }

    String requested = from_v8_string(isolate, specifier);
    String referrer_path;
    if (resource_name->IsString()) referrer_path = godot_string(isolate, resource_name);

    if (requested == "godot") {
        v8::Local<v8::Module> godot_module = engine->get_godot_module(context);
        resolver->Resolve(context, godot_module->GetModuleNamespace()).Check();
        return promise;
    }

    String resolved = engine->resolve_specifier(referrer_path, requested);
    if (resolved.is_empty()) {
        resolver->Reject(context, v8::Exception::Error(v8str(isolate, String("Libram: cannot resolve import \"") + requested + String("\" from ") + referrer_path))).Check();
        return promise;
    }
    String source;
    bool precompiled = false;
    if (!read_module_source_or_precompiled(resolved, &source, &precompiled)) {
        resolver->Reject(context, v8::Exception::Error(v8str(isolate, String("Libram: imported module not found: ") + resolved))).Check();
        return promise;
    }

    String error;
    v8::Global<v8::Object> namespace_object = engine->compile_module(source, resolved, &error, precompiled);
    if (namespace_object.IsEmpty()) {
        resolver->Reject(context, v8::Exception::Error(v8str(isolate, error.is_empty() ? String("Libram: failed to evaluate module") : error))).Check();
        return promise;
    }
    resolver->Resolve(context, namespace_object.Get(isolate)).Check();
    return promise;
}

String V8Engine::resolve_specifier(const String &referrer_path, const String &specifier) const {
    String spec = specifier.strip_edges();
    if (spec == "__svelte-compiler__" || spec == "__svelte-renderer__" || spec == "__svelte-internal__") return spec;
    if (spec.begins_with("svelte/internal/")) return String("__svelte-internal__");
    if (spec.begins_with("res://") || spec.begins_with("user://")) return spec.simplify_path();
    if (spec.begins_with("./") || spec.begins_with("../")) {
        String base = referrer_path.get_base_dir();
        if (base.is_empty()) return String();
        return base.path_join(spec).simplify_path();
    }

    // Explicit project-level import aliases: libram/module_aliases is a
    // Dictionary of "specifier" -> "res://path" entries. Keys ending in "*"
    // are prefix aliases; a "*" in the target is replaced by the suffix.
    Variant aliases_setting = ProjectSettings::get_singleton()->get_setting("libram/module_aliases", Variant());
    if (aliases_setting.get_type() == Variant::DICTIONARY) {
        const Dictionary aliases = aliases_setting;
        if (aliases.has(spec)) {
            const Variant target = aliases[spec];
            if (target.get_type() == Variant::STRING) return String(target).simplify_path();
        }
        Array keys = aliases.keys();
        int best_prefix_length = -1;
        String best_target;
        for (int64_t index = 0; index < keys.size(); ++index) {
            String key = keys[index];
            if (!key.ends_with("*")) continue;
            String prefix = key.substr(0, key.length() - 1);
            if (spec.begins_with(prefix) && prefix.length() > best_prefix_length) {
                best_prefix_length = prefix.length();
                best_target = aliases[keys[index]];
            }
        }
        if (best_prefix_length >= 0) {
            String suffix = spec.substr(best_prefix_length);
            String target = best_target.replace("*", suffix);
            return target.simplify_path();
        }
    }

    return String();
}

void V8Engine::cache_module_entry(const std::string &key, v8::Local<v8::Module> module) {
    auto existing = module_cache_.find(key);
    if (existing != module_cache_.end()) {
        if (isolate_ != nullptr && !existing->second.IsEmpty()) {
            v8::HandleScope scope(isolate_);
            const int old_hash = existing->second.Get(isolate_)->GetIdentityHash();
            auto range = module_identity_paths_.equal_range(old_hash);
            for (auto it = range.first; it != range.second;) {
                if (it->second == key) it = module_identity_paths_.erase(it);
                else ++it;
            }
        }
        existing->second.Reset();
    }
    module_cache_[key].Reset(isolate_, module);
    module_identity_paths_.emplace(module->GetIdentityHash(), key);
}

bool V8Engine::find_module_path(v8::Local<v8::Module> module, std::string *out_path) const {
    if (module.IsEmpty()) return false;
    auto range = module_identity_paths_.equal_range(module->GetIdentityHash());
    for (auto it = range.first; it != range.second; ++it) {
        auto cached = module_cache_.find(it->second);
        if (cached != module_cache_.end() && !cached->second.IsEmpty() && cached->second == module) {
            if (out_path != nullptr) *out_path = it->second;
            return true;
        }
    }
    return false;
}

v8::MaybeLocal<v8::Module> V8Engine::compile_single_module(const String &code, const String &path, String *error, bool precompiled) {
    v8::Isolate *isolate = isolate_;
    v8::EscapableHandleScope scope(isolate);
    std::string key = path.utf8().get_data();

    String effective_code = code;
    if (!precompiled && path.ends_with(".svelte")) {
        String compiled_svelte;
        String svelte_error;
        if (!compile_svelte(effective_code, path, &compiled_svelte, &svelte_error, V8Engine::is_hot_reload_enabled())) {
            if (error != nullptr) *error = svelte_error.is_empty() ? String("Svelte compile failed") : svelte_error;
            return v8::MaybeLocal<v8::Module>();
        }
        effective_code = compiled_svelte;
    } else if (is_typescript_path(path)) {
        String javascript;
        String source_map;
        String transform_error;
        if (!transpile_typescript(path, code, &javascript, &source_map, &transform_error)) {
            if (error != nullptr) *error = transform_error.is_empty() ? String("TypeScript transform failed") : transform_error;
            return v8::MaybeLocal<v8::Module>();
        }
        effective_code = javascript;
        source_maps_[key] = source_map.utf8().get_data();
    }

    // Keep the modification time even if compilation fails, so a broken file
    // is not retried every frame. The next save changes the timestamp again.
    if ((path.begins_with("res://") || path.begins_with("user://")) && FileAccess::file_exists(path)) {
        const uint64_t mtime = FileAccess::get_modified_time(path);
        if (mtime != 0) module_mtimes_[key] = mtime;
        const String hash = FileAccess::get_md5(path);
        if (!hash.is_empty()) module_hashes_[key] = hash.utf8().get_data();
    }

    v8::TryCatch try_catch(isolate);
    std::string effective_utf8 = effective_code.utf8().get_data();
    std::string rewritten = rewrite_unicode_property_escapes(effective_utf8);
    v8::Local<v8::String> source = v8str(isolate, rewritten);
    v8::ScriptOrigin origin(v8str(isolate, path), 0, 0, false, -1, v8::Local<v8::Value>(), false, false, true);
    v8::ScriptCompiler::Source script_source(source, origin);
    v8::Local<v8::Module> module;
    if (!v8::ScriptCompiler::CompileModule(isolate, &script_source).ToLocal(&module)) {
        if (error != nullptr) *error = try_catch.HasCaught() ? exception_to_string(try_catch) : String("Failed to compile ") + path;
        return v8::MaybeLocal<v8::Module>();
    }
    cache_module_entry(key, module);
    return scope.Escape(module);
}

v8::MaybeLocal<v8::Module> V8Engine::compile_module_internal(const String &code, const String &path, String *error, bool precompiled) {
    v8::Local<v8::Context> local_context = context();
    v8::Isolate *isolate = isolate_;
    std::string key = path.utf8().get_data();
    auto cached = module_cache_.find(key);
    if (cached != module_cache_.end() && !cached->second.IsEmpty()) return cached->second.Get(isolate);

    std::vector<std::string> newly_compiled;
    std::deque<std::string> worklist;
    std::unordered_set<std::string> visited;

    auto rollback = [&]() {
        for (const std::string &compiled_key : newly_compiled) {
            erase_module_cache_entry(compiled_key);
        }
    };

    v8::Local<v8::Module> root_module;
    if (!compile_single_module(code, path, error, precompiled).ToLocal(&root_module)) {
        return v8::MaybeLocal<v8::Module>();
    }
    newly_compiled.push_back(key);
    visited.insert(key);
    worklist.push_back(key);

    // Phase 1: compile the entire reachable dependency graph iteratively
    // before calling InstantiateModule, avoiding re-entrant JS execution
    // (e.g. Svelte compiler) and nested InstantiateModule calls.
    while (!worklist.empty()) {
        const std::string current_key = std::move(worklist.front());
        worklist.pop_front();

        v8::HandleScope inner_scope(isolate);
        auto current_it = module_cache_.find(current_key);
        if (current_it == module_cache_.end() || current_it->second.IsEmpty()) continue;
        v8::Local<v8::Module> current_module = current_it->second.Get(isolate);
        String current_path(current_key.c_str());

        v8::Local<v8::FixedArray> requests = current_module->GetModuleRequests();
        const int request_count = requests->Length();
        for (int i = 0; i < request_count; ++i) {
            v8::Local<v8::ModuleRequest> request = requests->Get(local_context, i).As<v8::ModuleRequest>();
            String requested = from_v8_string(isolate, request->GetSpecifier());
            if (requested == "godot") {
                get_godot_module(local_context);
                continue;
            }
            String resolved = resolve_specifier(current_path, requested);
            if (resolved.is_empty()) {
                if (error != nullptr) {
                    *error = String("Libram: cannot resolve import \"") + requested + String("\" from ") + current_path;
                }
                rollback();
                return v8::MaybeLocal<v8::Module>();
            }
            std::string resolved_key = resolved.utf8().get_data();
            record_module_dependency(current_key, resolved_key);
            auto dep_cached = module_cache_.find(resolved_key);
            if (dep_cached != module_cache_.end() && !dep_cached->second.IsEmpty()) continue;

            String dep_source;
            bool dep_precompiled = false;
            if (!read_module_source_or_precompiled(resolved, &dep_source, &dep_precompiled)) {
                if (error != nullptr) {
                    *error = String("Libram: imported module not found: ") + resolved;
                }
                rollback();
                return v8::MaybeLocal<v8::Module>();
            }
            String dep_error;
            if (compile_single_module(dep_source, resolved, &dep_error, dep_precompiled).IsEmpty()) {
                if (error != nullptr) {
                    *error = dep_error.is_empty() ? String("Libram: failed to compile ") + resolved : dep_error;
                }
                rollback();
                return v8::MaybeLocal<v8::Module>();
            }
            newly_compiled.push_back(resolved_key);
            if (visited.insert(resolved_key).second) worklist.push_back(resolved_key);
        }
    }

    // Phase 2: instantiate the root module once; resolve_module_callback
    // performs pure cache lookups.
    v8::TryCatch try_catch(isolate);
    v8::Maybe<bool> instantiated = root_module->InstantiateModule(local_context, resolve_module_callback);
    if (instantiated.IsNothing() || !instantiated.FromJust()) {
        if (error != nullptr) *error = try_catch.HasCaught() ? exception_to_string(try_catch) : String("Failed to instantiate ") + path;
        rollback();
        return v8::MaybeLocal<v8::Module>();
    }
    return root_module;
}

void V8Engine::record_module_dependency(const std::string &referrer, const std::string &imported) {
    if (referrer.empty() || imported.empty() || referrer == imported) return;
    std::vector<std::string> &dependencies = module_dependencies_[referrer];
    if (std::find(dependencies.begin(), dependencies.end(), imported) == dependencies.end()) dependencies.push_back(imported);
    std::vector<std::string> &dependents = module_dependents_[imported];
    if (std::find(dependents.begin(), dependents.end(), referrer) == dependents.end()) dependents.push_back(referrer);
}

void V8Engine::erase_module_cache_entry(const std::string &key) {
    auto cached = module_cache_.find(key);
    if (cached != module_cache_.end()) {
        if (isolate_ != nullptr && !cached->second.IsEmpty()) {
            v8::HandleScope scope(isolate_);
            const int hash = cached->second.Get(isolate_)->GetIdentityHash();
            auto range = module_identity_paths_.equal_range(hash);
            for (auto it = range.first; it != range.second;) {
                if (it->second == key) it = module_identity_paths_.erase(it);
                else ++it;
            }
        }
        cached->second.Reset();
        module_cache_.erase(cached);
    }
    // Remove incoming dependency edges (parents that import this module).
    auto dependents_it = module_dependents_.find(key);
    if (dependents_it != module_dependents_.end()) {
        for (const std::string &parent : dependents_it->second) {
            auto dependencies_it = module_dependencies_.find(parent);
            if (dependencies_it == module_dependencies_.end()) continue;
            std::vector<std::string> &dependencies = dependencies_it->second;
            dependencies.erase(std::remove(dependencies.begin(), dependencies.end(), key), dependencies.end());
            if (dependencies.empty()) module_dependencies_.erase(dependencies_it);
        }
        module_dependents_.erase(dependents_it);
    }
    // Remove outgoing dependency edges (modules this one imports).
    auto dependencies_it = module_dependencies_.find(key);
    if (dependencies_it != module_dependencies_.end()) {
        for (const std::string &child : dependencies_it->second) {
            auto child_dependents_it = module_dependents_.find(child);
            if (child_dependents_it == module_dependents_.end()) continue;
            std::vector<std::string> &dependents = child_dependents_it->second;
            dependents.erase(std::remove(dependents.begin(), dependents.end(), key), dependents.end());
            if (dependents.empty()) module_dependents_.erase(child_dependents_it);
        }
        module_dependencies_.erase(dependencies_it);
    }
    module_mtimes_.erase(key);
    module_hashes_.erase(key);
    source_maps_.erase(key);
}

std::vector<String> V8Engine::invalidate_module(const String &path) {
    const std::string root = path.utf8().get_data();
    std::unordered_set<std::string> invalidated;
    std::vector<std::string> stack{root};
    while (!stack.empty()) {
        const std::string key = stack.back();
        stack.pop_back();
        if (!invalidated.insert(key).second) continue;
        auto dependents_it = module_dependents_.find(key);
        if (dependents_it != module_dependents_.end()) {
            for (const std::string &dependent : dependents_it->second) {
                if (invalidated.find(dependent) == invalidated.end()) stack.push_back(dependent);
            }
        }
    }
    for (const std::string &key : invalidated) erase_module_cache_entry(key);
    std::vector<String> result;
    result.reserve(invalidated.size());
    for (const std::string &key : invalidated) result.push_back(String(key.c_str()));
    return result;
}

String V8Engine::get_source_map(const String &path) const {
    auto found = source_maps_.find(path.utf8().get_data());
    return found == source_maps_.end() ? String() : String(found->second.c_str());
}

std::vector<String> V8Engine::poll_changed_modules() {
    std::vector<String> changed;
    for (auto &entry : module_mtimes_) {
        const String path(entry.first.c_str());
        const String hash = FileAccess::get_md5(path);
        if (hash.is_empty()) continue;
        auto hash_it = module_hashes_.find(entry.first);
        if (hash_it != module_hashes_.end() && hash_it->second == hash.utf8().get_data()) continue;
        module_hashes_[entry.first] = hash.utf8().get_data();
        entry.second = FileAccess::get_modified_time(path);
        changed.push_back(path);
    }
    return changed;
}

Variant V8Engine::eval_module(const String &code, const String &path) {
    invalidate_module(path);
    String error;
    v8::Global<v8::Object> module = compile_module(code, path, &error);
    if (module.IsEmpty()) {
        set_last_error(path + String(": ") + (error.is_empty() ? String("module evaluation failed") : error));
        return Variant();
    }
    v8::HandleScope scope(isolate_);
    v8::Context::Scope context_scope(context());
    v8::Local<v8::Context> local_context = context();
    v8::Local<v8::Object> namespace_object = module.Get(isolate_);
    v8::Local<v8::Value> default_value;
    if (!namespace_object->Get(local_context, v8str(isolate_, "default")).ToLocal(&default_value)) return Variant();
    return to_variant(default_value);
}

v8::Global<v8::Object> V8Engine::compile_module(const String &code, const String &path, String *error, bool precompiled) {
    v8::HandleScope scope(isolate_);
    v8::Context::Scope context_scope(context());
    v8::Local<v8::Module> module;
    if (!compile_module_internal(code, path, error, precompiled).ToLocal(&module)) {
        return v8::Global<v8::Object>();
    }
    v8::TryCatch try_catch(isolate_);
    v8::MaybeLocal<v8::Value> evaluated = module->Evaluate(context());
    if (evaluated.IsEmpty()) {
        if (error != nullptr) *error = try_catch.HasCaught() ? exception_to_string(try_catch) : String("Failed to evaluate module");
        return v8::Global<v8::Object>();
    }
    v8::Local<v8::Value> namespace_value = module->GetModuleNamespace();
    if (!namespace_value->IsObject()) {
        if (error != nullptr) *error = String("Module namespace is not an object");
        return v8::Global<v8::Object>();
    }
    return v8::Global<v8::Object>(isolate_, namespace_value.As<v8::Object>());
}
bool V8Engine::compile_svelte(const String &source, const String &path, String *out_code, String *error, bool p_hmr) {
    if (out_code == nullptr) return false;
    const String compiler_path = "__svelte-compiler__";
    String compiler_source;
    if (!read_module_source(compiler_path, &compiler_source) || compiler_source.is_empty()) {
        if (error != nullptr) *error = String("Libram: embedded Svelte compiler not found");
        return false;
    }

    String compiler_error;
    v8::Global<v8::Object> compiler_namespace = compile_module(compiler_source, compiler_path, &compiler_error);
    if (compiler_namespace.IsEmpty()) {
        if (error != nullptr) *error = compiler_error.is_empty() ? String("Libram: failed to load the Svelte compiler") : compiler_error;
        return false;
    }

    v8::HandleScope scope(isolate_);
    v8::Context::Scope context_scope(context());
    v8::Local<v8::Value> compile_value;
    if (!compiler_namespace.Get(isolate_)->Get(context(), v8str(isolate_, "compile")).ToLocal(&compile_value) || !compile_value->IsFunction()) {
        if (error != nullptr) *error = String("Libram: Svelte compiler has no compile() export");
        return false;
    }

    v8::Local<v8::Object> options = v8::Object::New(isolate_);
    options->Set(context(), v8str(isolate_, "filename"), v8str(isolate_, path)).Check();
    options->Set(context(), v8str(isolate_, "hmr"), v8::Boolean::New(isolate_, p_hmr)).Check();
    v8::Local<v8::Value> arguments[2] = {v8str(isolate_, source), options};
    v8::TryCatch try_catch(isolate_);
    v8::Local<v8::Value> result;
    if (!compile_value.As<v8::Function>()->Call(context(), v8::Undefined(isolate_), 2, arguments).ToLocal(&result)) {
        if (error != nullptr) *error = exception_to_string(try_catch);
        return false;
    }
    if (!result->IsObject()) {
        if (error != nullptr) *error = String("Libram: Svelte compiler returned a non-object");
        return false;
    }
    v8::Local<v8::Value> js_value;
    v8::Local<v8::Value> code_value;
    if (!result.As<v8::Object>()->Get(context(), v8str(isolate_, "js")).ToLocal(&js_value) || !js_value->IsObject() ||
        !js_value.As<v8::Object>()->Get(context(), v8str(isolate_, "code")).ToLocal(&code_value) || !code_value->IsString()) {
        if (error != nullptr) *error = String("Libram: Svelte compiler result has no js.code");
        return false;
    }
    *out_code = godot_string(isolate_, code_value);
    return !out_code->is_empty();
}

bool V8Engine::mount_svelte(godot::Control *target, const String &path, v8::Global<v8::Value> *out_mounted, String *error) {
    if (target == nullptr || out_mounted == nullptr) return false;
    String resolved_path = path;
    if (path.begins_with("uid://")) {
        resolved_path = ResourceUID::uid_to_path(path);
        if (resolved_path.is_empty()) resolved_path = path;
    }
    String source;
    bool precompiled = false;
    if (!read_module_source_or_precompiled(resolved_path, &source, &precompiled) || source.is_empty()) {
        if (error != nullptr) *error = String("Libram: Svelte component not found at ") + path;
        return false;
    }
    String module_error;
    v8::Global<v8::Object> module_namespace = compile_module(source, resolved_path, &module_error, precompiled);
    if (module_namespace.IsEmpty()) {
        if (error != nullptr) *error = module_error.is_empty() ? String("Libram: failed to load Svelte component ") + resolved_path : module_error;
        return false;
    }

    const String internal_path = "__svelte-internal__";
    const String renderer_path = "__svelte-renderer__";
    String internal_source;
    String renderer_source;
    if (!read_module_source(internal_path, &internal_source) || !read_module_source(renderer_path, &renderer_source) || internal_source.is_empty() || renderer_source.is_empty()) {
        if (error != nullptr) *error = String("Libram: embedded LibramUI runtime not found");
        return false;
    }

    String internal_error;
    String renderer_error;
    v8::Global<v8::Object> internal_namespace = compile_module(internal_source, internal_path, &internal_error);
    v8::Global<v8::Object> renderer_namespace = compile_module(renderer_source, renderer_path, &renderer_error);
    if (internal_namespace.IsEmpty() || renderer_namespace.IsEmpty()) {
        if (error != nullptr) *error = !internal_namespace.IsEmpty() ? renderer_error : internal_error;
        return false;
    }

    v8::HandleScope scope(isolate_);
    v8::Context::Scope context_scope(context());

    v8::Local<v8::Value> component;
    v8::Local<v8::Value> mount_value;
    v8::Local<v8::Value> renderer_value;
    if (!module_namespace.Get(isolate_)->Get(context(), v8str(isolate_, "default")).ToLocal(&component) || !component->IsFunction()) {
        if (error != nullptr) *error = String("Libram: Svelte component has no default export function");
        return false;
    }
    if (!internal_namespace.Get(isolate_)->Get(context(), v8str(isolate_, "mount")).ToLocal(&mount_value) || !mount_value->IsFunction()) {
        if (error != nullptr) *error = String("Libram: LibramUI runtime has no mount() export");
        return false;
    }
    if (!renderer_namespace.Get(isolate_)->Get(context(), v8str(isolate_, "default")).ToLocal(&renderer_value)) {
        if (error != nullptr) *error = String("Libram: LibramUI renderer has no default export");
        return false;
    }

    v8::Local<v8::Object> options = v8::Object::New(isolate_);
    options->Set(context(), v8str(isolate_, "target"), to_js(Variant(target))).Check();
    options->Set(context(), v8str(isolate_, "renderer"), renderer_value).Check();

    v8::Local<v8::Value> arguments[2] = {component, options};
    v8::TryCatch try_catch(isolate_);
    v8::Local<v8::Value> mounted;
    if (!mount_value.As<v8::Function>()->Call(context(), v8::Undefined(isolate_), 2, arguments).ToLocal(&mounted)) {
        if (error != nullptr) *error = exception_to_string(try_catch);
        return false;
    }
    *out_mounted = v8::Global<v8::Value>(isolate_, mounted);
    return true;
}

bool V8Engine::unmount_svelte(v8::Global<v8::Value> *mounted) {
    if (mounted == nullptr || mounted->IsEmpty()) return false;
    const String internal_path = "__svelte-internal__";
    String internal_source;
    if (!read_module_source(internal_path, &internal_source) || internal_source.is_empty()) return false;

    String internal_error;
    v8::Global<v8::Object> internal_namespace = compile_module(internal_source, internal_path, &internal_error);
    if (internal_namespace.IsEmpty()) return false;

    v8::HandleScope scope(isolate_);
    v8::Context::Scope context_scope(context());
    v8::Local<v8::Value> unmount_value;
    if (!internal_namespace.Get(isolate_)->Get(context(), v8str(isolate_, "unmount")).ToLocal(&unmount_value) || !unmount_value->IsFunction()) return false;

    v8::Local<v8::Value> arguments[1] = {mounted->Get(isolate_)};
    v8::TryCatch try_catch(isolate_);
    v8::Local<v8::Value> result;
    unmount_value.As<v8::Function>()->Call(context(), v8::Undefined(isolate_), 1, arguments).ToLocal(&result);
    mounted->Reset();
    return true;
}

void V8Engine::frame() {
    if (isolate_ == nullptr) return;
    if (this == instance_) poll_workers();
    if (!error_stack_info_.empty()) error_stack_info_.clear();
    v8::HandleScope scope(isolate_);
    isolate_->PerformMicrotaskCheckpoint();
}

void V8Engine::report_exception(v8::TryCatch &try_catch, const String &where) {
    set_last_error(exception_to_string(try_catch, where));
}

bool V8Engine::debug_stack_traces_enabled() const {
    if (Engine::get_singleton() != nullptr && Engine::get_singleton()->is_editor_hint()) return true;
    OS *os = OS::get_singleton();
    return os != nullptr && (os->is_debug_build() || os->has_feature("editor"));
}

String V8Engine::exception_to_string(v8::TryCatch &try_catch, const String &where) const {
    String message;
    const bool show_stack = debug_stack_traces_enabled();
    if (show_stack && try_catch.HasCaught()) {
        v8::Local<v8::Value> stack_value;
        if (try_catch.StackTrace(context()).ToLocal(&stack_value) && !stack_value->IsUndefined() && !stack_value->IsNull()) {
            message = godot_string(isolate_, stack_value);
        }
    }
    if (message.is_empty() && !try_catch.Message().IsEmpty()) {
        message = godot_string(isolate_, try_catch.Message()->Get());
        v8::Local<v8::Value> source_line;
        if (try_catch.Message()->GetSourceLine(context()).ToLocal(&source_line) && source_line->IsString() && !message.is_empty()) {
            message += String(" | ") + godot_string(isolate_, source_line);
        }
    }
    if (message.is_empty() && !try_catch.Exception().IsEmpty()) message = godot_string(isolate_, try_catch.Exception());
    if (message.is_empty()) message = String("JavaScript exception");
    if (show_stack) {
        message = map_stack_trace(message);
        error_stack_info_ = stack_frames_from_text(message);
    }
    return where.is_empty() ? message : where + String(": ") + message;
}

std::vector<V8Engine::ScriptFrameInfo> V8Engine::stack_frames_from_text(const String &stack_text) const {
    std::vector<ScriptFrameInfo> frames;
    const std::string input = stack_text.utf8().get_data();
    size_t start = 0;
    while (start <= input.size()) {
        const size_t end = input.find('\n', start);
        std::string line = input.substr(start, (end == std::string::npos ? input.size() : end) - start);
        const size_t at = line.find("at ");
        if (at != std::string::npos) {
            size_t pos = at + 3;
            while (pos < line.size() && line[pos] == ' ') ++pos;
            std::string function;
            std::string location;
            const size_t open = line.find('(', pos);
            if (open != std::string::npos) {
                function = line.substr(pos, open - pos);
                while (!function.empty() && function.back() == ' ') function.pop_back();
                const size_t close = line.rfind(')');
                if (close == std::string::npos || close <= open) { if (end == std::string::npos) break; start = end + 1; continue; }
                location = line.substr(open + 1, close - open - 1);
            } else {
                location = line.substr(pos);
            }
            while (!location.empty() && (location.back() == ' ' || location.back() == '\r')) location.pop_back();
            const size_t colon_col = location.rfind(':');
            const size_t colon_line = colon_col == std::string::npos ? std::string::npos : location.rfind(':', colon_col - 1);
            if (colon_col != std::string::npos && colon_line != std::string::npos) {
                uint32_t line_no = 0, column_no = 0;
                bool ok = colon_col + 1 < location.size() && colon_line + 1 < colon_col;
                for (size_t i = colon_line + 1; ok && i < colon_col; ++i) { if (location[i] < '0' || location[i] > '9') ok = false; else line_no = line_no * 10 + static_cast<uint32_t>(location[i] - '0'); }
                for (size_t i = colon_col + 1; ok && i < location.size(); ++i) { if (location[i] < '0' || location[i] > '9') ok = false; else column_no = column_no * 10 + static_cast<uint32_t>(location[i] - '0'); }
                if (ok) {
                    ScriptFrameInfo info;
                    info.file = String(location.substr(0, colon_line).c_str());
                    info.function = String(function.c_str());
                    info.line = static_cast<int32_t>(line_no);
                    info.column = static_cast<int32_t>(column_no);
                    frames.push_back(info);
                }
            }
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return frames;
}

std::vector<V8Engine::ScriptFrameInfo> V8Engine::stack_frames_from_trace(v8::Local<v8::StackTrace> trace) const {
    std::vector<ScriptFrameInfo> frames;
    if (trace.IsEmpty()) return frames;
    v8::HandleScope scope(isolate_);
    for (int index = 0; index < trace->GetFrameCount(); ++index) {
        v8::Local<v8::StackFrame> frame = trace->GetFrame(isolate_, index);
        if (frame.IsEmpty()) continue;
        String source = godot_string(isolate_, frame->GetScriptName());
        if (source.is_empty()) source = godot_string(isolate_, frame->GetScriptNameOrSourceURL());
        if (source.is_empty()) continue;
        ScriptFrameInfo info;
        info.file = source;
        info.function = godot_string(isolate_, frame->GetFunctionName());
        info.line = frame->GetLineNumber();
        info.column = frame->GetColumn();
        auto map_it = source_maps_.find(source.utf8().get_data());
        if (map_it != source_maps_.end()) {
            uint32_t mapped_line = 0, mapped_column = 0;
            if (map_typescript_location(String(map_it->second.c_str()), info.line > 0 ? info.line - 1 : 0, info.column > 0 ? info.column - 1 : 0, &mapped_line, &mapped_column)) {
                info.line = static_cast<int32_t>(mapped_line + 1);
                info.column = static_cast<int32_t>(mapped_column + 1);
            }
        }
        frames.push_back(info);
    }
    return frames;
}

std::vector<V8Engine::ScriptFrameInfo> V8Engine::take_current_stack_info() {
    // Both ScriptServer::capture_script_backtraces() and the RemoteDebugger error
    // handler query the language during the same error. Return copies and let
    // frame() clear the captured stack at the next frame boundary.
    if (!error_stack_info_.empty()) return error_stack_info_;
    if (isolate_ == nullptr) return {};
    v8::HandleScope scope(isolate_);
    return stack_frames_from_trace(v8::StackTrace::CurrentStackTrace(isolate_, 20, v8::StackTrace::kDetailed));
}

String V8Engine::current_stack_trace() const {
    if (isolate_ == nullptr) return String();
    v8::HandleScope scope(isolate_);
    v8::Local<v8::StackTrace> trace = v8::StackTrace::CurrentStackTrace(isolate_, 20, v8::StackTrace::kDetailed);
    if (trace.IsEmpty()) return String();
    String result;
    for (int index = 0; index < trace->GetFrameCount(); ++index) {
        v8::Local<v8::StackFrame> frame = trace->GetFrame(isolate_, index);
        if (frame.IsEmpty()) continue;
        String source = godot_string(isolate_, frame->GetScriptName());
        if (source.is_empty()) source = godot_string(isolate_, frame->GetScriptNameOrSourceURL());
        if (source.is_empty()) continue;
        String function = godot_string(isolate_, frame->GetFunctionName());
        result += "    at ";
        if (!function.is_empty()) result += function + String(" ");
        result += String("(") + source + String(":") + String(std::to_string(frame->GetLineNumber()).c_str()) + String(":") + String(std::to_string(frame->GetColumn()).c_str()) + String(")\n");
    }
    return map_stack_trace(result);
}

String V8Engine::map_stack_trace(const String &stack_trace) const {
    if (source_maps_.empty() || stack_trace.is_empty()) return stack_trace;
    const std::string input = stack_trace.utf8().get_data();
    std::string output;
    output.reserve(input.size() + 32);
    size_t start = 0;
    while (start <= input.size()) {
        const size_t end = input.find('\n', start);
        const size_t line_end = end == std::string::npos ? input.size() : end;
        std::string line = input.substr(start, line_end - start);
        size_t location_end = line.rfind(')');
        if (location_end == std::string::npos) location_end = line.size();
        while (location_end > 0 && (line[location_end - 1] == ' ' || line[location_end - 1] == '\t' || line[location_end - 1] == '\r')) --location_end;
        const size_t colon_col = line.rfind(':', location_end);
        if (colon_col == std::string::npos || colon_col == 0) { output += line; if (end != std::string::npos) output += '\n'; if (end == std::string::npos) break; start = end + 1; continue; }
        const size_t colon_line = line.rfind(':', colon_col - 1);
        if (colon_line == std::string::npos) { output += line; if (end != std::string::npos) output += '\n'; if (end == std::string::npos) break; start = end + 1; continue; }
        uint32_t line_no = 0;
        uint32_t column_no = 0;
        bool digits_ok = colon_col + 1 < location_end && colon_line + 1 < colon_col;
        for (size_t i = colon_line + 1; digits_ok && i < colon_col; ++i) { if (line[i] < '0' || line[i] > '9') digits_ok = false; else line_no = line_no * 10 + static_cast<uint32_t>(line[i] - '0'); }
        for (size_t i = colon_col + 1; digits_ok && i < location_end; ++i) { if (line[i] < '0' || line[i] > '9') digits_ok = false; else column_no = column_no * 10 + static_cast<uint32_t>(line[i] - '0'); }
        if (digits_ok && line_no > 0) {
            size_t path_start = line.rfind('(', colon_line);
            if (path_start != std::string::npos) path_start += 1;
            else { path_start = line.find("at "); if (path_start != std::string::npos) path_start += 3; }
            if (path_start != std::string::npos) {
                while (path_start < colon_line && line[path_start] == ' ') ++path_start;
                const std::string path = line.substr(path_start, colon_line - path_start);
                auto map_it = source_maps_.find(path);
                if (map_it != source_maps_.end()) {
                    uint32_t mapped_line = 0, mapped_column = 0;
                    if (map_typescript_location(String(map_it->second.c_str()), line_no - 1, column_no > 0 ? column_no - 1 : 0, &mapped_line, &mapped_column)) {
                        line = line.substr(0, path_start) + path + ":" + std::to_string(mapped_line + 1) + ":" + std::to_string(mapped_column + 1) + line.substr(location_end);
                    }
                }
            }
        }
        output += line;
        if (end == std::string::npos) break;
        output += '\n';
        start = end + 1;
    }
    return String::utf8(output.c_str());
}

void V8Engine::set_last_error(const String &message) {
    last_error_ = message;
    UtilityFunctions::push_error("Libram: ", message);
}

String V8Engine::from_v8_string(v8::Isolate *isolate, v8::Local<v8::Value> value) {
    return godot_string(isolate, value);
}

} // namespace libram
