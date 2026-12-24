# libram — V8 JavaScript for Godot as a GDExtension

A Godot 4.8 GDExtension that embeds **V8** and exposes JavaScript/TypeScript to Godot in two ways:

1. **`JavaScript` singleton** — evaluate JavaScript from GDScript/C#:
   ```gdscript
   var js := JavaScript
   print(js.eval("1 + 2"))                    # 3
   js.set_global("hp", 100)
   print(js.eval("hp * 2"))                   # 200
   var v := js.eval("godot.Vector2(3, 4)")
   print(v)                                    # (3, 4)
   ```

   From C#:
   ```csharp
   var js = Engine.GetSingleton("JavaScript");
   GD.Print(js.Call("eval", "1 + 2"));        // 3
   ```
2. **A `.js` / `.ts` ScriptLanguage** — attach JavaScript or TypeScript classes to nodes like GDScript:
   ```javascript
   import { Node2D } from "godot";

   export default class MyNode extends Node2D {
     static properties = {
       speed: { type: "float", default: 60, hint: "range", hint_string: "0,200,1" },
     };

     _ready() {
       this.position = godot.Vector2(100, 100)
       console.log("ready", this.get_name())
     }

     _process(delta) {
       this.position = godot.Vector2(this.position.x + this.speed * delta, this.position.y)
     }
   }
   ```
   Engine calls (`_ready`, `_process`, `_physics_process`, `_input`, ...) are
   dispatched through the normal `ScriptInstance` path, so a `.js` script works
   on a scene node just like any other Godot script. The earlier metadata-object
   form (`export default { extends: "Node2D", ... }`) is still accepted for
   backward compatibility.

   ES module imports support relative paths, Godot resource paths, and the built-in `godot` module:
   ```javascript
   import { add } from "./math.js";
   import { Thing } from "res://shared/thing.js";
   import { Node, Node2D, Vector2, Engine } from "godot";
   ```

   Bare specifiers can be mapped explicitly with the `libram/module_aliases`
   project setting (a Dictionary). Keys ending in `*` are prefix aliases and a
   `*` in the target is replaced by the matched suffix:
   ```ini
   [libram]
   module_aliases={"@math": "res://src/math.js"}
   ```

   TypeScript scripts use `.ts` / `.tsx` and can use GDScript-like decorators:
   ```typescript
   import { tool, bind, Node } from "godot";

   @tool
   export default class Player extends Node {
     @bind({
       type: "float",
       default: 60,
       hint: "range",
       hint_string: "0,200,1",
     })
     speed: number = 60;

     _ready(): void {
       console.log("ready", this.speed);
     }
   }
   ```
   `@tool` / `@godot.tool` marks a class as a tool script. `@bind({...})`
   / `@godot.bind({...})` adds inspector properties; a bare `@bind` infers
   a simple type from the TypeScript annotation and a default from the field
   initializer (e.g. `number` becomes `float`). `@Export` / `@godot.export`
   remain accepted as compatibility aliases. The Oxc bridge lowers these
   decorators to the same `tool` / `properties` metadata used by plain
   JavaScript, and returns a source map through
   `JavaScript.get_source_map("res://path.ts")`. Script reloads also refresh
   editor placeholders and property lists without reopening the scene.

## TypeScript editor support (typings)

The addon ships generated declarations at
`addons/libram/typings/godot.d.ts`, covering Godot classes, built-ins, methods,
properties, signals, the `tool` / `bind` / `Export` decorators, and the
`godot` global object (`print`, `push_error`, `create`, `load`,
`singleton`, engine singletons, and value constructors).

The project-root `tsconfig.json` maps `"godot"` to that file, so VS Code's
TypeScript server automatically resolves `import { Node } from "godot"` in
`.ts` files. The declarations also provide a global `godot` namespace for
type annotations such as `godot.Node` and `godot.Node2D`.

Regenerate the declarations after a Godot version update:

```bash
godot --headless --dump-extension-api
python3 tools/generate_typings.py extension_api.json
```

The generator writes both `typings/godot.d.ts` (shipped by
the CMake install) and `addon/typings/godot.d.ts`.

## Hot reload (HMR)

