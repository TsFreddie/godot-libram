# libram Multithreading Feasibility Report

> **Status:** Feasibility report only — no implementation.
> **Date:** 2026-12-20
> **Scope:** libram runtime feature, independent of any game-specific UI architecture.
> **Question:** Can libram support non-isolated multi-threading — ordinary threads that share one JavaScript context and call thread-safe Godot APIs directly, instead of worker isolates with a message channel?

## 1. Short answer

**No for one shared JavaScript heap running concurrently. Yes for a thread API built on multiple V8 isolates plus shared memory — if that is what “non-isolated” means to the caller.**

- V8 does not support parallel JavaScript execution inside one `v8::Isolate`. Its own documentation: an isolate can be entered by at most one thread at any given time; objects from one isolate must not be used in another isolate. `v8::Locker` can hand an isolate between OS threads, but only as a mutex — one thread runs at a time, so it gives no parallel speed-up and still blocks the main thread while a job holds the lock.
- The only way to run JS in parallel in V8 is multiple `v8::Isolate`s, one per thread. Those have separate heaps and globals: ordinary JS objects cannot be shared. What can be shared across them is a `SharedArrayBuffer` backing store (plus Atomics and WebAssembly shared memory) — real shared memory for numeric data, not shared JS object graphs.
- Thread-safe Godot APIs can be called directly from a worker isolate: Godot's docs say most global-scope singletons and servers are thread-safe, while the SceneTree is not. libram would need to make its own wrapper state per-isolate first (today it is one process-global `V8Engine`).

**If “non-isolated” means “no per-app isolation, just threads”, the practical design is:** a libram thread API (`libram.threads`) that spins up one `v8::Isolate` per thread, accepts a module path + serialized/SharedArrayBuffer arguments (not a closure), and exposes the normal `godot` API (thread-safety is the caller’s responsibility, as in GDScript). That is true parallel data processing without requiring a message channel; Workers/postMessage are an optional interface on top. It still has separate JS heaps per thread.

## 2. What V8 actually allows

The bundled V8 headers (`v8-isolate.h`, `v8-locker.h`) are categorical:

> “Isolate represents an isolated instance of the V8 engine. V8 isolates have completely separate states. Objects from one isolate must not be used in other isolates. The embedder can create multiple isolates and use them in parallel in multiple threads. An isolate can be entered by at most one thread at any given time. The Locker/Unlocker API must be used to synchronize.” — `v8-isolate.h`

Consequences:

- **No shared JS heap / shared JS objects.** You cannot pass an object, closure, Promise, module namespace or function from thread A's component to thread B and use it there. `v8::Global`/`v8::Local` handles are isolate- and thread-local.
- **`v8::Locker` is not a solution for parallelism.** It makes it legal for different threads to take turns in one isolate; it is a mutex around the whole isolate. While a worker thread holds the lock, the main thread cannot run any JS (and vice versa). At best this is a single-threaded actor moving between threads; it cannot make two JS computations run at once.
- **`SharedArrayBuffer` is the supported shared-memory primitive.** A `v8::BackingStore` can be wrapped in a `SharedArrayBuffer` in multiple isolates; JS typed arrays view the same bytes and `Atomics.wait/notify` provide synchronization. This is how Web Workers/Wasm threads share data. It works for fixed-size numeric memory (`Int32Array`, `Float64Array`, `WebAssembly.Memory`); not arbitrary JS object graphs. The current libnode/V8 header has `v8::SharedArrayBuffer` and `BackingStore` APIs.
- **No usable shared JS structs in this build.** V8's shared-structs work is experimental and is not exposed by the bundled headers; do not build on it.
- A `v8::Platform` is process-global and safe to share by all isolates (`v8::V8::InitializePlatform`/`V8::Initialize` once at startup). Each thread creates its own isolate and context and enters them on that thread only. V8's platform worker pool already runs compilation/GC tasks internally, but does not run user JS.

## 3. What a libram thread API would look like

