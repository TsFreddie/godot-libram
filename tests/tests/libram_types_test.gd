extends SceneTree

func _init() -> void:
	var js = Engine.get_singleton("JavaScript")
	print("array: ", js.eval("[1, 2, 3].map(x => x * 2).join(',')"))
	js.set_global("data", {"a": 10, "b": "hi"})
	print("dict: ", js.eval("data.a"), " ", js.eval("data.b"))
	js.set_global("arr", [1, 2, 3])
	print("array global: ", js.eval("arr.reduce((a, b) => a + b, 0)"))
	print("dict result: ", js.eval("({x: 1, y: 2})"))
	quit(0)
