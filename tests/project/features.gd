extends "res://fallback.gd"

signal advanced(value: int)

const META_CODES: Dictionary[String, int] = {"seed": 42}
const Other = preload("res://fallback.gd")

var total: int = 0
var deliveries: Array[int] = []
var dispatch_b9: int = 42
static var shared_total: int = 1

func change(amount: int = 2, extra: int = 3) -> void:
	total += amount
	shared_total += extra

static func read_total() -> int:
	return shared_total

static func accumulate_shared(n: int) -> int:
	var before := shared_total
	for i in n:
		shared_total += i
	var result := shared_total
	shared_total = before
	return result

func constant_math(n: int) -> int:
	@warning_ignore("integer_division")
	return ((n / 3) << 2) + n % 3 + (n >> 1)

func arithmetic(a: int, b: int) -> bool:
	@warning_ignore("integer_division")
	var quotient := a / b
	return quotient == -3 and a % b == -1 and b ** 3 == 8 and (b << 3) == 16 and (a >> 1) == -4

func vectors(v: float) -> bool:
	var a := Vector2(v, 2)
	a.x += 1
	var b := Vector3(v, 2, 3)
	var c := Vector4(v, 2, 3, 4)
	return Transform2D.IDENTITY.translated(a) * a == a * 2 and Transform3D(Basis.IDENTITY, b) * b == b * 2 and c.dot(c) == 30

func collections(n: int) -> Variant:
	var xs: Array[int] = [n, 2]
	xs.append(3)
	xs[0] += 1
	var d: Dictionary[String, int] = {"a": xs[0]}
	d["b"] = xs[-1]
	var sum := 0
	for k in d:
		sum += d[k]
	for i in range(7, 0, -2):
		if i == 5:
			continue
		if i == 1:
			break
		sum += i
	return [sum, d]

func classify(value: Variant) -> String:
	match value:
		[var n, {"a": var a, ..}]:
			return str(n) if a == 5 else "bad"
		"hello", "world":
			return value.to_upper()
		_:
			return "other"

func closures(n: int) -> int:
	var with_self := func(x: int) -> int: return x + total + n
	var pair := [func(x: int) -> int: return x + 1, func(x: int) -> int: return x + 2]
	return with_self.call(n) + pair[0].call(n) * 10 + pair[1].call(n)

func objects(node: Node) -> bool:
	var obj: Variant = node
	var ref: WeakRef = weakref(obj)
	return obj is Node and (obj as Node) == ref.get_ref() and Engine.get_main_loop() == node.get_tree() and is_instance_valid(obj)

func script_types(value: Variant) -> bool:
	var items: Array[Other] = [value as Other]
	var objects_by_name: Dictionary[String, Other] = {"first": items[0]}
	var dynamic: Variant = objects_by_name
	return value is Other and items is Array[Other] and dynamic is Dictionary[String, Other] and dynamic.first == value

func describe(value: String) -> String:
	Globals.increment()
	Globals.counter += 1
	return super.describe(value).to_upper() + String.num_int64(Globals.counter)

func suspended(tree: SceneTree) -> int:
	var result := 0
	for i in range(2):
		await tree.process_frame
		result += i + total
	return result

enum Step { A, B, C, D }

func dispatch_key(value: Variant, flag: bool) -> int:
	match value:
		Step.D, Step.A:
			return 10
		Step.B:
			match value:
				1: return 11
				_: return 99
		Step.C:
			match value:
				2 when flag: return 12
				2: return 22
		_:
			return -1
	return -2

func fast_paths(n: int) -> bool:
	if str(n, 2, 3, 4, 5, 6, 7, 8, 9) != "123456789":
		return false
	if dispatch_key(1.0, true) != -1 or dispatch_key(null, true) != -1 or dispatch_key(2, false) != 22:
		return false
	var seen := 0
	for i in 6:
		match i:
			2, 3: seen += dispatch_key(i, true)
			0: seen += dispatch_key(0, true)
			1: seen += dispatch_key(1, true)
			4: continue
		seen += 1
	for i in -n:
		return false
	if seen != 48:
		return false
	var a := Vector2(n, 2)
	var b := Vector3(n, 2, 3)
	var c := Vector4(n, 2, 3, 4)
	a += a
	b = b * b - b
	c *= 0.5
	if a != Vector2(2, 4) or b != Vector3(0, 2, 6) or c != Vector4(0.5, 1, 1.5, 2):
		return false
	var large := 9007199254740992 + n
	return large > 9007199254740992 and n + 0.5 == 1.5 and n / 2.0 == 0.5

func record_delivery(value: int) -> void:
	deliveries.append(value)

func dispatch_aZ() -> int:
	return 41