### 3.1 API shape: standard `Worker` first, one-shot helper on top

Use the familiar Web Worker programming model rather than invent new thread primitives. It maps directly onto the per-thread isolate model, and developers already know it.

**Primary interface: `Worker`**

```ts
const worker = new Worker("res://workers/search.ts"); // module entry (res:// path)

worker.onmessage = (event) => {
  const hits = event.data; // structured-cloned copy
  // ...
};
worker.postMessage({ query, limit: 25 }); // async; returns immediately
worker.terminate(); // stops the thread
```

Inside `res://workers/search.ts` (runs in its own isolate, on its own thread, with its own `globalThis`):

```ts
self.onmessage = (event) => {
  const { query, limit } = event.data;
  self.postMessage(search(query, limit)); // async, structured-cloned
};
```

- Surface mirrors Web Worker: `new Worker(path, { type: "module" })`, `postMessage(value, transfer?)`, `onmessage` / `addEventListener("message")`, `onerror`, `terminate()`. Worker-side: `self` is the worker global; `self.postMessage`, `self.onmessage`.
- `postMessage` uses structured clone (V8 `ValueSerializer` / `ValueDeserializer`): primitives, arrays, plain objects, Map/Set, ArrayBuffer, typed arrays. Functions, closures, Promises, class instances and Godot Object wrappers are not transferable. ArrayBuffer is copied or listed in `transfer`; `SharedArrayBuffer` is shared by both threads (same backing store, coordinate with `Atomics`).
- Workers have no DOM/Svelte runtime and no shared globals with the main thread. Module imports work normally but the module cache is per-isolate. A worker can import the `godot` module like any other module (thread-safety on the user, §3.3).
- Delivery is asynchronous and ordered per side. Main-thread message callbacks drain with the main microtask tick; each worker has its own loop/microtask drain.
- `worker.request(message, transfer?) -> Promise<reply>` is a small convenience on top (request id), not required; the standard event API is the base.

**Sugar: one-shot task and pool (same core)**

```ts
const result = await libram.threads.run("res://workers/sha256.ts", "hashChunk", data);
const all = await libram.threads.map(rows, "res://workers/score.ts", "scoreRow", { workers: 4 });
```

`run` = create worker → send one message → await reply → terminate. `map` = a fixed worker pool; every worker is still a separate isolate, reused serially (one job at a time). Both are convenience wrappers over the same `Worker` / `MessagePort` machinery — not a different threading model.

**Do not design around closures/shared variables.** `worker.run(() => x + 1)` capturing an outer `x` cannot work: V8 has no shared JS heap. The entry must be a module path + export/handler; data arrives through `postMessage` or `SharedArrayBuffer`.

**No custom interface is needed.** `Worker` is the interface; the only libram-specific pieces are `res://` module loading, the message serializer host, and integration with the main frame loop.

### 3.2 How threads hand off at the C++ layer

- `V8Runtime` (rename the single `V8Engine`): one instance per thread, one isolate and context each. All per-isolate state already on `V8Engine` (`bindings_`, module cache, constructors, source maps, etc.) moves with it; it cannot remain process-global.
- Use `Isolate::SetData` / thread-local storage to recover the owning runtime inside V8 callbacks; remove every `V8Engine::get()` singleton call site.
- V8 platform/init remains process-global. Per-isolate creation on the thread that will use it avoids `Locker` entirely; never enter an isolate from two threads.
- `JavaScriptLanguage::_frame()` currently drains one global microtask queue on the main thread. Each thread needs its own loop/tick (or its own microtask drain), and hot reload/debugger are per-isolate.
- Memory: every worker isolate costs its own heap/GC. Use `v8::ResourceConstraints` to cap it; set a max live thread count.

### 3.3 Thread-safe Godot APIs

