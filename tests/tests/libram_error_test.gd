extends SceneTree

func _init() -> void:
	var js = Engine.get_singleton("JavaScript")
	print("Libram error test:")
	var result = js.eval("not_defined + 1")
	print("  result=", result)
	print("  last_error=", js.get_last_error())
	var result2 = js.eval("throw new Error('boom')")
	print("  result2=", result2)
	print("  last_error2=", js.get_last_error())
	print("Libram object write: ", js.eval("(() => { const n = godot.create('Node2D'); n.position = godot.Vector2(7, 8); const p = n.position; n.free(); return p.x + ',' + p.y; })()"))
	print("Libram load: ", js.eval("godot.load('res://tests/libram_class_test.js') != null"))
	quit(0)