func check_dispatch_calls() -> bool:
	# These distinct names have the same DJB2 hash, including the Swiss tag.
	var target: Variant = self
	if &"dispatch_aZ".hash() != &"dispatch_b9".hash():
		return false
	var method: Callable = target.dispatch_aZ
	if target.dispatch_b9 != 42 or target.dispatch_aZ() != 41 or method.call() != 41:
		return false
	# Both the same call site and a saved Callable must see a replacement script.
	var receiver: Variant = RefCounted.new()
	receiver.set_script(Other)
	var saved: Callable = receiver.offset_leaf
	for implementation in [Other, OverrideLeaf, Other]:
		if receiver.get_script() != implementation:
			receiver.set_script(implementation)
		var expected := 20 if implementation == OverrideLeaf else 8
		if receiver.offset_leaf(1) != expected or saved.call(1) != expected:
			return false
	var other := RefCounted.new()
	var items := [null, "a", other, self, self]
	var typed: Array[RefCounted] = [other, self]
	if items.find(self) != 3 or items.find(RefCounted.new()) != -1 or typed.find(self) != 1:
		return false
	var mapping := {"b": 1, "a": 2}
	mapping.merge({"a": 3, "c": 4})
	if mapping.get(&"a", 0) != 2 or mapping.get("missing", 5) != 5 or mapping.keys() != ["b", "a", "c"]:
		return false
	var text := "  λ-one λ-two  "
	text = text.strip_edges().replace("-", "=")
	if not text.begins_with("λ=") or text != "λ=one λ=two":
		return false
	if "res://".path_join(text.trim_prefix("λ=")) != "res://one λ=two":
		return false
	var first := RegEx.create_from_string("λ=(?<word>[a-z]+)")
	var second := RegEx.create_from_string("λ=(?<word>[a-z]+)")
	first.clear()
	if first.is_valid() or not second.is_valid() or second.search(text).get_string("word") != "one":
		return false
	if first.compile("λ=(?<word>[a-z]+)") != OK or first.search_all(text).size() != 2:
		return false
	if first.compile("(", false) == OK or first.is_valid() or second.search(text, 5).get_string(1) != "two":
		return false
	var parent := Node.new()
	var path := "child"
	for i in 2:
		var child := Node.new()
		child.name = path
		parent.add_child(child)
		var found := parent.has_node(path) and parent.get_node(path) == child
		child.free()
		if not found or parent.get_node_or_null(path) != null:
			parent.free()
			return false
	parent.free()
	advanced.connect(record_delivery)
	if not advanced.is_connected(record_delivery):
		return false
	advanced.emit(1)
	if emit_signal("advanced", 2) != OK:
		return false
	call_deferred("record_delivery", 3)
	record_delivery.call_deferred(4)
	return deliveries == [1, 2]

class Referenced:
	signal pinged(value: int)
	var pings := 0

	static func joined(a: Variant, b: Variant) -> String:
		return str(a) + str(b)

	func ping(value: int) -> int:
		pings += 1
		return value + 1

	func triple(a: Variant, b: Variant, c: Variant) -> Array:
		return [a, b, c]

	func call_triple() -> Variant:
		return triple(1, "x", ping(1))

	func references() -> Array:
		return [ping, pinged]

class Shadowing extends Referenced:
	# Reached before the base class members, so it hides the inherited method.
	func _get(property: StringName) -> Variant:
		return 5 if property == &"ping" else null

	func triple(a: Variant, b: Variant, c: Variant) -> Array:
		return [c, b, a]

class Intercepted extends Node:
	var writes: Array[String] = []

	func _get(property: StringName) -> Variant:
		return "intercepted" if property == &"editor_description" else null

	func _set(property: StringName, value: Variant) -> bool:
		if property == &"process_priority":
			writes.append(str(value))
			return true
		return false

class Labelled extends Node:
	var tag := 3

func check_known_targets() -> bool:
	# Calls on self, including overrides, and static calls through a class.
	var plain := Referenced.new()
	var shadow: Variant = Shadowing.new()
	if plain.call_triple() != [1, "x", 2] or shadow.call_triple() != [2, "x", 1] or plain.pings != 1 or shadow.pings != 1:
		return false
	if Referenced.joined(1, "z") != "1z" or OverrideLeaf.new().virtual_offset(1) != 20 or Other.new().virtual_offset(1) != 8:
		return false
	# A method or signal named on self, unless a subclass _get claims it first.
	var refs := plain.references()
	var hidden: Array = shadow.references()
	if not refs[0] is Callable or refs[0].call(4) != 5 or not refs[1] is Signal or hidden[0] != 5 or not hidden[1] is Signal:
		return false
	var heard: Array[int] = []
	var listener := func(value: int) -> void: heard.append(value)
	var signal_ref: Variant = refs[1]
	if signal_ref.connect(listener, CONNECT_ONE_SHOT) != OK:
		return false
	plain.pinged.emit(1)
	plain.pinged.emit(2)
	signal_ref.connect(listener)
	signal_ref.disconnect(listener)
	plain.pinged.emit(3)
	var bound: Variant = refs[0].bind(6)
	if heard != [1] or bound.call() != 7 or signal_ref.is_connected(listener):
		return false
	# Engine classes and methods reached by name on untyped receivers.
	var made: Array = [Node.new(), RefCounted.new(), Timer.new()]
	var receiver: Variant = made[0]
	var child: Variant = made[2]
	receiver.set_name("engine")
	receiver.add_child(child)
	receiver.call("set_name", "called")
	child.set_wait_time(0.25)
	var engine_ok: bool = receiver.get_name() == &"called" and receiver.get_child_count() == 1 \
			and child.get_wait_time() == 0.25 and made[1].get_class() == "RefCounted"
	receiver.free()
	if not engine_ok:
		return false
	# Native properties of scripted objects unless the script intercepts them.
	var labelled: Variant = Labelled.new()
	var intercepted: Variant = Intercepted.new()
	labelled.process_priority = 4
	labelled.tag = 9
	labelled.editor_description = "plain"
	intercepted.process_priority = 6
	intercepted.editor_description = "kept"
	var scripted_ok: bool = labelled.process_priority == 4 and labelled.tag == 9 and labelled.editor_description == "plain" \
			and intercepted.process_priority == 0 and intercepted.writes == ["6"] and intercepted.editor_description == "intercepted"
	labelled.free()
	intercepted.free()
	return scripted_ok

