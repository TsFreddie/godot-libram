extends SceneTree

const IMPORT_TEST_PATH := "user://libram_enums_import_test.js"

var failures := 0

func check(name: String, ok: bool, detail := "") -> void:
	print("enums ", name, ": ", "OK" if ok else "FAIL", " ", detail)
	if not ok:
		failures += 1

func _init() -> void:
	var js = Engine.get_singleton("JavaScript")

	# 1. Global enums & flat constants on `godot`
	check("godot.Key.KEY_MENU", js.eval("godot.Key.KEY_MENU === 4194370") == true)
	check("godot.Key.KEY_CTRL", js.eval("godot.Key.KEY_CTRL === 4194326") == true)
	check("godot.KEY_MENU", js.eval("godot.KEY_MENU === 4194370") == true)
	check("godot.MouseButton.MOUSE_BUTTON_RIGHT", js.eval("godot.MouseButton.MOUSE_BUTTON_RIGHT === 2") == true)
	check("godot.MOUSE_BUTTON_RIGHT", js.eval("godot.MOUSE_BUTTON_RIGHT === 2") == true)
	check("godot.HorizontalAlignment", js.eval("godot.HorizontalAlignment.HORIZONTAL_ALIGNMENT_CENTER === 1") == true)
	check("godot.Error.OK", js.eval("godot.Error.OK === 0") == true)
	check("godot.Variant.Type.TYPE_STRING", js.eval("godot.Variant.Type.TYPE_STRING === 4") == true)
	check("godot.Variant.Operator.OP_EQUAL", js.eval("godot.Variant.Operator.OP_EQUAL === 0") == true)

	# 2. JS built-in Error is NOT shadowed
	check("JS Error unshadowed", js.eval("new Error('ok') instanceof Error && Error !== godot.Error") == true)

	# 3. Class-scoped flat constants & nested enums
	check("Control.SIZE_EXPAND_FILL", js.eval("godot.Control.SIZE_EXPAND_FILL === 3") == true)
	check("Control.SizeFlags.SIZE_EXPAND_FILL", js.eval("godot.Control.SizeFlags.SIZE_EXPAND_FILL === 3") == true)
	check("Control.MouseFilter.MOUSE_FILTER_IGNORE", js.eval("godot.Control.MouseFilter.MOUSE_FILTER_IGNORE === 2") == true)
	check("Node.NOTIFICATION_READY", js.eval("godot.Node.NOTIFICATION_READY === 13") == true)

	# 4. Subclass static inheritance
	check("Button.SIZE_EXPAND_FILL", js.eval("godot.Button.SIZE_EXPAND_FILL === 3") == true)
	check("Button.SizeFlags.SIZE_EXPAND_FILL", js.eval("godot.Button.SizeFlags.SIZE_EXPAND_FILL === 3") == true)

	# 5. Singleton constants & enums
	check("Input.MOUSE_MODE_CAPTURED", js.eval("godot.Input.MOUSE_MODE_CAPTURED === 2") == true)
	check("Input.MouseMode.MOUSE_MODE_CAPTURED", js.eval("godot.Input.MouseMode.MOUSE_MODE_CAPTURED === 2") == true)
	check("DisplayServer.WINDOW_MODE_FULLSCREEN", js.eval("godot.DisplayServer.WINDOW_MODE_FULLSCREEN === 3") == true)

	# 6. 64-bit bitfield precision
	check("RenderingServer 64-bit", js.eval("godot.RenderingServer.ARRAY_FLAG_FORMAT_VERSION_2 === 34359738368") == true)

	# 7. Named ES module imports from "godot"
	var file := FileAccess.open(IMPORT_TEST_PATH, FileAccess.WRITE)
	file.store_string("""import { Key, MouseButton, Error as GodotError, Variant, KEY_MENU, Control, Button, Input } from "godot";
export default (
	Key.KEY_MENU === 4194370 &&
	MouseButton.MOUSE_BUTTON_RIGHT === 2 &&
	GodotError.OK === 0 &&
	Variant.Type.TYPE_STRING === 4 &&
	KEY_MENU === 4194370 &&
	Control.SIZE_EXPAND_FILL === 3 &&
	Button.SizeFlags.SIZE_EXPAND_FILL === 3 &&
	Input.MOUSE_MODE_CAPTURED === 2
);
""")
	file.close()
	var import_ok = js.eval_file(IMPORT_TEST_PATH)
	var import_err = js.get_last_error()
	check("named imports from godot", import_err == "" and import_ok == true, str(import_err))
	DirAccess.remove_absolute(ProjectSettings.globalize_path(IMPORT_TEST_PATH))

	if failures == 0:
		print("enums: PASS")
		quit(0)
	else:
		print("enums: FAIL count=", failures)
		quit(1)
