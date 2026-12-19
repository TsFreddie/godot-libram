#pragma once

#include "v8_engine.h"

#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/string.hpp>

#include <v8.h>
#include <v8-inspector.h>

#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace libram {

// V8 Inspector integration for Godot's debugger. It owns a V8Inspector and a
// single session, accepts Chrome DevTools Protocol messages, and maps paused
// call frames onto ScriptLanguageExtension's debug stack API.
class V8Debugger : public v8_inspector::V8InspectorClient {
public:
    static V8Debugger *get();

    void ensure_started(v8::Isolate *isolate, v8::Local<v8::Context> context);
    bool dispatch_protocol_message(const godot::String &message);
    void set_godot_breakpoints(const std::vector<std::pair<godot::String, int>> &breakpoints);
    void stop();

    v8::Local<v8::Context> ensureDefaultContextInGroup(int context_group_id) override;
    void runMessageLoopOnPause(int context_group_id) override;

private:
    class DebuggerChannel;

    V8Debugger() = default;
    ~V8Debugger() override;

    void send_command(const godot::String &method, const godot::Dictionary &params = godot::Dictionary());
    void on_notification(const godot::String &message);
    void on_paused(const godot::Dictionary &params);

    std::unique_ptr<DebuggerChannel> channel_;
    std::unique_ptr<v8_inspector::V8Inspector> inspector_;
    std::unique_ptr<v8_inspector::V8InspectorSession> session_;
    v8::Isolate *isolate_ = nullptr;
    v8::Global<v8::Context> context_;
    int next_id_ = 1;
    std::set<std::pair<std::string, int>> godot_breakpoints_;
    std::vector<V8Engine::ScriptFrameInfo> paused_frames_;
    std::unordered_map<std::string, std::string> script_urls_;
};

} // namespace libram