Editing a `.js` or `.ts` file while the editor or a play-in-editor session is
running reloads it without restarting Godot. The implementation is module-level HMR:

- The extension watches every cached `.js` / `.ts` module (by content hash, not
  just mtime) and invalidates the changed module plus its transitive importers.
- Live script instances are rebound in place: method functions and prototypes
  are replaced, new exported properties get their defaults, and existing
  exported property values are preserved.
- Imported libraries are reloaded as part of the same dependency pass, so
  editing `lib.js` or `lib.ts` refreshes every script that imports it.

The watcher is enabled automatically in editor and debug builds and off in
release exports. For custom runtime loading (for example mod support), call
`JavaScript.compile_svelte(source, path, true)` to get HMR-enabled output. You
can also trigger reloads explicitly:

```gdscript
JavaScript.reload_script("res://scripts/player.ts")  # returns true on success
JavaScript.reload_all()
```

This is deliberately **not** built on `Debugger.setScriptSource`: that V8
inspector live-edit path is deprecated and removed in newer V8 versions, only
patches function bodies, and rejects class-shape changes such as adding a
method or field. Module HMR handles those structural edits and does not depend
on a debugger session.

Known HMR limits: module top-level code runs again on reload, constructors are
not re-executed for existing objects, and changing the Godot base class of a
live script is rejected. Those are the same class of limits as typical HMR.

## Worker threads

`new Worker("res://path/to/module.js")` starts the module in its own `v8::Isolate`
on a dedicated OS thread. It has a separate `globalThis` and module cache.

This is a Worker-shaped subset, not the full Web Worker specification. It accepts
`res://` paths, relative paths, and `data:` URLs; `postMessage(value, transfer)`
supports `ArrayBuffer` transfers; and `message`/`error` listeners (including
`removeEventListener`) exist. There is no `URL`/options argument, no
`MessagePort`/`MessageChannel`, no Blob URL, no nested worker, and no classic
script mode; event objects are plain `{data}` / `{message, ...}` objects, not
`MessageEvent` instances.

```ts
// main thread
const worker = new Worker("res://workers/search.ts");
worker.onmessage = (event) => console.log(event.data);
worker.postMessage({ query: "hello" });
worker.terminate();
```

```ts
// res://workers/search.ts — runs on the worker thread
self.onmessage = (event) => self.postMessage(search(event.data.query));
```

- `worker.postMessage(value, transfer?)` / `worker.onmessage`, `worker.addEventListener("message", fn)`,
  `worker.removeEventListener("message", fn)`, `worker.onerror`, and the corresponding
  worker-side `self.*`; in the worker, `self.onmessage`, `self.postMessage` and `self.addEventListener("message", fn)`.
- Messages use V8 structured clone: plain data is copied; functions, closures,
  Promises, class instances and Godot objects cannot be sent. `SharedArrayBuffer`
  is shared by both isolates (use `Atomics` for synchronization); passing an
  `ArrayBuffer` in the transfer list moves its storage and detaches the source.
- The normal `godot` module is available in workers. Thread-safety is the
  caller's responsibility, the same as GDScript (the scene tree is not thread-safe).

## Debug stack traces

In editor and debug builds, uncaught JavaScript exceptions include the V8 stack
trace, and console.log/info/warn/error calls append their caller stack. TypeScript
frames are mapped back to `.ts` line and column through the Oxc source map:

```
Error: hi
    at StackTest._ready (res://tests/tmp_stack.ts:5:11)
```

Release builds keep concise errors without the stack overhead.

Godot's Debugger Errors panel receives the same frames through
`ScriptLanguageExtension::_debug_get_current_stack_info()`, so they appear as
the error's `Stack Trace` rows and jump to the mapped TypeScript line.

## Profiler (initial)

The `ScriptLanguageExtension` profiling hooks are wired to V8's `CpuProfiler`.
`_profiling_start()` starts a CPU profile, `_profiling_stop()` captures it, and
`_profiling_get_accumulated_data()` returns the sampled top-down call tree as
Godot profiler entries. Per-frame profiling is not implemented yet.