func features(node: Node) -> bool:
	if not fast_paths(1) or not check_compact() or not check_math() or not check_optimized():
		return false
	change()
	change(4)
	change(1, 5)
	if total != 7 or read_total() != 12 or closures(3) != 58:
		return false
	if constant_math(-7) != -13 or not arithmetic(-7, 2) or not vectors(1.0) or not objects(node):
		return false
	if classify(collections(4)) != "18" or classify("hello") != "HELLO" or classify(null) != "other":
		return false
	if not script_types(self) or describe(" ok ") != "OK12":
		return false
	if not check_dispatch_calls() or not check_known_targets():
		return false
	var resumed := await suspended(node.get_tree())
	return resumed == 15 and deliveries == [1, 2, 3, 4]

enum Hue { RED, GREEN, BLUE }
enum Offset { LOW = -128, HIGH = 127 }
enum Wide { BEGIN = 256, END = 65535 }
enum SignedWide { LOW = -40000, HIGH = 40000 }
enum Huge { BIG = 4294967296 }

func hue_number(x: Hue) -> int:
	return int(x)

func hue_box(x: Hue) -> Variant:
	return x

func hue_unbox(x: Variant) -> Hue:
	return x as Hue

func hue_next(x: Hue) -> int:
	return x + 1

func offset_number(x: Offset) -> int:
	return x as int

func wide_number(x: Wide) -> int:
	return x

func signed_number(x: SignedWide) -> int:
	return x

func huge_number(x: Huge) -> int:
	return x

func variant_kind(x: Variant) -> int:
	return typeof(x)

func vector_chain(x: Vector3, y: Vector3, scale: float) -> Vector3:
	return (x + y) * scale - y

func vector_loop(x: Vector4, n: int) -> Vector4:
	var step := Vector4(1,2,3,4)
	for i in n:
		if i == 1: continue
		if i > 3: break
		x = (x + step) * 2.0 - step
	return x

func check_compact() -> bool:
	var boxed: Variant = hue_box(Hue.GREEN)
	if variant_kind(boxed) != TYPE_INT or variant_kind("a") != TYPE_STRING or variant_kind(null) != TYPE_NIL:
		return false
	if hue_number(hue_unbox(boxed)) != 1 or hue_next(Hue.BLUE) != 3:
		return false
	if offset_number(Offset.LOW) != -128 or wide_number(Wide.END) != 65535:
		return false
	if signed_number(SignedWide.LOW) != -40000 or huge_number(Huge.BIG) != 4294967296:
		return false
	for value in [-1, 0, 2, 255, 256, 4294967297]:
		if hue_unbox(value) != value or call("hue_number", value) != value or call("hue_next", value) != value + 1:
			return false
	if signed_pair(SignedPair.L) != -129 or unsigned_code(Codes.END) != 4294967295:
		return false
	if vector_parts(4.0, 2.0) != Vector2(-3, -1):
		return false
	if vector_mixed(Vector3(1,2,3), Vector3(3,2,1), 0.5) != Vector3(-1,0,1):
		return false
	if vector_chain(Vector3(1,2,3), Vector3(3,2,1), 0.5) != Vector3(-1,0,1):
		return false
	return vector_loop(Vector4.ZERO, 7) == Vector4(7,14,21,28) and vector_loop(Vector4.ONE, -1) == Vector4.ONE

func vector_parts(x: float, y: float) -> Vector2:
	var v := Vector2(x, y)
	v.x = v.y + x
	return -v / 2.0

func vector_mixed(x: Vector3, y: Vector3, scale: float) -> Vector3:
	total += 1
	var v := (x + y) * scale - y
	total -= 1
	return v

enum SignedPair { L = -129, R = 32767 }
enum Codes { START = 65536, END = 4294967295 }

func signed_pair(x: SignedPair) -> int:
	return x

func unsigned_code(x: Codes) -> int:
	return x

func scalar_limits(x: int, y: int) -> int:
	return clampi(absi(x) + signi(x), mini(x, y), maxi(x, y))

func scalar_mix(x: float, y: float, w: float) -> float:
	var t := clampf(inverse_lerp(x, y, w), 0.0, 1.0)
	var v := lerpf(x, y, t)
	return move_toward(v, maxf(x, y), minf(absf(y - x), 0.5))

func scalar_angles(x: float) -> float:
	var a := deg_to_rad(x)
	return rad_to_deg(atan2(sin(a), cos(a))) + atan(tan(a)) + asin(x) + acos(x)

func scalar_rounding(x: float) -> float:
	return floorf(x) + ceilf(x) + roundf(x) + signf(x) + fmod(x, 2.0)

