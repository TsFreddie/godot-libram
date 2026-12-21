extends SceneTree

func _fail(message: String) -> void:
	push_error("Libram ICU bridge: " + message)
	quit(1)

func _init() -> void:
	var js = Engine.get_singleton("JavaScript")
	if js.eval("typeof Intl") != "object":
		_fail("Intl is not installed")
		return
	if js.eval("new Intl.NumberFormat('en-US').format(1234.5)") != "1,234.5":
		_fail("NumberFormat en-US")
		return
	if js.eval("new Intl.NumberFormat('de-DE').format(1234.5)") != "1.234,5":
		_fail("NumberFormat de-DE")
		return
	if js.eval("new Intl.DateTimeFormat('en-US').format(new Date(0))") != "1/1/1970":
		_fail("DateTimeFormat default")
		return
	if js.eval("new Intl.Collator('en').compare('a', 'b')") >= 0:
		_fail("Collator compare")
		return
	if js.eval("new Intl.PluralRules('en-US').select(2)") != "other":
		_fail("PluralRules select")
		return
	if js.eval("new Intl.ListFormat('en').format(['a', 'b', 'c'])") != "a, b, and c":
		_fail("ListFormat")
		return
	if js.eval("'A'.match(/^\\p{Lu}$/u) !== null") != true:
		_fail("Unicode property escape")
		return
	print("Libram ICU bridge: OK")
	quit(0)
