extends SceneTree

func _init() -> void:
	print("Libram: starting smoke test")
	var js = Engine.get_singleton("JavaScript")
	print("Libram eval 1+2: ", js.eval("1 + 2"))
	var utf8 = js.eval("'世界 ✓'")
	print("Libram utf8: ", utf8)
	if utf8 != "世界 ✓":
		push_error("Libram UTF-8 round-trip failed")
		quit(1)
		return
	js.set_global("hp", 100)
	print("Libram global hp*2: ", js.eval("hp * 2"))
	var vector = js.eval("godot.Vector2(3, 4)")
	print("Libram Vector2: ", vector, " x=", vector.x, " y=", vector.y)
	print("Libram Node.get_name(): ", js.eval("(() => { const n = godot.create('Node'); n.name = 'Named'; const s = n.get_name(); n.free(); return s; })()"))
	print("Libram engine version info: ", js.eval("godot.Engine.get_version_info().major"))
	print("Libram singleton version info: ", js.eval("godot.singleton('Engine').get_version_info().string"))
	print("Libram last error: ", js.get_last_error())
	quit(0)
