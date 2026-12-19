extends SceneTree

const HOT_PATH := "user://libram_hot_reload.js"
const LIB_PATH := "user://libram_hot_lib.js"

var failures := 0

func write_file(path: String, text: String) -> void:
	var file := FileAccess.open(path, FileAccess.WRITE)
	file.store_string(text)
	file.close()

func check(name: String, actual, expected) -> void:
	var ok: bool = actual == expected
	print("hot_reload ", name, ": ", actual, " (expected ", expected, ") ", "OK" if ok else "FAIL")
	if not ok:
		failures += 1

func _init() -> void:
	ProjectSettings.set_setting("libram/hot_reload", true)
	write_file(LIB_PATH, "export const VALUE = 1;\nexport function boost(n) { return n + VALUE; }\n")
	write_file(HOT_PATH, """import { VALUE, boost } from "./libram_hot_lib.js";

export default class HotReloadNode extends Node2D {
  static properties = {
    speed: { type: "float", default: 10 },
    note: { type: "String", default: "old" },
  };

  value() { return 1; }
  boosted() { return boost(20); }
}
""")
	var script = load(HOT_PATH)
	var node = Node2D.new()
	node.set_script(script)
	get_root().add_child(node)
	await process_frame
	node.speed = 42
	node.note = "keep"
	check("initial value", node.value(), 1)
	check("initial import", node.boosted(), 21)
	check("initial property", node.speed, 42)

	# Method-body-only change: state is preserved and the method is replaced.
	write_file(HOT_PATH, """import { VALUE, boost } from "./libram_hot_lib.js";

export default class HotReloadNode extends Node2D {
  static properties = {
    speed: { type: "float", default: 10 },
    note: { type: "String", default: "old" },
  };

  value() { return 2; }
  boosted() { return boost(20); }
}
""")
	var js = Engine.get_singleton("JavaScript")
	check("reload result", js.reload_script(HOT_PATH), true)
	check("changed method", node.value(), 2)
	check("preserved speed", node.speed, 42)
	check("preserved note", node.note, "keep")

	# Imported dependency change: the main module is recompiled against the new lib.
	write_file(LIB_PATH, "export const VALUE = 5;\nexport function boost(n) { return n + VALUE; }\n")
	check("dependency reload result", js.reload_script(HOT_PATH), true)
	check("dependency updated", node.boosted(), 25)
	check("dependency preserved speed", node.speed, 42)

	# Structural change: a new method and a new exported property.
	write_file(HOT_PATH, """import { VALUE, boost } from "./libram_hot_lib.js";

export default class HotReloadNode extends Node2D {
  static properties = {
    speed: { type: "float", default: 10 },
    note: { type: "String", default: "old" },
    extra_prop: { type: "int", default: 3 },
  };

  value() { return 2; }
  boosted() { return boost(20); }
  extra() { return 7; }
}
""")
	check("structural reload result", js.reload_script(HOT_PATH), true)
	check("new method", node.extra(), 7)
	check("new property", node.extra_prop, 3)
	check("structural preserved speed", node.speed, 42)

	# A broken save must not destroy the running script instance.
	write_file(HOT_PATH, "export default class Broken {")
	check("broken reload result", js.reload_script(HOT_PATH), false)
	check("broken reload keeps old code", node.value(), 2)
	check("broken reload keeps state", node.speed, 42)

	# The automatic watcher should pick up a file save without an explicit call.
	write_file(HOT_PATH, """import { VALUE, boost } from "./libram_hot_lib.js";

export default class HotReloadNode extends Node2D {
  static properties = {
    speed: { type: "float", default: 10 },
    note: { type: "String", default: "old" },
    extra_prop: { type: "int", default: 3 },
  };

  value() { return 9; }
  boosted() { return boost(20); }
  extra() { return 7; }
}
""")
	await create_timer(0.6).timeout
	check("auto watcher", node.value(), 9)
	check("auto watcher state", node.speed, 42)

	DirAccess.remove_absolute(ProjectSettings.globalize_path(HOT_PATH))
	DirAccess.remove_absolute(ProjectSettings.globalize_path(LIB_PATH))
	if failures == 0:
		print("hot_reload: PASS")
		quit(0)
	else:
		print("hot_reload: FAIL count=", failures)
		quit(1)
