extends Node

func mul_add(a: int, b: int, c: int) -> int:
	return a * b + c

func loops(n: int) -> int:
	var total: int = 0
	var i: int = 0
	while i < n:
		i += 1
		if i == 2:
			continue
		var j: int = 0
		while j < i:
			j += 1
			if j > 3:
				break
			if j == 1:
				total += i
			else:
				total -= 1
	return total

func logic(a: bool, b: bool, x: float) -> bool:
	return a and (b or x > 2.5) or not a and x != x

func fp(x: float, y: float) -> float:
	if x < y:
		return -x * y + 0.25
	return x - y

func digits(n: int) -> int:
	assert(n >= 0)
	return str(n).length()

var visits: int = 0
var active: bool:
	get:
		visits += 1
		return true

func probe() -> bool:
	return active

func guarded(skip: bool, enabled: bool) -> bool:
	return skip or (enabled and probe())

func checked_divide(divisor: int) -> int:
	visits += 1
	@warning_ignore("integer_division")
	return 42 / divisor

func _ready() -> void:
	var original_priority := process_priority
	process_priority = original_priority + 1
	if process_priority != original_priority + 1:
		get_tree().quit(11)
		return
	process_priority = original_priority
	if OS.get_cmdline_user_args().has("test-detached-member"):
		var detached := preload("res://features.gd").new()
		print("DETACHED_RESULT ", detached.detach_and_read() == null)
		get_tree().quit(0)
		return
	if OS.get_cmdline_user_args().has("bench-dictionary"):
		preload("res://features.gd").new().bench_dictionary()
		get_tree().quit(0)
		return
	if OS.get_cmdline_user_args().has("test-dictionary"):
		var instance := preload("res://features.gd").new()
		print("DICT_ERROR ", instance.dictionary_error(OS.get_cmdline_user_args()[-1]))
		get_tree().quit(0)
		return
	var checks := preload("res://checks.gd").new()
	if OS.get_cmdline_user_args().has("test-conversion-error"):
		print("IMPLICIT_RESULT ", checks.strict_int("17"))
		get_tree().quit(0)
		return
	if OS.get_cmdline_user_args().has("test-assert-empty"):
		print("EMPTY_RESULT ", digits(-7))
		get_tree().quit(0)
		return
	if OS.get_cmdline_user_args().has("test-assert-scalar"):
		print("SCALAR_RESULT ", checks.positive(-1))
		get_tree().quit(0)
		return
	if OS.get_cmdline_user_args().has("test-assert-frame"):
		var checked := checks.check_effects(0)
		print("FRAME_RESULT ", checked, " ", checks.effects)
		get_tree().quit(0)
		return
	if not preload("res://initializers.gd").run_initializers(self):
		get_tree().quit(10)
		return
	if not checks.check_all():
		get_tree().quit(9)
		return
	if OS.get_cmdline_user_args().has("test-division-error"):
		var result := checked_divide(0)
		print("GODOT_LLVM_ERROR_PATH ", visits, " ", result)
		get_tree().quit(0)
		return
	var values: Array[int] = [-9223372036854775807 - 1, -7, -1, 0, 1, 9, 9223372036854775807]
	var count := 0
	for a in values:
		for b in values:
			for c in values:
				var result := mul_add(a, b, c)
				if result != a * b + c:
					get_tree().quit(1)
					return
				count += 1
	for a in [false, true]:
		for b in [false, true]:
			for x in [-1.0, 3.0, NAN]:
				if logic(a, b, x) != (a and (b or x > 2.5) or not a and x != x):
					get_tree().quit(2)
					return
	if loops(6) != 11 or loops(0) != 0 or fp(1.5, 2.0) != -2.75 or fp(3.0, 2.0) != 1.0 or digits(1234) != 4:
		get_tree().quit(3)
		return
	if not guarded(true, true) or guarded(false, false) or visits != 0:
		get_tree().quit(4)
		return
	if not guarded(false, true) or visits != 1:
		get_tree().quit(5)
		return
	# Godot prepares non-exact arguments before entering the native body.
	if Callable(self, "mul_add").call(2.0, 3, 5) != 11:
		get_tree().quit(7)
		return
	var ref := preload("res://fallback.gd").new()
	if ref.echo_ref(self) != self or ref.via_lambda(8) != 9:
		get_tree().quit(6)
		return
	var suite := preload("res://features.gd").new()
	if not await suite.features(self):
		get_tree().quit(8)
		return
	print("GODOT_LLVM_PASS ", count, " ", loops(6), " ", digits(1234))
	get_tree().quit(0)
