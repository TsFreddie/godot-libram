extends SceneTree

func _init() -> void:
	var node = load("res://tests/libram_godot_import_test.tscn").instantiate()
	get_root().add_child(node)
	await process_frame
	print("godot module result: ", node.result)
	print("godot module position: ", node.position)
	quit(0)
