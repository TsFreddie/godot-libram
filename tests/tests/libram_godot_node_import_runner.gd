extends SceneTree

func _init() -> void:
	var node = load("res://tests/libram_godot_node_import.tscn").instantiate()
	get_root().add_child(node)
	await process_frame
	print("imported Node base: ", node.get_script().get_instance_base_type())
	print("imported Node meta: ", node.get_meta("imported_node_ready", false))
	quit(0)
