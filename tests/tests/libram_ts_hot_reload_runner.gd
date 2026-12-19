extends SceneTree

const PATH := "user://libram_ts_hot.ts"

func write_source(text: String) -> void:
	var file := FileAccess.open(PATH, FileAccess.WRITE)
	file.store_string(text)
	file.close()

func _init() -> void:
	write_source("""import { Node } from "godot";

export default class TSReload extends Node {
  @Export({
    type: "float",
    default: 10,
  })
  speed: number = 10;

  value(): number {
    return 1;
  }
}
""")
	var node = Node.new()
	node.set_script(load(PATH))
	get_root().add_child(node)
	await process_frame
	node.speed = 42
	print("ts_hot initial: ", node.value(), " speed=", node.speed)
	write_source("""import { Node } from "godot";

export default class TSReload extends Node {
  @Export({
    type: "float",
    default: 10,
  })
  speed: number = 10;

  value(): number {
    return 2;
  }
}
""")
	var ok = Engine.get_singleton("JavaScript").reload_script(PATH)
	print("ts_hot reload: ", ok, " value=", node.value(), " speed=", node.speed)
	DirAccess.remove_absolute(ProjectSettings.globalize_path(PATH))
	if ok and node.value() == 2 and node.speed == 42:
		print("ts_hot: PASS")
		quit(0)
	else:
		print("ts_hot: FAIL")
		quit(1)
