# Script Profiler ABI Workaround (`godotengine/godot#121078`)

This note documents the local workaround in `src/script_language.cpp` for a **32-byte vs. 40-byte struct ABI mismatch** in Godot 4.8's `ScriptLanguageExtension` profiling API, and what to check when upgrading Godot or `godot-cpp`.

## Symptom & Trigger

When running a project under Godot 4.8 with the editor Script Profiler active (e.g., via `--remote-debug`), Godot crashes with `SIGSEGV` inside `ServersDebugger::ScriptsProfiler` (`HashMap<StringName, ...>::_lookup_pos`):

```asm
mov (%rsi), %r9        ; reads total_time (e.g. 0x868) as StringName::_data*
test %r9, %r9
je ...
mov 0x14(%r9), %edi    ; SIGSEGV
```

It triggers whenever `JavaScriptLanguage::_profiling_get_accumulated_data()` returns more than 1 entry.

## Root Cause

- **Engine internal struct (`core/object/script_language.h`):** `ScriptLanguage::ProfilingInfo` is **40 bytes** (`0x28`):
  ```cpp
  struct ProfilingInfo {
      StringName signature;   // +0x00
      uint64_t call_count;    // +0x08
      uint64_t total_time;    // +0x10
      uint64_t self_time;     // +0x18
      uint64_t internal_time; // +0x20  <-- missing from extension_api.json
  };
  ```
- **GDExtension declared struct (`core/register_core_types.cpp` / `extension_api.json` / `godot-cpp`):** `ScriptLanguageExtensionProfilingInfo` is only **32 bytes** (`0x20`):
  ```cpp
  StringName signature; // +0x00
  uint64_t call_count;  // +0x08
  uint64_t total_time;  // +0x10
  uint64_t self_time;   // +0x18
  ```
- **Raw pointer forwarding:** Godot 4.8's `ScriptLanguageExtension::profiling_get_accumulated_data()` passes the engine's 40-byte `ProfilingInfo*` buffer straight to GDExtension without converting between layouts. Writing 32-byte elements causes Godot's 40-byte loop stride to land inside previous entries' integer fields and dereference them as `StringName::_data*`.

## Upstream Tracking

- **PR:** [godotengine/godot#121078](https://github.com/godotengine/godot/pull/121078) — *"Expose all fields on `ScriptLanguageExtensionProfilingInfo` struct"* (milestoned `4.x`).
- **Status at time of patch (2026-12-23):** Open, awaiting rebase & CI. Adds `;uint64_t internal_time` to `GDREGISTER_NATIVE_STRUCT(ScriptLanguageExtensionProfilingInfo, ...)` in `core/register_core_types.cpp`.

## What Our Patch Does (`src/script_language.cpp`)

1. Defines `EngineProfilingInfo40` matching Godot 4.8's 40-byte `ScriptLanguage::ProfilingInfo` layout (guarded by `static_assert(sizeof(EngineProfilingInfo40) == 40)`).
2. `write_profiling_entry()` checks `sizeof(godot::ScriptLanguageExtensionProfilingInfo)` at compile time:
   - **`32` bytes (Godot 4.8 without PR #121078):** casts `p_info_array` to `EngineProfilingInfo40*` and writes all 5 fields at a 40-byte stride.
   - **`40` bytes (after PR #121078 merges and `godot-cpp` updates):** writes directly to `p_info_array[index]`, populating `internal_time` when the member exists.
   - **Anything else:** fails to compile via `static_assert` so layout changes are caught loudly.
3. Guards `_profiling_start()`, `_profiling_stop()`, and `_profiling_get_accumulated_data()` with `this != JavaScriptLanguage::get_singleton()` (and `V8Engine::is_initialized()`) so `SvelteLanguage` does not spin up a duplicate `v8::CpuProfiler` titled `"libram"` on the shared V8 isolate or emit duplicate entries.
4. Notes on `_profiling_get_frame_data()` that any future implementation must also write via `write_profiling_entry(...)`.

## Upgrade Checklist (Godot / `godot-cpp`)

When bumping Godot or `godot-cpp`, check all three cases:

- **Case A — PR #121078 merged and `godot-cpp` updated (`sizeof == 40`):**
  The `if constexpr` branch automatically switches to native `p_info_array[index]`. You can remove `EngineProfilingInfo40` and simplify `write_profiling_entry()` to write directly.
- **Case B — Upstream adds or reorders fields in `ScriptLanguage::ProfilingInfo` without updating `extension_api.json`:**
  Compare `struct ProfilingInfo` in Godot's `core/object/script_language.h` with `ScriptLanguageExtensionProfilingInfo` in `extension_api.json`. Update `EngineProfilingInfo40` (or the `static_assert`s) if the field order or size changes.
- **Case C — Upstream converts via a 32-byte temporary buffer in `ScriptLanguageExtension` while keeping `sizeof == 32`:**
  Check `core/object/script_language_extension.h`. If Godot stops forwarding the raw `ProfilingInfo*` pointer and instead copies from a 32-byte `ScriptLanguageExtensionProfilingInfo[]` buffer, **remove the 40-byte cast immediately** — otherwise writing 40-byte strides into a 32-byte buffer will overflow the heap.