func scalar_power(x: float, y: float) -> float:
	return sqrt(x ** y) + pow(x, y) + log(exp(x))

func scalar_class(x: float) -> bool:
	return is_nan(x) or (is_inf(x) and not is_finite(x))

func scalar_reduce(a: Vector3, b: Vector3) -> float:
	return a.dot(b) + (a - b).length_squared() + b.length() + a.distance_to(b) + b.distance_squared_to(a)

func frame_math(x: Variant, dt: float, rate: float) -> float:
	total += 1
	var value := clampf(x + dt * rate, 0.0, 100.0)
	if value * 2.0 >= 100.0:
		value -= 1.0
	total -= 1
	return value

func frame_integer(x: int, divisor: int, shift: int) -> int:
	@warning_ignore("integer_division")
	return ((x / divisor) << shift) + (x % divisor)

func build_transform(x: Vector3, y: Vector3, z: Vector3, origin: Vector3) -> Transform3D:
	return Transform3D(Basis(x, y, z), origin)

func shape_array(rects: Array[Rect2], enabled: Array[bool]) -> float:
	var result := 0.0
	for r in rects:
		result += r.size.x
	for flag in enabled:
		if flag:
			result *= 2.0
	return result

func shape_sum(rect: Rect2, box: AABB, rotation: Quaternion, plane: Plane) -> float:
	const BOUNDS := Rect2(1, 2, 3, 4)
	var size := rect.size
	size.x += box.position.y
	return size.x + box.size.z + rotation.w + plane.normal.y + plane.d + BOUNDS.size.y

func apply_transform(t: Transform2D, b: Basis, m: Transform3D, v: Vector3) -> Vector3:
	var p := t * Vector2(2, 3)
	return b * v + m * v + m.origin + b.y + Vector3(p.x, p.y, 0)

func check_math() -> bool:
	if shape_array([Rect2(0,0,3,2), Rect2(1,2,4,0)], [true, false, true]) != 28.0:
		return false
	if accumulate_shared(4) != shared_total + 6:
		return false
	if shape_sum(Rect2(1,2,3,4), AABB(Vector3(1,2,3), Vector3(4,5,6)), Quaternion.IDENTITY, Plane(Vector3.UP, 7)) != 24.0:
		return false
	if scalar_integer_power(-3, 3, 2.5) != -19 or scalar_integer_power(2, -2, -2.5) != -8:
		return false
	if not frame_extrema(5.0, -2.0):
		return false
	var basis := Basis(Vector3(1,2,3), Vector3(4,5,6), Vector3(7,8,9))
	var t := Transform2D(Vector2(1,2), Vector2(3,4), Vector2(5,6))
	if build_transform(basis.x, basis.y, basis.z, Vector3.ONE) != Transform3D(basis, Vector3.ONE):
		return false
	if apply_transform(t, basis, Transform3D(basis, Vector3(1,2,3)), Vector3(1,2,3)) != Vector3(82,103,96):
		return false
	if not frame_transforms(t, basis, Transform3D(basis, Vector3(1,2,3)), Vector3(1,2,3)):
		return false
	if scalar_direction(Vector3.ZERO, Vector3.ONE) != 0.0 or scalar_direction(Vector3.RIGHT, Vector3.RIGHT) != 0.0:
		return false
	if not is_equal_approx(scalar_direction(Vector3.RIGHT, Vector3(4,4,0)), 0.6):
		return false
	if scalar_limits(-7, 5) != 5 or scalar_limits(2, 8) != 3:
		return false
	if scalar_mix(2, 10, 4) != 4.5 or scalar_mix(2, 10, 18) != 10:
		return false
	if not is_equal_approx(scalar_angles(45), 45.0 + PI * 0.75):
		return false
	if scalar_rounding(-2.5) != -9.5 or not is_equal_approx(scalar_power(4, 2), 24.0):
		return false
	if not scalar_class(NAN) or not scalar_class(-INF) or scalar_class(0.0):
		return false
	if scalar_reduce(Vector3(3, 0, 0), Vector3(0, 4, 0)) != 59.0:
		return false
	var before := total
	if frame_math(48.0, 0.5, 6.0) != 50.0 or frame_math(2, 0.5, 6.0) != 5.0 or before != total:
		return false
	return frame_integer(-7, 2, 3) == -25 and frame_integer(7, -1, 2) == -28

func scalar_direction(a: Vector3, b: Vector3) -> float:
	return a.normalized().dot(a.direction_to(b))

func frame_transforms(t: Transform2D, b: Basis, m: Transform3D, v: Vector3) -> bool:
	var a := t * Vector2(2, 3) + Vector2.ONE
	var rotated := b * v
	var translated := m * v + Vector3.ONE
	return a == Vector2(17, 23) and rotated == Vector3(30, 36, 42) and translated == Vector3(32, 39, 46)

func scalar_integer_power(x: int, n: int, y: float) -> int:
	return x ** n + roundi(y) + floori(y) + ceili(y)

func frame_extrema(x: float, y: float) -> bool:
	var a: Variant = max(x, y, -10.0)
	var b: Variant = min(x, y, 10.0)
	var c: Variant = clamp(x, 8.0, 3.0)
	return a == 5.0 and b == -2.0 and c == 3.0 and abs(y) == 2.0 and sign(y) == -1.0 and min(x, -2) is int

