extends RefCounted

func echo_ref(value: Node) -> Node:
	return value

func via_lambda(n: int) -> int:
	var add := func(x: int) -> int: return x + 1
	return add.call(n)

func describe(value: String) -> String:
	return value.strip_edges()

static func scale_leaf(x: float, factor: float) -> float:
	return x * factor + 2.0

func offset_leaf(x: int) -> int:
	return x + 7

func unwrap(value: Variant) -> Variant:
	match typeof(value):
		TYPE_ARRAY:
			return unwrap(value[0])
		_:
			return value

func virtual_offset(x: int) -> int:
	return offset_leaf(x)

func add_pair(a: int, b: int) -> int:
	return a + b

static func move_if(v: Vector3, enabled: bool) -> Vector3:
	if enabled:
		return shift_twice(v)
	return v

static func shift_twice(v: Vector3) -> Vector3:
	return shift_once(shift_once(v))

static func shift_once(v: Vector3) -> Vector3:
	return v + Vector3(2, 1, 0)

static func flip(value: bool) -> bool:
	return not value

static func copy_box(box: AABB) -> AABB:
	return box

static func countdown(x: int) -> int:
	if x <= 0:
		return 0
	return countdown(x - 1) + 1