Godot’s official Thread-safe APIs guidance (References) says: most global-scope singletons are thread-safe by default and accessing servers from threads is supported (rendering and physics servers require enabling their separate-thread project settings), while **interacting with the active SceneTree is not thread-safe**. Following GDScript’s precedent, libram does not need an allowlist here: expose the normal `godot` module unchanged on worker threads and make thread-safety the caller’s responsibility.

- The contract is documentation only — most Godot APIs do not check their own thread affinity. Calling a non-thread-safe API (a live `Node`/`Control` method, a SceneTree change, a signal connection, ...) is undefined/crashy, exactly as it is in GDScript.
- Users follow Godot’s Thread-safe APIs rules and use `call_deferred` / `set_deferred` for cross-thread SceneTree work.
- This removes an API-classification surface libram would otherwise have to maintain: no `threadSafeGodot` gateway, no allowlist checking.
- What must be per-isolate is libram’s own state: `V8Engine`’s `bindings_`, `class_constructors_`, `module_cache_` (`v8_engine.h:197-213`) and lazy init are unsynchronized singleton maps. These must become per-isolate before any worker call is safe — independent of which Godot APIs are exposed.

## 4. Option comparison

| Design | JS runs concurrently? | Shares ordinary JS objects? | Can call thread-safe Godot APIs? | Cost | Verdict |
| --- | --- | --- | --- | --- | --- |
| Same isolate + `v8::Locker` thread handoff | No — one isolate held by one thread at a time | Yes (but serialized) | Only while lock owned; main blocks | Medium | Not real multithreading; not recommended |
| Per-thread `v8::Isolate` + `SharedArrayBuffer` + Atomics | Yes | No — only shared typed-array bytes | Yes (same as GDScript) | Medium-high | Closest standard “regular threads”; recommended shape |
| Per-thread isolate + serialized args/results | Yes | No | Yes | Medium | Simpler data parallelism if copies are OK |
| Native C++ job on `WorkerThreadPool` without JS | Yes (native) | n/a | Yes | Low | Complementary for pure native work; cannot run user JS |
| One shared JS heap across threads | — | — | — | — | **Not supported by V8; impossible** |

## 5. What this is not / edge notes

- This report is independent of any game-specific UI or app architecture; it covers libram's generic threading capability only.
- “Non-isolated” cannot mean “same JS globals across threads”: V8 gives no concurrent shared heap. It can mean “no per-app orchestration framework” — a plain Worker API with shared memory and explicit isolation per thread.
- A thread isolate is still same-process: a native crash or OOM kills the game. Threads do not give crash containment.
- `SharedArrayBuffer` memory is unprotected; JS code must use Atomics correctly. There is no GC-managed shared object.

## 6. Feasibility verdict

**Feasible and relatively contained** as a libram-only feature, provided the design accepts: (a) one isolate per thread, (b) shared data via SharedArrayBuffer/typed arrays, not shared JS objects, and (c) thread-safety is the caller’s responsibility, same as GDScript. The main prerequisite is a per-isolate `V8Engine` refactor; without it, multiple threads would race on one global isolate's caches. A first useful version is a standard `Worker` interface plus `SharedArrayBuffer` support, with `libram.threads.run` / `map` as small wrappers — no scheduler, no UI.

## 7. References

- V8 header statement: `v8-isolate.h` — “Isolate represents an isolated instance...”
- V8 Locker docs: `v8-locker.h`
- V8 Lockers/threads public copy: https://chromium.googlesource.com/v8/v8/+/18f2636ac7c2eb0a0b5e883813c8cf786bc10119/include/v8.h
- V8 SharedArrayBuffer: https://v8.dev/blog/v8-release-60#sharedarraybuffers
- Godot Thread-safe APIs: https://docs.godotengine.org/en/stable/tutorials/performance/thread_safe_apis.html
- Godot docs source: https://raw.githubusercontent.com/godotengine/godot-docs/master/tutorials/performance/thread_safe_apis.rst
- libram current code: `src/v8_engine.h`, `src/v8_engine.cpp`, `src/script_language.cpp`