class OverrideLeaf extends Other:
	func offset_leaf(x: int) -> int:
		return x + 19

static func local_leaf(x: float) -> float:
	return x - 1.0

static func linked_math(x: float) -> float:
	return Other.scale_leaf(local_leaf(x), 2.0) + 1.0

func guarded_leaf(obj: Other, n: int) -> int:
	return obj.offset_leaf(n) + 2

func packed_energy(xs: PackedVector3Array) -> float:
	var result := 0.0
	for v: Vector3 in xs:
		result += v.dot(v)
	return result

func packed_sum(xs: PackedInt32Array) -> int:
	var result := 0
	for v: int in xs:
		if v == -1:
			continue
		result += v
	return result

func packed_float(xs: PackedFloat32Array) -> float:
	var result := 0.0
	for v: float in xs:
		result += v
	return result

func local_chain(x: float, rate: float) -> float:
	total += 1
	var speed := x * rate
	var distance := speed * 0.5
	var output := distance + x
	total -= 1
	return output

func variant_chain(x: Variant, y: Variant) -> Variant:
	return (x + y) * 2

func copy_slots(values: Array) -> bool:
	var src: Variant
	var dst: Variant
	for value: Variant in values:
		src = value
		dst = src
		src = null
		if not is_same(dst, value):
			return false
	return true

func literal_contains(key: Variant) -> bool:
	return key in [-5, 0, 9, 9, 9223372036854775807]

func detach_and_read() -> Variant:
	total = 42
	set_script(null)
	return total

func follow_point(origin: Vector3, goal: Variant, step: float) -> Vector3:
	return origin.move_toward(goal, step)

func check_motion(n: float) -> bool:
	var goal := Vector3(n, 0, 0)
	if follow_point(Vector3.ZERO, goal, 2.) != Vector3(2, 0, 0):
		return false
	# The target needs a Godot conversion, so the vector guard must fall back.
	if follow_point(Vector3.ZERO, Vector3i(5, 0, 0), 2.) != Vector3(2, 0, 0):
		return false
	if follow_point(goal, goal, -2.) != goal or follow_point(Vector3.ZERO, goal, n) != goal:
		return false
	if follow_point(Vector3.ZERO, goal, -1.) != Vector3.LEFT:
		return false
	var tiny := Vector2(n * 0.000001, 0)
	if Vector2.ZERO.move_toward(tiny, 0.) != tiny:
		return false
	Input.action_press("ui_right")
	var pressed := Input.is_action_pressed("ui_right")
	var input := Input.get_vector("ui_left", "ui_right", "ui_up", "ui_down")
	var explicit := Input.get_vector("ui_left", "ui_right", "ui_up", "ui_down", -1.)
	Input.action_release("ui_right")
	if not pressed or input != Vector2.RIGHT or input != explicit:
		return false
	var node := Node3D.new()
	node.position = goal
	node.rotate_y(0.5)
	var expected := Basis(Vector3.UP, 0.5)
	var ok := node.basis.is_equal_approx(expected) and node.transform.origin == goal
	node.transform = Transform3D(Basis.IDENTITY, Vector3.ZERO)
	node.basis = expected
	node.scale = Vector3.ONE * 2
	ok = ok and node.position == Vector3.ZERO and node.scale.is_equal_approx(Vector3.ONE * 2)
	node.free()
	var material := ShaderMaterial.new()
	material.set_shader_parameter("strength", n)
	var dynamic_name: Variant = "strength"
	ok = ok and material.get_shader_parameter(dynamic_name) == n
	material.set_shader_parameter(dynamic_name, n + 1.)
	return ok and material.get_shader_parameter(&"strength") == n + 1.

func check_specializations(n: int) -> bool:
	var samples := PackedFloat32Array([1.0, 2.0])
	var original := samples.duplicate()
	var count := 0
	for i in n:
		if i >= samples.size():
			break
		samples[i] += 1.0
		count += samples.size()
	if count != 4 or samples[-1] != 3.0 or original[-1] != 2.0:
		return false
	# Mutating another reference changes the next iteration's length.
	var alias := samples
	count = 0
	for i in 3:
		count += samples.size()
		alias.append(0.0)
	if count != 9:
		return false
	var items: Array[int] = [1, 2]
	var same := items
	count = 0
	while count < items.size():
		count += 1
		same.pop_back()
	if count != 1:
		return false
	if not literal_contains(-5) or literal_contains(8) or literal_contains("9"):
		return false
	if not literal_contains(9223372036854775807) or n not in [3, 5, 7]:
		return false
	var saved := [3, 5, 7]
	saved[0] = n
	if saved[0] != n or saved.size() != 3:
		return false
	if "Счёт %% %04d%%" % -n != "Счёт % -005%" or "%3d" % n != "  5" or "%+d" % n != "+5":
		return false
	var smallest: int = -9223372036854775807 - (n - 4)
	if "%d" % smallest != "-9223372036854775808" or ("%65d" % n).length() != 65:
		return false
	var ints: Array[int] = []
	if ints.min() != null or not ints.is_empty():
		return false
	ints.append(smallest)
	ints.push_back(n)
	var numbers: Array[float] = [3., -7., 8.]
	var copied := numbers.duplicate()
	numbers[0] = 100.
	var other := Other.new()
	var before := total
	other = null
	return before == total and ints.min() == smallest and ints.max() == n and copied.max() == 8. and numbers.min() == -7.

