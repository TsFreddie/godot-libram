extends SceneTree

func _init() -> void:
	var node = load("res://tests/libram_inherit_test.tscn").instantiate()
	get_root().add_child(node)
	await process_frame
	print("inherit base: ", node.get_script().get_instance_base_type())
	print("inherit base meta: ", node.get_meta("base_ready", false))
	print("inherit child meta: ", node.get_meta("child_ready", false))
	quit(0)
