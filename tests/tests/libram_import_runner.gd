extends SceneTree

func _init() -> void:
	var node = load("res://tests/libram_import_test.tscn").instantiate()
	get_root().add_child(node)
	await process_frame
	print("import result property: ", node.result)
	quit(0)
