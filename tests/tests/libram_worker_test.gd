extends SceneTree

var failures := 0

func check(name: String, actual, expected) -> void:
	var ok: bool = actual == expected
	print("worker ", name, ": ", actual, " (expected ", expected, ") ", "OK" if ok else "FAIL")
	if not ok:
		failures += 1

func wait_for(js, name: String, loop_count := 600) -> String:
	for i in range(loop_count):
		await process_frame
		var value = js.get_global(name)
		if value != null and String(value) != "pending":
			return String(value)
	return "timeout"

func _init() -> void:
	var js = Engine.get_singleton("JavaScript")
	js.set_global("__worker_main_secret", 5)
	js.eval("""
	globalThis.__worker_result = "pending";
	globalThis.__worker_error = "";
	try {
		const w = new Worker("res://tests/libram_worker_child.js");
		w.onmessage = (e) => { globalThis.__worker_result = String(e.data); w.terminate(); };
		w.postMessage({ value: 21 });
	} catch (e) { globalThis.__worker_error = String(e); globalThis.__worker_result = "error"; }
	""")
	var result = await wait_for(js, "__worker_result")
	check("message result", result, "42")
	js.eval("""
	globalThis.__worker_listener_result = \"pending\";
	const wl = new Worker(\"res://tests/libram_worker_child.js\");
	wl.addEventListener(\"message\", (e) => { globalThis.__worker_listener_result = String(e.data); wl.terminate(); });
	wl.postMessage({ value: 7 });
	""")
	var listener_result = await wait_for(js, "__worker_listener_result")
	check("addEventListener", listener_result, "14")
	var w_global = js.eval("typeof globalThis.__worker_secret_read")
	check("isolated globals", w_global, "undefined")
	js.eval("""
	globalThis.__worker_result2 = "pending";
	const w2 = new Worker("res://tests/libram_worker_child.js");
	globalThis.__worker_secret_read = undefined;
	w2.onmessage = (e) => { globalThis.__worker_result2 = String(e.data); w2.terminate(); };
	w2.postMessage({ value: 10, probe: true });
	""")
	var result2 = await wait_for(js, "__worker_result2")
	check("second worker", result2, "20")
	js.eval("""
	globalThis.__sab = new SharedArrayBuffer(16);
	globalThis.__sab_view = new Int32Array(globalThis.__sab);
	globalThis.__sab_result = "pending";
	const w3 = new Worker("res://tests/libram_worker_sab.js");
	w3.onmessage = (e) => { globalThis.__sab_result = String(e.data); w3.terminate(); };
	w3.postMessage({ buf: globalThis.__sab });
	""")
	var sab_result = await wait_for(js, "__sab_result")
	check("shared result", sab_result, "stored")
	check("shared memory", int(js.eval("Atomics.load(globalThis.__sab_view, 0)")), 12345)
	js.eval("""
	globalThis.__remove_count = 0;
	globalThis.__remove_result = "pending";
	const wr = new Worker("res://tests/libram_worker_child.js");
	const removed = (e) => { globalThis.__remove_count = globalThis.__remove_count + 1; };
	wr.addEventListener("message", removed);
	wr.removeEventListener("message", removed);
	wr.onmessage = (e) => { globalThis.__remove_result = String(e.data); wr.terminate(); };
	wr.postMessage({ value: 6 });
	""")
	var remove_result = await wait_for(js, "__remove_result")
	check("removeEventListener result", remove_result, "12")
	check("removeEventListener count", int(js.eval("globalThis.__remove_count")), 0)

	js.eval("""
	globalThis.__transfer_value = new ArrayBuffer(4);
	new Int32Array(globalThis.__transfer_value)[0] = 123;
	globalThis.__transfer_result = "pending";
	const wt = new Worker("res://tests/libram_worker_transfer.js");
	wt.onmessage = (e) => { globalThis.__transfer_result = String(e.data); wt.terminate(); };
	wt.postMessage({ buffer: globalThis.__transfer_value }, [globalThis.__transfer_value]);
	""")
	var transfer_result = await wait_for(js, "__transfer_result")
	check("transfer result", transfer_result, "123")
	check("transfer detached", int(js.eval("globalThis.__transfer_value.byteLength")), 0)

	js.eval("""
	globalThis.__worker_error_result = "pending";
	const we = new Worker("res://tests/libram_worker_error.js");
	we.onerror = (e) => { globalThis.__worker_error_result = String(e.message); we.terminate(); };
	we.postMessage({});
	""")
	var error_result = await wait_for(js, "__worker_error_result")
	check("onerror result", "ok" if String(error_result).contains("boom-worker") else error_result, "ok")

	js.eval("""
	globalThis.__data_result = "pending";
	const dataSrc = encodeURIComponent("self.onmessage = (e) => self.postMessage(String(Number(e.data) + 1));");
	const wd = new Worker("data:text/javascript," + dataSrc);
	wd.onmessage = (e) => { globalThis.__data_result = String(e.data); wd.terminate(); };
	wd.postMessage(41);
	""")
	var data_result = await wait_for(js, "__data_result")
	check("data url worker", data_result, "42")

	js.eval("""
	globalThis.__data_b64_result = "pending";
	const wb = new Worker("data:text/javascript;base64,c2VsZi5vbm1lc3NhZ2UgPSAoZSkgPT4gc2VsZi5wb3N0TWVzc2FnZShTdHJpbmcoZS5kYXRhICogMikpOw==");
	wb.onmessage = (e) => { globalThis.__data_b64_result = String(e.data); wb.terminate(); };
	wb.postMessage(21);
	""")
	var data_b64_result = await wait_for(js, "__data_b64_result")
	check("data url base64 worker", data_b64_result, "42")

	js.eval("import('res://tests/libram_worker_relative.js').then((m) => m.start())")
	var relative_result = await wait_for(js, "__relative_result")
	check("relative worker", relative_result, "16")

	if failures > 0:
		quit(1)
	else:
		quit(0)