func check_optimized() -> bool:
	var word := "пыль"
	var suffix: Variant = "ца"
	word += suffix
	if word != "пыльца" or "ыль" not in word or "ла" in word:
		return false
	word += word
	suffix = &"пыльцапыльца"
	if word != suffix or word + "!" != "пыльцапыльца!":
		return false
	var props: Dictionary = {"rate": 1.5, "mask": 6, "tint": Color(0.5, 1, 0.5)}
	if "mask" not in props or "rate" not in props.keys() or "missing" in PackedStringArray(["rate"]):
		return false
	props["velocity"] = Vector2(3, -1)
	var drift: Vector2 = props["velocity"] * 2.0
	if drift != Vector2(6, -2):
		return false
	for scale: Variant in [2.0, 2]:
		var point: Vector2 = Vector2.ONE + props["velocity"] * scale * 0.5
		if point != Vector2(4, 0):
			return false
	var value: float = props["rate"] * 4.0
	var tint: Color = Color(1, 0.5, 1) * props["tint"]
	if value != 6.0 or (props["mask"] & 3) != 2 or tint != Color(0.5, 0.5, 0.5):
		return false
	if not check_specializations(5) or not check_motion(5.):
		return false
	if scaled_point_at([Vector3.ONE, Vector3(3, 4, 5)], -1) != Vector3(6, 8, 10):
		return false
	if packed_length_squared_at(PackedVector3Array([Vector3.ONE, Vector3(2, 3, 4)]), 1) != 29.0:
		return false
	var pairs: Dictionary[int, int] = {23: 3, 5: 4}
	var alias_pairs := pairs
	if ordered_dict_sum(pairs) != 128:
		return false
	alias_pairs[23] = 4
	if ordered_dict_sum(pairs) != 135:
		return false
	pairs.clear()
	if ordered_dict_sum(pairs) != 5:
		return false
	if typed_vector_energy([Vector2(3,4)], [Vector4(1,2,3,4), Vector4.ONE]) != 59.0:
		return false
	if not copy_slots([Vector4.ONE, false, true, Vector3(1, 2, 3), -1, 2.5, Vector2.ONE,
			null, "managed", 42, {"key": 1}, [3], Other.new(), Vector4.ZERO]):
		return false
	if not check_dictionaries():
		return false
	var a: Array[int] = [3, 4, -5]
	var empty: Array[int] = []
	var grow: Array[int] = [2, 5]
	var points: Array[Vector3] = [Vector3(1,2,3), Vector3(3,4,0)]
	var weights: Array[float] = [2.0, 0.25]
	if typed_sum(a) != -2 or typed_sum(empty) != 0 or typed_energy(points, weights) != 19.5:
		return false
	if resized_array(grow) != 21 or grow.size() != 3:
		return false
	if frame_accumulator(2.0, 7) != 24.0 or frame_accumulator(-3.0, 0) != -2.0:
		return false
	if branch_chain(2, 4) != 50 or branch_chain(-2, 4) != -26:
		return false
	if packed_numbers(PackedByteArray([255, 0]), PackedInt64Array([-200]), PackedFloat64Array([0.75])) != 55.75:
		return false
	if packed_vectors(PackedVector2Array([Vector2(3,4)]), PackedVector4Array([Vector4(1,2,3,4)])) != 55.0:
		return false
	if linked_math(5.0) != 11.0 or guarded_leaf(Other.new(), 4) != 13 or guarded_leaf(OverrideLeaf.new(), 4) != 25:
		return false
	if packed_sum(PackedInt32Array([-1, 5, -12])) != -7 or packed_sum(PackedInt32Array()) != 0:
		return false
	if packed_energy(PackedVector3Array([Vector3(1,2,3), Vector3(2,3,4)])) != 43.0:
		return false
	if packed_float(PackedFloat32Array([0.25, -0.5, 0.125])) != -0.125:
		return false
	var xs := PackedByteArray([255, 0, 5])
	var ys := xs
	var snapshot := xs.duplicate()
	xs[0] = 3
	if snapshot[0] != 255 or ys[0] != 3 or xs[-1] != 5 or xs[0] != 3:
		return false
	if local_chain(4, 3) != 10 or variant_chain(7, 4) != 22 or variant_chain(0.25, 2) != 4.5:
		return false
	if variant_chain(7, 0.5) != 15.0 or variant_chain(7.5, 0.25) != 15.5:
		return false
	if variant_chain(Vector3.ONE, Vector3.RIGHT) != Vector3(4,2,2) or variant_chain(Vector4.ONE, Vector4.ZERO) != Vector4.ONE * 2:
		return false
	if variant_chain(Vector2.ONE, Vector2.RIGHT) != Vector2(4,2):
		return false
	var node := Node3D.new()
	node.position = Vector3(1, 2, 3)
	node.position.y += 4.0
	node.set_visible(false)
	var ok := node.position == Vector3(1, 6, 3) and not node.is_visible()
	node.free()
	return ok

