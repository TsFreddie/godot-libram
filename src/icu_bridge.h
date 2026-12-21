#pragma once

#include <string>

#include <v8.h>

namespace libram {

#ifdef LIBRAM_WITH_ICU
// Installs the ICU-backed Intl bridge into a V8 context.
void install_icu_bindings(v8::Isolate *isolate, v8::Local<v8::Context> context);

// Rewrites ECMAScript Unicode property escapes (\p{...} / \P{...}) in a JS
// source string to explicit Unicode range classes. The bundled V8 build has
// no i18n support, so the parser otherwise rejects these escapes.
std::string rewrite_unicode_property_escapes(const std::string &source);
#else
inline void install_icu_bindings(v8::Isolate *, v8::Local<v8::Context>) {}
inline std::string rewrite_unicode_property_escapes(const std::string &source) { return source; }
#endif

} // namespace libram
