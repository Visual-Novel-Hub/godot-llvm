extends RefCounted

var effects := 0

func positive(n: int) -> bool:
	assert(n > 0, "positive input required")
	return n > 0

func bump() -> int:
	effects += 1
	return effects

func check_effects(limit: int) -> int:
	assert(bump() <= limit, "counter " + str(bump()))
	return 42

func debug_stop(n: int) -> int:
	var result := n + 1
	breakpoint
	return result

func explicit_numbers(x: float, y: int, b: bool) -> float:
	return float(int(x)) + y * 0.5 + float(b) + int(bool(x))

func implicit_numbers(x: int) -> float:
	var wide: float = x
	@warning_ignore("narrowing_conversion")
	var narrow: int = wide - 0.75
	return narrow

func truncate_number(value: float) -> int:
	return int(value)

func strict_int(value: Variant) -> int:
	var number: int = value
	return number

func convert_variant(value: Variant) -> float:
	var typed: float = value
	return typed

func conversions() -> bool:
	var text: Variant = "17"
	var name_value: StringName = &"value"
	var converted: String = name_value
	var vec: Variant = Vector2i(1, 2)
	var as_vec: Vector2 = vec
	var array := PackedInt32Array([1, 2, 3])
	var unpacked: Array = array
	return int(text) == 17 and converted == "value" and as_vec == Vector2(1, 2) and unpacked[2] == 3 and convert_variant(7) == 7.0

func check_all() -> bool:
	var edge_results := []
	for value in [NAN, INF, -INF, -0.0, -3.75, -9223372036854775808.0, 9223372036854775808.0]:
		edge_results.append(truncate_number(value))
	print("CONVERSION_EDGES ", edge_results)
	if not positive(2) or check_effects(1) != 42 or debug_stop(8) != 9:
		return false
	if effects != (2 if OS.is_debug_build() else 0):
		return false
	return explicit_numbers(-4.75, 5, true) == 0.5 and implicit_numbers(6) == 5.0 and conversions()
