#include "v8_debugger.h"

#include "script_language.h"
#include "ts_bridge.h"

#include <godot_cpp/classes/engine_debugger.hpp>
#include <godot_cpp/classes/json.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/char_string.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

using namespace godot;

namespace libram {

namespace {

godot::String string_from_view(const v8_inspector::StringView &view) {
    if (view.length() == 0) return godot::String();
    if (view.is8Bit()) return godot::String::utf8(reinterpret_cast<const char *>(view.characters8()), static_cast<int>(view.length()));
    return godot::String::utf16(reinterpret_cast<const char16_t *>(view.characters16()), static_cast<int>(view.length()));
}

} // namespace

class V8Debugger::DebuggerChannel : public v8_inspector::V8Inspector::Channel {
public:
    explicit DebuggerChannel(V8Debugger *owner) : owner_(owner) {}
    void sendResponse(int, std::unique_ptr<v8_inspector::StringBuffer>) override {}
    void sendNotification(std::unique_ptr<v8_inspector::StringBuffer> message) override {
        if (owner_ != nullptr) owner_->on_notification(string_from_view(message->string()));
    }
    void flushProtocolNotifications() override {}

private:
    V8Debugger *owner_;
};

V8Debugger *V8Debugger::get() {
    static V8Debugger *instance = new V8Debugger();
    return instance;
}

V8Debugger::~V8Debugger() { stop(); }

void V8Debugger::ensure_started(v8::Isolate *isolate, v8::Local<v8::Context> context) {
    if (inspector_ != nullptr) return;
    isolate_ = isolate;
    context_.Reset(isolate_, context);
    channel_ = std::make_unique<DebuggerChannel>(this);
    inspector_ = v8_inspector::V8Inspector::create(isolate_, this);
    v8_inspector::V8ContextInfo context_info(context, 1, v8_inspector::StringView());
    inspector_->contextCreated(context_info);
    session_ = inspector_->connect(1, channel_.get(), v8_inspector::StringView(), v8_inspector::V8Inspector::kFullyTrusted);
    if (session_ != nullptr) send_command("Debugger.enable");
}

bool V8Debugger::dispatch_protocol_message(const godot::String &message) {
    if (session_ == nullptr) return false;
    godot::CharString utf8 = message.utf8();
    v8_inspector::StringView view(reinterpret_cast<const uint8_t *>(utf8.get_data()), utf8.length());
    session_->dispatchProtocolMessage(view);
    return true;
}

void V8Debugger::send_command(const godot::String &method, const godot::Dictionary &params) {
    if (session_ == nullptr) return;
    godot::Dictionary message;
    message["id"] = next_id_++;
    message["method"] = method;
    if (!params.is_empty()) message["params"] = params;
    const godot::String text = godot::JSON::stringify(message);
    godot::CharString utf8 = text.utf8();
    v8_inspector::StringView view(reinterpret_cast<const uint8_t *>(utf8.get_data()), utf8.length());
    session_->dispatchProtocolMessage(view);
}

void V8Debugger::set_godot_breakpoints(const std::vector<std::pair<godot::String, int>> &breakpoints) {
    std::set<std::pair<std::string, int>> desired;
    for (const auto &breakpoint : breakpoints) desired.insert({breakpoint.first.utf8().get_data(), breakpoint.second});
    if (desired == godot_breakpoints_) return;
    godot_breakpoints_ = desired;
    if (session_ == nullptr) return;
    // Rebuild inspector breakpoints from Godot's current breakpoint set.
    send_command("Debugger.disable");
    send_command("Debugger.enable");
    for (const auto &breakpoint : godot_breakpoints_) {
        godot::Dictionary params;
        params["lineNumber"] = breakpoint.second - 1;
        params["url"] = godot::String(breakpoint.first.c_str());
        send_command("Debugger.setBreakpointByUrl", params);
    }
}

void V8Debugger::on_notification(const godot::String &message) {
    const godot::Variant data = godot::JSON::parse_string(message);
    if (data.get_type() != godot::Variant::DICTIONARY) return;
    const godot::Dictionary dict = data;
    const godot::String method = dict.get("method", godot::String());
    if (method == "Debugger.scriptParsed") {
        const godot::Dictionary params = dict.get("params", godot::Dictionary());
        script_urls_[godot::String(params.get("scriptId", godot::String())).utf8().get_data()] = godot::String(params.get("url", godot::String())).utf8().get_data();
    } else if (method == "Debugger.paused") {
        on_paused(dict.get("params", godot::Dictionary()));
    }
}

void V8Debugger::on_paused(const godot::Dictionary &params) {
    paused_frames_.clear();
    const godot::Array frames = params.get("callFrames", godot::Array());
    for (int64_t index = 0; index < frames.size(); ++index) {
        const godot::Dictionary frame = frames[index];
        godot::String url = frame.get("url", godot::String());
        const godot::Dictionary location = frame.get("location", godot::Dictionary());
        int line = location.get("lineNumber", 0);
        int column = location.get("columnNumber", 0);
        const godot::String function = frame.get("functionName", godot::String());
        if (url.is_empty()) {
            const std::string script_id = godot::String(location.get("scriptId", godot::String())).utf8().get_data();
            auto found = script_urls_.find(script_id);
            if (found != script_urls_.end()) url = godot::String(found->second.c_str());
        }
        if (url.is_empty()) continue;
        if (V8Engine::is_initialized()) {
            const godot::String source_map = V8Engine::get()->get_source_map(url);
            if (!source_map.is_empty()) {
                uint32_t mapped_line = 0;
                uint32_t mapped_column = 0;
                if (map_typescript_location(source_map, static_cast<uint32_t>(line), static_cast<uint32_t>(column), &mapped_line, &mapped_column)) {
                    line = static_cast<int>(mapped_line);
                    column = static_cast<int>(mapped_column);
                }
            }
        }
        V8Engine::ScriptFrameInfo info;
        info.file = url;
        info.function = function;
        info.line = line + 1;
        info.column = column + 1;
        paused_frames_.push_back(info);
    }
}

void V8Debugger::runMessageLoopOnPause(int) {
    JavaScriptLanguage *language = JavaScriptLanguage::get_singleton();
    if (language != nullptr) language->set_debug_stack_frames(paused_frames_);
    godot::EngineDebugger *debugger = godot::EngineDebugger::get_singleton();
    if (debugger != nullptr && debugger->is_active()) {
        debugger->script_debug(language, true, false);
        if (language != nullptr) language->sync_debugger_breakpoints();
        if (session_ != nullptr) {
            const int lines_left = debugger->get_lines_left();
            const int depth = debugger->get_depth();
            if (lines_left > 0) {
                if (depth > 0) send_command("Debugger.stepOut");
                else if (depth == 0) send_command("Debugger.stepOver");
                else send_command("Debugger.stepInto");
            } else {
                send_command("Debugger.resume");
            }
        }
    }
    if (language != nullptr) language->set_debug_stack_frames({});
    paused_frames_.clear();
}

void V8Debugger::stop() {
    if (session_ != nullptr) {
        session_->stop();
        session_.reset();
    }
    inspector_.reset();
    context_.Reset();
    isolate_ = nullptr;
    godot_breakpoints_.clear();
    paused_frames_.clear();
    script_urls_.clear();
}

v8::Local<v8::Context> V8Debugger::ensureDefaultContextInGroup(int) {
    return context_.IsEmpty() ? v8::Local<v8::Context>() : context_.Get(isolate_);
}

} // namespace libram
