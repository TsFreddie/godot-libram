#pragma once

#include <godot_cpp/variant/string.hpp>

#include <v8.h>
#include <v8-inspector.h>

#include <memory>

namespace libram {

// Initial V8 Inspector integration scaffold. It owns a V8Inspector and a
// single session that can accept Chrome DevTools Protocol messages. Breakpoint
// and pause handling will be layered on top of this.
class V8Debugger : public v8_inspector::V8InspectorClient {
public:
    static V8Debugger *get();

    void ensure_started(v8::Isolate *isolate, v8::Local<v8::Context> context);
    bool dispatch_protocol_message(const godot::String &message);
    void stop();

    v8::Local<v8::Context> ensureDefaultContextInGroup(int context_group_id) override;

private:
    class DebuggerChannel;

    V8Debugger() = default;
    ~V8Debugger() override;

    std::unique_ptr<DebuggerChannel> channel_;
    std::unique_ptr<v8_inspector::V8Inspector> inspector_;
    std::unique_ptr<v8_inspector::V8InspectorSession> session_;
    v8::Isolate *isolate_ = nullptr;
    v8::Global<v8::Context> context_;
};

} // namespace libram
