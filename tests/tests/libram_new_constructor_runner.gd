extends SceneTree

func _init() -> void:
	var js = Engine.get_singleton("JavaScript")
	var result = js.eval("(() => { const n = new godot.Node(); n.name = 'from_new'; const out = n.get_class() + ':' + n.name; n.free(); return out; })()")
	print("Libram new godot.Node: ", result)
	var result2 = js.eval("(() => { const n = new godot.Node2D(); const out = n.get_class(); n.free(); return out; })()")
	print("Libram new godot.Node2D: ", result2)
	if result != "Node:from_new" or result2 != "Node2D":
		quit(1)
		return
	quit(0)