Note: `src/script_language.cpp` includes a compile-time-guarded workaround for
Godot 4.8's 32-byte vs. 40-byte `ScriptLanguageExtensionProfilingInfo` ABI
mismatch ([godotengine/godot#121078](https://github.com/godotengine/godot/pull/121078)).
See [docs/profiling-abi-workaround.md](docs/profiling-abi-workaround.md) before
upgrading Godot or `godot-cpp`.

## Debugger

`src/v8_debugger.*` owns a `v8_inspector::V8Inspector` and one Inspector session.
Breakpoints set in Godot's debugger are synced to V8 via
`Debugger.setBreakpointByUrl`; paused call frames are translated back through
TypeScript source maps and exposed to Godot's debug stack API. Continue, step
over, step into and step out are forwarded to the V8 Inspector session.
Scope/local variable inspection is not implemented yet.

## Why this is possible (research notes)

- **GodotJS is an engine module, not a GDExtension.** Its build instructions
  clone Godot itself and put GodotJS into `godot/modules/GodotJS`; that means
  custom editors and custom export templates for every target. The repository's
  file tree has `SCsub`, `register_types.cpp`, and no GDExtension entry point.
- **The engine does expose what a language needs to GDExtension.** Godot 4's
  `extension_api.json` includes `ScriptLanguageExtension` (60 virtual methods),
  `ScriptExtension`, `ResourceFormatLoader` and `ResourceFormatSaver`.
  `Engine::register_script_language()` is callable from a GDExtension.
- **There are working proofs.** [godot-typescript](https://github.com/besuperstellar/godot-typescript)
  is a GDExtension that runs `.ts` files as a Godot script language on V8
  (Godot 4.7.2, Linux/macOS/Android). [lua-gdextension](https://github.com/gilzoide/lua-gdextension)
  is a mature non-V8 example of the same `ScriptLanguageExtension` path.
  [puerts-godot](https://github.com/realybin/puerts-godot) embeds V8 (and other
  engines) in a GDExtension for ad-hoc JavaScript, though it does not register a
  `.js` script language.
- **V8 itself is just a C++ library.** The practical problem is producing a
  prebuilt, ABI-compatible static build. This project uses the
  [puerts/backend-v8](https://github.com/puerts/backend-v8) prebuilt `libwee8.a`
  archive (V8 13.6.233.17) for Linux, macOS, Windows, Android and iOS. A
  custom V8 build can be substituted with `-DV8_INCLUDE_DIR` / `-DV8_LIBRARY`.

### Honest limits of the MVP

| Topic | Status |
| --- | --- |
| Platform | Desktop (Linux x86_64/arm64, macOS x86_64/arm64, Windows x86_64/x86_32) and mobile (Android arm64/x86_64/arm32, iOS arm64) builds are produced by `.github/workflows/build.yml` and attached to GitHub Releases. |
| Binary size | V8 is huge: this Linux build's stripped `.so` is about 46 MB including the Oxc TypeScript bridge. The full backend-v8 archive is 398 MB before linking. |
| Startup | V8 platform/isolate initialization adds roughly 100–200 ms on first JavaScript use. |
| Editor UX | `.js` and `.ts` files can be created, opened and attached; they open in Godot's standard text editor, but there is no JavaScript/TypeScript-specific syntax highlighting or completion yet. Breakpoints use the V8 Inspector session. |
| Modules | `export default` works; static `import` supports relative paths (`./lib.js`, `./lib.ts`), `res://` paths, and the built-in `godot` module. Bare npm package specifiers are not resolved. |
| TypeScript | Oxc transpiles TypeScript but does not type-check it. Only the Godot decorators (`@tool`, `@bind`) are lowered; arbitrary decorators are rejected. |
| Hot reload | Module-level HMR in editor builds; preserves exported property values, refreshes changed modules and their importers. Constructors are not re-run and module top-level code runs again on reload. |
| Threading | Main thread by default; `Worker` runs a module in its own isolate on a worker thread. Thread-safety is the caller's responsibility (same as GDScript). See [docs/multithreading.md](docs/multithreading.md). |
| Security | JavaScript gets full Godot API access through `godot` — it is **not a sandbox**. Do not treat it as safe for untrusted mods without a separate permission layer. |
| Export | The extension itself exports with the project; Godot's known GDExtension-script export dependency issue (#119702) can require an explicit `include_filter`/export plugin for `.js` files. |

These are engineering tradeoffs, not blockers: the core question — *can a
GDExtension embed V8 and register a JavaScript script language?* — is answered
**yes**.

## ICU / Intl bridge

The backend-v8 prebuilt is compiled with `v8_enable_i18n_support=false`: V8's own `Intl` is absent and Unicode property escapes such as `\p{Lu}` fail with `Invalid property name`. When CMake finds system ICU and `LIBRAM_WITH_ICU` is ON (the default), `src/icu_bridge.cpp` links `ICU::uc`/`ICU::i18n` into libram and installs an ICU-backed `Intl` into every V8 context (main and workers).

It also rewrites Unicode property escapes (`\p{...}` / `\P{...}`) in compiled source to explicit ICU-derived range classes, because the ICU-less V8 parser rejects them at parse time.

Implemented so far: `Intl.NumberFormat` (locale grouping, currency, percent, min/max fraction digits), `Intl.DateTimeFormat` (dateStyle/timeStyle and numeric field options), `Intl.Collator`, `Intl.PluralRules`, `Intl.RelativeTimeFormat`, `Intl.ListFormat`, `Intl.Segmenter`, basic `Intl.Locale`, plus `String.prototype.localeCompare`, `Number.prototype.toLocaleString` and `Date.prototype.toLocaleString`. This is a practical subset, not full ECMA-402 parity.

Install ICU development files first: `libicu-dev` (Debian/Ubuntu), `libicu-devel` (Fedora), or `brew install icu4c` (macOS), then pass `-DLIBRAM_WITH_ICU=ON`.

## Build

Requirements: CMake 3.24+, Ninja, a C++20 compiler, Python 3, Rust 1.95+
with Cargo (for the Oxc TypeScript bridge), Bun (for the LibramUI bundles), and
a Godot 4.8 editor for testing.

Prebuilt release archives built by [`.github/workflows/build.yml`](.github/workflows/build.yml)
are published on the GitHub Releases page. Download the archive for your
platform, extract its `addons/` folder into the Godot project root, and enable
`res://addons/libram/libram.gdextension` in the project settings.

To build locally:

```bash
# 1. Fetch the puerts/backend-v8 archive (V8 13.6.233.17, 398 MB tar.gz)
mkdir -p .cache/backend-v8
curl -L -o .cache/backend-v8.tar.gz \
  https://github.com/puerts/backend-v8/releases/download/V8_13.6.233.17__260903/v8_bin_13.6.233.17.tar.gz
tar -xzf .cache/backend-v8.tar.gz -C .cache/backend-v8

# 2. Build LibramUI bundles and generate src/svelte_embedded.gen.h
(cd libram_ui && bun install && bun run build)

# 3. Build (godot-cpp is fetched and pinned automatically)
#    Linux x86_64: Lib/Linux/libwee8.a; use the matching Lib/<platform> path.
cmake -S . -B ./build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DV8_INCLUDE_DIR=$PWD/.cache/backend-v8/v8_13.6.233.17/Inc \
  -DV8_LIBRARY=$PWD/.cache/backend-v8/v8_13.6.233.17/Lib/Linux/libwee8.a
cmake --build ./build -j

# 4. Install into the game project
cmake --install ./build --prefix addon
# This writes bin/liblibram.linux.x64.so and libram.gdextension.
```

On Windows use the `Lib/Win64MD/wee8.lib` archive: its /MD runtime matches
CMake's default MSVC runtime (`CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL`).
backend-v8 is built with pointer compression and the sandbox disabled — do not
define `V8_COMPRESS_POINTERS` or `V8_ENABLE_SANDBOX`.


Then enable the addon by adding this line to `godot/.godot/extension_list.cfg` (the
editor normally writes it when the extension is discovered, but a headless
project may need it explicitly):

```text
res://addons/libram/libram.gdextension
```

Run the standalone JS/TypeScript test project:

```bash
bash tests/run_tests.sh
# or one test:
godot --headless --path tests --script res://tests/libram_smoke.gd
```

The test project links `tests/addons/libram` to the development
addon in `addon`.

## Architecture

- `src/v8_engine.cpp` — one V8 platform/isolate/context; Variant ↔ JS value
  conversion; the `godot` global object; dynamic Godot object wrappers using
  V8 named-property interceptors (methods become callable JS functions, properties
  read/write through `Object::get`/`Object::set`).
- `src/javascript.cpp` — the `JavaScript` singleton exposed to GDScript/C#.
- `src/script_language.cpp` — `JavaScriptLanguage : ScriptLanguageExtension`,
  `JavaScriptScript : ScriptExtension`, the `GDExtensionScriptInstanceInfo3`
  callbacks, and `.js` / `.ts` resource loader/saver.
- `src/ts_bridge.cpp` — C++ wrapper around the Oxc TypeScript transform.
- `tsbridge/` — Rust crate using `oxc_parser`, `oxc_transformer`, and
  `oxc_codegen` to produce JavaScript and source maps, plus the small
  GDScript-style decorator lowering pass.
- `src/register_types.cpp` — extension entry point and Scene-level registration.

### JavaScript object API

Inside any evaluated JavaScript or `.js` script:

| Expression | Meaning |
| --- | --- |
| `godot.create("Node2D")` | instantiate a Godot class |
| `new godot.Node2D()` / `new Node2D()` | construct a Godot class (`new` form) |
| `node instanceof godot.Node` | class-hierarchy check (including native subclasses) |
| `node.get_class()`, `node.class_name`, `node.prototype.name` | Godot class name string |
| `godot.load("res://x.tscn")` | `ResourceLoader.load` |
| `godot.singleton("Engine")` | engine singleton lookup |
| `godot.signal<(value: string) => void>()` | typed signal field; `.emit()`, `.connect(fn)`, `.disconnect(fn)` |
| `js.eval_file("res://x.js")` | evaluates an ES module and returns its default export |
| `js.reload_script("res://x.ts")` | reloads a script and rebinds live instances (HMR) |
| `js.reload_all()` | reloads every live `.js` / `.ts` script (HMR) |
| `js.get_source_map("res://x.ts")` | returns the generated TypeScript source map JSON |
| `obj.get_name()`, `obj.name`, `obj.name = "x"` | dynamic method/property access |
| `godot.Vector2(1, 2)`, `godot.Color(1,0,0)` | typed value constructors |
| `console.log(...)`, `print(...)` | Godot console |

TypeScript signal fields use `godot.signal`; the field name becomes the Godot
signal name and the generic callback signature types `.emit(...)`:

```ts
readonly test_signal = godot.signal<(value: string) => void>();
this.test_signal.connect((value) => console.log(value));
this.test_signal.emit("hello");
```

## Svelte integration (project demo)

The Svelte compiler, renderer, and internal runtime are built from
`libram_ui/` (`bun build.ts`) and embedded into the extension
binary as the internal modules `__svelte-compiler__`, `__svelte-renderer__`, and
`__svelte-internal__` (generated `src/svelte_embedded.gen.h`). The compiler's
`svelte/internal/*` imports resolve to `__svelte-internal__` automatically —
there are no runtime files to ship for these.

- `.svelte` files are compiled on demand by the module loader,
  they are registered as their own `SvelteLanguage` with a built-in Svelte
  component template.
- Svelte event attributes use Godot signal names: `on_pressed`, `on_button_down`,
  `on_mouse_entered`, ... connect to the corresponding `Signal` on the element.
- `SvelteControl` is a native Control class registered by the extension, with an
  exported `svelte_file` field; it compiles the component and mounts it with the
  custom renderer.
- `godot/demo/demo.tscn` is the main scene demo.
- `libram_ui/svelte-elements.d.ts` defines the `godotHTML` Svelte typings
  namespace (selected by the tsconfig `svelteOptions.namespace` setting) with
  every Godot Control subclass as a lowercase Svelte element (`<control>`,
  `<vboxcontainer>`, `<label>`, ...), so element attributes type-check as the
  corresponding Godot class properties. It replaces Svelte's built-in HTML
  element typings instead of augmenting them.

## License

The extension source is MIT. V8 is covered by its BSD-style license
(`LICENSES/v8-LICENSE`). Oxc is MIT-licensed; its notice is in
`LICENSES/oxc-LICENSE`. Ship those licenses with any binary.
