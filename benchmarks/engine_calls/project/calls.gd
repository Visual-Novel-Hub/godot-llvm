extends Node

const COUNT := 200000
signal tick(by: float)
var ticks := 0.0

func _ready():
	var spatial := Node3D.new()
	var planar := Node2D.new()
	add_child(spatial)
	add_child(planar)
	planar.set_z_index(3)
	planar.set_meta("key", 1)
	planar.add_child(Node.new())
	planar.get_child(0).owner = planar
	tick.connect(_on_tick)
	for trial in 8:
		spatial.transform = Transform3D(Basis.IDENTITY, Vector3(1, 2, 3))
		planar.transform = Transform2D.IDENTITY
		var times := PackedInt64Array([Time.get_ticks_usec()])
		var a := read_vector(spatial, COUNT)
		times.push_back(Time.get_ticks_usec())
		var b := read_integer(planar, COUNT)
		times.push_back(Time.get_ticks_usec())
		var c := read_flag(planar, COUNT)
		times.push_back(Time.get_ticks_usec())
		write_vector(spatial, COUNT)
		times.push_back(Time.get_ticks_usec())
		turn(spatial, COUNT)
		times.push_back(Time.get_ticks_usec())
		shift(planar, COUNT)
		times.push_back(Time.get_ticks_usec())
		steer(planar, COUNT)
		times.push_back(Time.get_ticks_usec())
		var d := read_property(spatial, COUNT)
		times.push_back(Time.get_ticks_usec())
		write_property(planar, COUNT)
		times.push_back(Time.get_ticks_usec())
		var e := name_argument(planar, COUNT)
		times.push_back(Time.get_ticks_usec())
		var g := object_argument(self, planar, COUNT)
		times.push_back(Time.get_ticks_usec())
		var h := object_result(planar, COUNT)
		times.push_back(Time.get_ticks_usec())
		var l := name_property(planar, COUNT)
		times.push_back(Time.get_ticks_usec())
		var m := object_property(planar.get_child(0), planar, COUNT)
		times.push_back(Time.get_ticks_usec())
		text_property(planar, COUNT)
		times.push_back(Time.get_ticks_usec())
		var o := static_method(COUNT)
		times.push_back(Time.get_ticks_usec())
		var p := untyped(planar, COUNT)
		times.push_back(Time.get_ticks_usec())
		var q := untyped_script(self, COUNT)
		times.push_back(Time.get_ticks_usec())
		ticks = 0.0
		engine_callback(COUNT)
		times.push_back(Time.get_ticks_usec())
		var k := control(COUNT)
		times.push_back(Time.get_ticks_usec())
		if trial > 0:
			var row := "CALLS"
			for i in range(1, times.size()):
				row += " " + str(times[i] - times[i - 1])
			print(row, " ", a, " ", b, " ", c, " ", d, " ", e, " ", g, " ", h, " ", k, " ", l, " ", m, " ", o, " ", p, " ", q, " ", ticks, " ", spatial.transform, " ", planar.transform)
	spatial.free()
	planar.free()
	get_tree().quit()

func read_vector(node: Node3D, n: int) -> Vector3:
	var sum := Vector3.ONE
	for i in n:
		sum = sum * 0.5 + node.get_position()
	return sum

func read_integer(node: Node2D, n: int) -> int:
	var sum := 0
	for i in n:
		sum += node.get_z_index()
	return sum

func read_flag(node: Node2D, n: int) -> int:
	var sum := 0
	for i in n:
		if node.is_visible():
			sum += i
	return sum

func write_vector(node: Node3D, n: int) -> void:
	var at := Vector3(1, 2, 3)
	for i in n:
		at = at * 0.999 + Vector3(0.001, 0.002, 0.003)
		node.set_position(at)

# The runtime already has a handwritten path for rotate_y.
func turn(node: Node3D, n: int) -> void:
	for i in n:
		node.rotate_y(0.001)

func shift(node: Node2D, n: int) -> void:
	var step := Vector2(0.01, -0.02)
	for i in n:
		node.translate(step)

# A small movement step with several calls per iteration.
func steer(node: Node2D, n: int) -> void:
	var velocity := Vector2(3, 4)
	for i in n:
		var at := node.get_position()
		velocity = velocity * 0.99 - at * 0.01
		node.set_position(at + velocity * 0.016)
		node.rotate(0.001)

func read_property(node: Node3D, n: int) -> Vector3:
	var sum := Vector3.ONE
	for i in n:
		sum = sum * 0.5 + node.position
	return sum

func write_property(node: Node2D, n: int) -> void:
	for i in n:
		node.z_index = i & 7

func name_argument(node: Node, n: int) -> int:
	var sum := 0
	for i in n:
		if node.has_meta("key"):
			sum += i
	return sum

func object_argument(node: Node, child: Node, n: int) -> int:
	var sum := 0
	for i in n:
		if node.is_ancestor_of(child):
			sum += i
	return sum

# The second argument keeps its default.
func object_result(node: Node, n: int) -> int:
	var sum := 0
	for i in n:
		if node.get_child(0) != null:
			sum += i
	return sum

func name_property(node: Node, n: int) -> int:
	var sum := 0
	for i in n:
		if node.name != &"other":
			sum += i
	return sum

func object_property(node: Node, expected: Node, n: int) -> int:
	var sum := 0
	for i in n:
		if node.owner == expected:
			sum += i
	return sum

func text_property(node: Node, n: int) -> void:
	for i in n:
		node.editor_description = "text"

func static_method(n: int) -> int:
	var sum := 0
	for i in n:
		if Thread.is_main_thread():
			sum += i
	return sum

# The compiler does not know the receiver, so the name is looked up.
func untyped(node, n: int) -> int:
	var sum := 0
	for i in n:
		sum += node.get_z_index()
	return sum

func untyped_script(node, n: int) -> float:
	var sum := 0.0
	for i in n:
		sum += node.half(1.0)
	return sum

func half(x: float) -> float:
	return x * 0.5

# The engine calls the script once per signal, as it does for _process.
func engine_callback(n: int) -> void:
	for i in n:
		tick.emit(0.5)

func _on_tick(by: float) -> void:
	ticks += by

# No engine calls.
func control(n: int) -> float:
	var sum := 0.0
	for i in n:
		sum = sum * 0.5 + i
	return sum
