extends SceneTree

func _init() -> void:
	var packed = load("res://tests/libram_class_test.tscn")
	var node = packed.instantiate()
	var hits := [0]
	node.hit.connect(func() -> void: hits[0] += 1)
	get_root().add_child(node)
	await process_frame
	print("Libram class assigned: ", node.get_script() != null)
	print("Libram class base: ", node.get_script().get_instance_base_type())
	print("Libram class speed: ", node.speed)
	node.speed = 120
	print("Libram class speed after: ", node.speed)
	var before: Vector2 = node.position
	await process_frame
	var after: Vector2 = node.position
	print("Libram class moved: ", after.x > before.x, " delta=", after.x - before.x)
	print("Libram class meta: ", node.get_meta("js_ready", false))
	print("Libram class signal hits: ", hits[0])
	quit(0)
