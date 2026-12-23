extends SceneTree

const CYCLE_A := "user://libram_cycle_a.js"
const CYCLE_B := "user://libram_cycle_b.js"
const BARREL_TS := "user://libram_graph_barrel.ts"
const CHILD_A := "user://libram_graph_child_a.svelte"
const CHILD_B := "user://libram_graph_child_b.svelte"
const ROOT_SVELTE := "user://libram_graph_root.svelte"

var failures := 0

func write_file(path: String, text: String) -> void:
	var file := FileAccess.open(path, FileAccess.WRITE)
	file.store_string(text)
	file.close()

func remove_if_exists(path: String) -> void:
	var abs_path := ProjectSettings.globalize_path(path)
	if FileAccess.file_exists(path):
		DirAccess.remove_absolute(abs_path)

func check(name: String, ok: bool, detail := "") -> void:
	print("module_graph ", name, ": ", "OK" if ok else "FAIL", " ", detail)
	if not ok:
		failures += 1

func _init() -> void:
	var js = Engine.get_singleton("JavaScript")

	# 1. EventTarget global check
	var et_type = js.eval("typeof EventTarget")
	var et_instance = js.eval("({}) instanceof EventTarget")
	check("EventTarget typeof", et_type == "function", str(et_type))
	check("EventTarget instanceof", et_instance == false, str(et_instance))

	# 2. Circular ES module imports
	write_file(CYCLE_A, """import { valueB } from "./libram_cycle_b.js";
export function valueA() { return 10; }
export function combined() { return valueA() + valueB(); }
export default combined();
""")
	write_file(CYCLE_B, """import { valueA } from "./libram_cycle_a.js";
export function valueB() { return 32; }
export function callA() { return valueA(); }
""")
	var cycle_result = js.eval_file(CYCLE_A)
	var cycle_error = js.get_last_error()
	check("circular import no error", cycle_error == "", str(cycle_error))
	check("circular import value", cycle_result == 42, str(cycle_result))

	# 3. Root .svelte importing a .ts barrel that re-exports multiple .svelte children
	write_file(CHILD_A, """<script lang="ts">
	let { label = "Alpha" } = $props();
</script>
<label>{label}</label>
""")
	write_file(CHILD_B, """<script lang="ts">
	let { label = "Beta" } = $props();
</script>
<label>{label}</label>
""")
	write_file(BARREL_TS, """export { default as ChildA } from "./libram_graph_child_a.svelte";
export { default as ChildB } from "./libram_graph_child_b.svelte";
""")
	write_file(ROOT_SVELTE, """<script lang="ts">
	import { ChildA, ChildB } from "./libram_graph_barrel.ts";
</script>
<vboxcontainer name="RootBox" theme_override_constants-separation={14}>
	<ChildA label="First" />
	<ChildB label="Second" />
</vboxcontainer>
""")

	var host: Control = ClassDB.instantiate("SvelteControl")
	get_root().add_child(host)
	host.set("svelte_file", ROOT_SVELTE)
	await process_frame
	await process_frame

	var labels := []
	for child in host.find_children("*", "Label", true, false):
		labels.append((child as Label).text)
	check("svelte barrel mount labels", labels.size() == 2 and labels.has("First") and labels.has("Second"), str(labels))

	var root_box := host.find_child("RootBox", true, false) as VBoxContainer
	check("theme_override dash mapping", root_box != null and root_box.has_theme_constant_override("separation") and root_box.get_theme_constant("separation") == 14, str(root_box.get_theme_constant("separation") if root_box != null else -1))

	host.queue_free()
	await process_frame

	remove_if_exists(CYCLE_A)
	remove_if_exists(CYCLE_B)
	remove_if_exists(BARREL_TS)
	remove_if_exists(CHILD_A)
	remove_if_exists(CHILD_B)
	remove_if_exists(ROOT_SVELTE)

	if failures == 0:
		print("module_graph: PASS")
		quit(0)
	else:
		print("module_graph: FAIL count=", failures)
		quit(1)
