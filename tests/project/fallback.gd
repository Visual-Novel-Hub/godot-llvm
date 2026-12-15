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
