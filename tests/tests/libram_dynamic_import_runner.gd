extends SceneTree

func _init() -> void:
	var js = Engine.get_singleton("JavaScript")
	js.eval("globalThis.__libram_dynamic_value = null; import('res://tests/libram_ts_lib.ts').then(m => { globalThis.__libram_dynamic_value = m.TS_VALUE; });")
	await process_frame
	await process_frame
	print("Libram dynamic import value: ", js.get_global("__libram_dynamic_value"))
	print("Libram dynamic import error: ", js.get_last_error())
	quit(0)