func packed_numbers(a: PackedByteArray, b: PackedInt64Array, c: PackedFloat64Array) -> float:
	var result := 0.0
	for v: int in a:
		result += v
	for v: int in b:
		result += v
	for v: float in c:
		result += v
	return result

func packed_vectors(a: PackedVector2Array, b: PackedVector4Array) -> float:
	var result := 0.0
	for v: Vector2 in a:
		result += v.length_squared()
	for v: Vector4 in b:
		result += v.length_squared()
	return result

func branch_chain(x: float, y: float) -> float:
	total += 1
	var amount := x * y
	if amount > 0.0:
		amount = amount + y
	else:
		amount = amount - x
	var adjusted := amount * y + x
	total -= 1
	return adjusted

func typed_sum(items: Array[int]) -> int:
	var result := 0
	for n: int in items:
		if n == 4:
			continue
		result += n
	return result

func typed_energy(items: Array[Vector3], weights: Array[float]) -> float:
	var result := 0.0
	for v: Vector3 in items:
		result += v.dot(v)
	for weight: float in weights:
		result *= weight
	return result

func resized_array(items: Array[int]) -> int:
	var result := 0
	for n in items:
		if items.size() == 2:
			items.append(7)
		result += n
	return result + items[-1]

func frame_accumulator(x: float, count: int) -> float:
	total += 1
	var value := x + 1.0
	for i in count:
		if i == 2:
			continue
		value = value * 2.0
		if i == 3:
			break
	total -= 1
	return value

# The positive keys force both fingerprint collisions and a second group.
const CODES: Dictionary[int, int] = {
	89: 607,
	486: 3386,
	575: 4009,
	883: 6165,
	972: 6788,
	1369: 9567,
	1458: 10190,
	1766: 12346,
	1855: 12969,
	2252: 15748,
	2341: 16371,
	2649: 18527,
	2738: 19150,
	3135: 21929,
	3224: 22552,
	3532: 24708,
	3621: 25331,
	4018: 28110,
	4415: 30889,
	4504: 31512,
	-7: -12345678901234,
	0: 0,
}

func frozen_read(k: int) -> int:
	return CODES.get(k, -42)

func frozen_contains(k: int) -> bool:
	return CODES.has(k)

func frozen_index(k: int) -> int:
	return CODES[k] + 1

func vector_score(table: Dictionary[String, Vector3], k: String) -> float:
	return table[k].length_squared() + 1.0

func check_dictionaries() -> bool:
	for k in CODES:
		var expected := 0 if k == 0 else (-12345678901234 if k == -7 else k * 7 - 16)
		if not frozen_contains(k) or frozen_read(k) != expected or frozen_index(k) != expected + 1:
			return false
	if frozen_contains(-9) or frozen_read(-9) != -42:
		return false
	var vectors: Dictionary[String, Vector3] = {"one": Vector3(1, 2, 3)}
	if vector_score(vectors, "one") != 15.0:
		return false
	var d: Dictionary[int, int] = {4: 5, 2: 10}
	var alias := d
	var clone := d.duplicate()
	d[4] = d[4] * 2
	if alias[4] != 10 or clone[4] != 5 or d.get(3, -9) != -9 or d.get(3) != null:
		return false
	if d.size() != 2 or d.is_empty() or not d.has(4) or d.has(3):
		return false
	var order := 0
	for k: int in d:
		order = order * 10 + k
	if order != 42:
		return false
	var mixed: Dictionary[String, Variant] = {"n": null}
	for value: Variant in [3, 0.25, Vector2.LEFT, Color.RED, [42], "text", null]:
		mixed["n"] = value
		var actual: Variant = mixed["n"]
		if typeof(actual) != typeof(value) or actual != value:
			return false
	return mixed.has("n") and mixed.get("n", 7) == null and mixed.get("x", 7) == 7

func dictionary_error(mode: String) -> int:
	var d: Dictionary[int, int] = {5: 11}
	if mode == "missing":
		return d[77]
	if mode == "readonly":
		d.make_read_only()
		d[5] = 12
	else:
		var invalid: Variant = "wrong"
		d[5] = invalid
	return d[5]

const BENCH_MAP: Dictionary[int, int] = {
	0: 5, 1: 8, 2: 11, 3: 14, 4: 17, 5: 20, 6: 23, 7: 26,
	8: 29, 9: 32, 10: 35, 11: 38, 12: 41, 13: 44, 14: 47, 15: 50,
	16: 53, 17: 56, 18: 59, 19: 62, 20: 65, 21: 68, 22: 71, 23: 74,
	24: 77, 25: 80, 26: 83, 27: 86, 28: 89, 29: 92, 30: 95, 31: 98,
	32: 101, 33: 104, 34: 107, 35: 110, 36: 113, 37: 116, 38: 119, 39: 122,
	40: 125, 41: 128, 42: 131, 43: 134, 44: 137, 45: 140, 46: 143, 47: 146,
	48: 149, 49: 152, 50: 155, 51: 158, 52: 161, 53: 164, 54: 167, 55: 170,
	56: 173, 57: 176, 58: 179, 59: 182, 60: 185, 61: 188, 62: 191, 63: 194,
	64: 197, 65: 200, 66: 203, 67: 206, 68: 209, 69: 212, 70: 215, 71: 218,
	72: 221, 73: 224, 74: 227, 75: 230, 76: 233, 77: 236, 78: 239, 79: 242,
	80: 245, 81: 248, 82: 251, 83: 254, 84: 257, 85: 260, 86: 263, 87: 266,
	88: 269, 89: 272, 90: 275, 91: 278, 92: 281, 93: 284, 94: 287, 95: 290,
	96: 293, 97: 296, 98: 299, 99: 302, 100: 305, 101: 308, 102: 311, 103: 314,
	104: 317, 105: 320, 106: 323, 107: 326, 108: 329, 109: 332, 110: 335, 111: 338,
	112: 341, 113: 344, 114: 347, 115: 350, 116: 353, 117: 356, 118: 359, 119: 362,
	120: 365, 121: 368, 122: 371, 123: 374, 124: 377, 125: 380, 126: 383, 127: 386,
}

