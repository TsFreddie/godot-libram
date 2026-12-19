extends SceneTree

func _init() -> void:
	var packed = load("res://tests/libram_ts_test.tscn")
	var node = packed.instantiate()
	var signal_values: Array = []
	node.test_signal.connect(func(value: String) -> void: signal_values.append(value))
	get_root().add_child(node)
	await process_frame
	print("ts ready: ", node.get_meta("ts_ready", false))
	print("ts value: ", node.get_meta("ts_value", 0))
	print("ts speed: ", node.speed)
	print("ts count: ", node.count)
	for property in node.get_script().get_script_property_list():
		if property.name == "count":
			print("ts count property type: ", property.type)
	print("ts count default: ", node.get_script().get_property_default_value("count"))
	print("ts double: ", node.double_speed())
	print("ts tool: ", node.get_script().is_tool())
	print("ts path: ", node.get_script().get_path())
	print("ts source map: ", Engine.get_singleton("JavaScript").get_source_map("res://tests/libram_ts_test.ts").length())
	print("ts signal values: ", signal_values)
	print("ts signal count: ", node.get_script().get_script_signal_list().size())
	print("ts signal connected: ", node.get_meta("ts_signal_connected", false))
	print("ts instanceof Node: ", node.get_meta("ts_instanceof_node", false))
	print("ts instanceof Control: ", node.get_meta("ts_instanceof_control", true))
	print("ts Node2D instanceof Node: ", node.get_meta("ts_instanceof_node2d_node", false))
	print("ts signal js values: ", node.get_meta("ts_signal_js_values", ""))
	quit(0)
