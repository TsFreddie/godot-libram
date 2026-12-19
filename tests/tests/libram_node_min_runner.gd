extends SceneTree

func _init() -> void:
	var node = load("res://tests/libram_node_min.tscn").instantiate()
	get_root().add_child(node)
	await process_frame
	print("Node class base: ", node.get_script().get_instance_base_type())
	print("Node class note: ", node.note)
	print("Node class meta: ", node.get_meta("node_class_ready", false))
	quit(0)