func bench_dictionary() -> void:
	var regular := BENCH_MAP
	for trial in range(-2, 10):
		for step in 2:
			var frozen := ((trial + step) & 1) == 0
			var total_value := 0
			var start := Time.get_ticks_usec()
			if frozen:
				for i in 200000:
					total_value += int(BENCH_MAP.get((i * 73) & 255, -1))
			else:
				for i in 200000:
					total_value += int(regular.get((i * 73) & 255, -1))
			var elapsed := Time.get_ticks_usec() - start
			if trial >= 0:
				print("DICT_BENCH ", trial, " ", int(frozen), " ", elapsed, " ", total_value)

func ordered_dict_sum(data: Dictionary[int, int]) -> int:
	var result := data.size()
	for key: int in data:
		if data.has(key):
			result = result * 7 + data.get(key, -100)
	return result + data.get(-1, 5)

func typed_vector_energy(a: Array[Vector2], b: Array[Vector4]) -> float:
	var result := 0.0
	for v: Vector2 in a:
		result += v.length_squared()
	for v: Vector4 in b:
		result += v.dot(v)
	return result

func scaled_point_at(points: Array[Vector3], k: int) -> Vector3:
	return points[k] * 2.0

func packed_length_squared_at(points: PackedVector3Array, k: int) -> float:
	return points[k].length_squared()

func unwrap(value: Variant) -> Variant:
	if value is Array:
		return super.unwrap(value)
	return 42

static func folded_chain() -> int:
	var v := Other.move_if(Vector3(3, 0, 0), Other.flip(false))
	return int(v.x)

func resolved_self(x: int) -> int:
	return add_pair(x, 4)

func parent_offset(x: int) -> int:
	return super.offset_leaf(x)

func check_direct_calls() -> bool:
	var box := AABB(Vector3.ONE, Vector3(2, 3, 4))
	if Other.copy_box(box) != box or Other.move_if(Vector3.ONE, false) != Vector3.ONE:
		return false
	if folded_chain() != 7 or resolved_self(3) != 7 or parent_offset(3) != 10:
		return false
	if Other.countdown(4) != 4 or OverrideLeaf.new().virtual_offset(3) != 22:
		return false
	return virtual_offset(3) == 10

class TailOverride extends Other:
	func recursive_instance(n: int) -> int:
		return 90 + n

	func enter_recursive() -> int:
		return super.recursive_instance(3)

	func tail_instance(n: int, acc: int) -> int:
		return acc + 100

	func second_step(n: int, acc: int) -> int:
		return acc + 200

	func enter_base() -> int:
		return super.tail_instance(2, 3)

static func check_tails(n: int) -> bool:
	var expected := (n * (n + 1)) >> 1
	if Other.countdown(n) != n or Other.sum_to(n) != expected or Other.factorial(12) != 479001600:
		return false
	if Other.fibonacci(12) != 144 or TailOverride.new().enter_recursive() != -89:
		return false
	var state := {}
	var a: Array[int] = [3]
	var b: Array[int] = [8]
	if Other.frame_swap(n + 1, state, a, b) != 8 or state[0] != 1:
		return false
	if not Other.retain_local(3, state) or state[0].get_ref() != null:
		return false
	if not Other.retain_array(3, state) or state[0].get_ref() != null:
		return false
	var steps := mini(n, 100000)
	var path: Array[int] = []
	if Other.unwind(steps, path) != steps or path.size() != steps:
		return false
	for i in steps:
		if path[i] != i * 2 + 3:
			return false
	if Other.new().recursive_instance(steps) != steps >> 1 or Other.mixed_a(steps) != steps >> 1:
		return false
	if Other.tail_sum(n, 0) != expected or Other.new().tail_instance(n, 0) != expected:
		return false
	if not Other.tail_even(n) or not Other.tail_odd(n + 1) or Other.tail_odd(n):
		return false
	if Other.tail_swap(n + 1, Vector3.RIGHT, Vector3.UP) != Vector3.UP:
		return false
	if Other.new().first_step(n, 0) != n + (n >> 1):
		return false
	if TailOverride.new().first_step(2, 0) != 201:
		return false
	return TailOverride.new().enter_base() == 105 and Other.mixed_a(6) == 3
