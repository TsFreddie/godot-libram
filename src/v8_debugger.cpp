#include "v8_debugger.h"

#include <godot_cpp/variant/char_string.hpp>

namespace libram {

class V8Debugger::DebuggerChannel : public v8_inspector::V8Inspector::Channel {
public:
    void sendResponse(int, std::unique_ptr<v8_inspector::StringBuffer>) override {}
    void sendNotification(std::unique_ptr<v8_inspector::StringBuffer>) override {}
    void flushProtocolNotifications() override {}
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
    channel_ = std::make_unique<DebuggerChannel>();
    inspector_ = v8_inspector::V8Inspector::create(isolate_, this);
    v8_inspector::V8ContextInfo context_info(context, 1, v8_inspector::StringView());
    inspector_->contextCreated(context_info);
    session_ = inspector_->connect(1, channel_.get(), v8_inspector::StringView(), v8_inspector::V8Inspector::kFullyTrusted);
}

bool V8Debugger::dispatch_protocol_message(const godot::String &message) {
    if (session_ == nullptr) return false;
    godot::CharString utf8 = message.utf8();
    v8_inspector::StringView view(reinterpret_cast<const uint8_t *>(utf8.get_data()), utf8.length());
    session_->dispatchProtocolMessage(view);
    return true;
}

void V8Debugger::stop() {
    if (session_ != nullptr) {
        session_->stop();
        session_.reset();
    }
    inspector_.reset();
    context_.Reset();
    isolate_ = nullptr;
}

v8::Local<v8::Context> V8Debugger::ensureDefaultContextInGroup(int) {
    return context_.IsEmpty() ? v8::Local<v8::Context>() : context_.Get(isolate_);
}

} // namespace libram
