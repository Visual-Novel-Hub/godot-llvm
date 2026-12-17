extends Node

func mul_add(a: int, b: int, c: int) -> int:
	return a * b + c

func math_samples(seed_value: float, samples: PackedFloat32Array) -> Array:
	# With a fused multiply-add the value at 135/255 wraps to zero.
	var phase := fposmod(seed_value * 7.31 + 0.13, 1.0)
	var peak := 0.0
	for sample in samples:
		peak = maxf(peak, absf(sample))
	var size := samples.size()
	var image := Image.create_empty(size, 2, false, Image.FORMAT_RGBA8)
	var colors: Array[Color] = [Color(seed_value, peak, float(size) / 4.0, 1.0), Color.BLUE]
	image.set_pixel(size - 1, 1, colors[0].lerp(colors[1], seed_value))
	var pixel := image.get_pixel(image.get_width() - 1, image.get_height() - 1)
	var data := {"vertices": PackedVector2Array(), "colors": PackedColorArray()}
	var point := Vector2(peak, samples[-1]).clamp(Vector2.ZERO, Vector2.ONE)
	data.vertices.append(point)
	data.colors.append(pixel)
	var pair := Vector2(seed_value * peak, float(size) * peak)
	var score := int(seed_value * peak + float(size) * peak)
	var rounded := []
	for value: Variant in [-seed_value, size]:
		rounded.append(int(floor(value)))
	return [phase, peak, int(samples[-1] * 32767.0), pixel.to_rgba32(), data.vertices[0], data.colors[0].a, pair, score, rounded]

func color_kernel(colors: PackedColorArray, goal: Color, t: float) -> float:
	var total := 0.0
	for c in colors:
		var mixed := c.lerp(goal, t).lightened(0.125).darkened(0.25)
		total += mixed.get_luminance() * mixed.a
	return total

func tint_color(c: Color, v: Vector3) -> Color:
	var base := Color(v.x, v.y, v.z)
	return (base * c + Color(0.25, 0.0, 0.125, 0.0)).clamp().inverted()

class HookedCard extends Control:
	var writes := 0
	var reads := 0
	var inferred := 0
	var elapsed := 0.125
	var point := Vector2(1.0, -0.5)
	var velocity := Vector2(2.0, 0.25)
	var enabled := true
	var adjusted: int:
		get:
			return inferred + 3
		set(value):
			inferred = value * 2

	func _set(property: StringName, _value: Variant) -> bool:
		if property == &"visible":
			writes += 1
			return true
		return false

	func _get(property: StringName) -> Variant:
		if property == &"modulate":
			reads += 1
			return Color.BLUE
		return null

func weak_reference_samples() -> Array:
	var material := ShaderMaterial.new()
	var key := material.get_instance_id()
	var first: WeakRef = weakref(material)
	var refs: Dictionary = {}
	refs[material.get_instance_id()] = weakref(material)
	var result := [instance_from_id(key) == material, refs.size(), refs[key] != first,
		first.get_ref() == material, refs[key].get_ref() == material]
	material = null
	result.append([first.get_ref() == null, refs[key].get_ref() == null, weakref(null).get_ref() == null])
	var node := Node.new()
	var link: WeakRef = weakref(node)
	result.append([instance_from_id(node.get_instance_id()) == node, link.get_ref() == node])
	node.free()
	result.append(link.get_ref() == null)
	return result

func packed_updates(colors: PackedColorArray, goal: Color, n: int) -> Array:
	var result := []
	var sum := 0.0
	for i in colors.size():
		var c := colors[i]
		colors[i] = c.lerp(goal, 0.25)
		sum += colors[i].g
	result.append([sum, colors])
	var bytes := PackedByteArray([0])
	var ints := PackedInt32Array([0])
	var floats := PackedFloat32Array([0])
	var score := 0
	for i in range(1, n, 2):
		bytes[-1] = 256 + i
		score += bytes[-1]
		ints[0] = 4294967296 - i
		score += ints[0]
		floats[0] = 16777216.0 + i
		sum += floats[0]
	result.append([bytes, ints, floats, score, sum])
	var shared := colors.duplicate()
	colors[0] = goal
	colors.resize(1)
	result.append([colors[0], shared[0]])
	var card := HookedCard.new()
	card.visible = false
	card.position = Vector2(2, 4)
	card.scale = Vector2(0.5, 0.75)
	card.rotation = 0.25
	card.z_index = 5
	result.append([card.visible, card.modulate, card.position, card.scale, card.rotation, card.z_index, card.writes, card.reads])
	var receiver: Variant = card
	result.append([receiver == null, receiver != null, null == receiver, null != receiver])
	# Same name as Globals.inferred, but plain storage instead of a getter.
	for i in 3:
		receiver.inferred = i
		result.append(receiver.inferred)
		card.elapsed += 0.25
		card.point += card.velocity * card.elapsed
		card.enabled = !card.enabled
		card.adjusted += card.inferred
		result.append([card.point, card.elapsed, card.enabled, card.inferred, card.adjusted])
	var weights: Dictionary[String, float] = {"a": 0.75, "b": -2.0}
	var samples := PackedFloat32Array([0.25, 1.5])
	result.append(weights["a"] * samples[0] + weights["b"] * samples[1])
	card.free()
	result.append([receiver == null, receiver != null, null == receiver, null != receiver])
	var label := Label.new()
	var material := ShaderMaterial.new()
	label.material = material
	label.size = Vector2(180, 90)
	label.set_process(true)
	label.queue_redraw()
	result.append([label.material == material, label.size, label.is_processing(),
		label.get_theme_font("font") != null, label.get_theme_font_size(&"font_size")])
	var shader := label.material as ShaderMaterial
	label.material = CanvasItemMaterial.new()
	result.append([shader == material, (label.material as ShaderMaterial) == null])
	var font := label.get_theme_font(&"font")
	label.text = "Abc"
	label.horizontal_alignment = HORIZONTAL_ALIGNMENT_CENTER
	var key := StringName("font_size")
	for size in [14, 26]:
		label.add_theme_font_size_override(key, size)
		var current := label.get_theme_font_size("font_size")
		result.append([current, label.get_theme_font_size(key), label.horizontal_alignment,
			font.get_string_size(label.text), font.get_string_size(label.text, label.horizontal_alignment),
			font.get_string_size(label.text, HORIZONTAL_ALIGNMENT_LEFT, -1.0),
			font.get_string_size(label.text, HORIZONTAL_ALIGNMENT_LEFT, -1, current),
			font.get_string_size(label.text, HORIZONTAL_ALIGNMENT_LEFT, 100.5, current, 0)])
	label.free()
	return result

func shape_samples(c: Color, v: Vector3, n: int) -> Array:
	var result := []
	result.append(weak_reference_samples())
	var colors := PackedColorArray([c, Color.BLACK, Color.TRANSPARENT])
	result.append(packed_updates(colors.duplicate(), c, n))
	var copy := colors.duplicate()
	copy[-1] = c
	result.append([colors[-1], copy[-1], Color(), Color(c, 0.125), -c, c.inverted()])
	result.append([tint_color(c, v), color_kernel(colors, c, 0.5), color_kernel(PackedColorArray(), c, 0.25)])
	result.append([c.clamp(), c.clamp(Color.BLACK, Color.WHITE), c.lightened(0.25).darkened(0.5)])
	var palette: Array[Color] = [c, Color.WHITE]
	var second: Array[Color] = [Color.BLACK, Color.GREEN]
	result.append(palette[0].lerp(second[-1], 0.5))
	palette.resize(1)
	result.append(palette[-1].a)
	palette.append(Color.WHITE)
	var channels := 0.0
	for color in palette:
		channels += color.r + color.g + color.b + color.a
	result.append(channels)
	var w := Vector3(1.0, -0.5, 0.25)
	result.append([v.cross(w), v.lerp(w, 0.5).clampf(0.0, 0.75), v.round(), v.max(w).minf(0.5)])
	var xy := Vector2(v.x, v.y)
	result.append([xy.cross(Vector2.ONE), xy.abs().floor(), xy.ceil(), xy.clamp(Vector2.ZERO, Vector2.ONE)])
	var rect := Rect2(xy, Vector2.ONE)
	var q := Quaternion(0.0, 0.0, 0.0, 1.0)
	var dynamic: Variant = rect
	result.append([rect.get_center(), dynamic.grow(0.5), q.inverse(), Plane(v, 1.0).distance_to(w)])
	result.append([Basis.IDENTITY.transposed(), AABB(v, Vector3.ONE).get_center(), Transform2D.IDENTITY.inverse(), Transform3D.IDENTITY.inverse()])
	result.append([Color.from_hsv(0.5, 0.5, 0.5), Vector2i(1, -3).abs(), Rect2i(1, 2, 3, 4).get_area()])
	var pcm := PackedByteArray([42, 0, 0, 0, 0])
	pcm.encode_s16(1, -32767)
	pcm.encode_u16(3, 65534)
	result.append([pcm, pcm.decode_s16(1), pcm.decode_u16(3)])
	var arrays := [PackedByteArray(), PackedInt32Array(), PackedInt64Array(), PackedFloat32Array(),
		PackedFloat64Array(), PackedStringArray(), PackedVector2Array(), PackedVector3Array(), PackedColorArray(), PackedVector4Array()]
	var items := [255, -123, 1234567890123, -1.5, 0.75, "волна", xy, v, c, Vector4(1, 2, 3, 4)]
	for i in arrays.size():
		var a: Variant = arrays[i]
		var empty: bool = a.is_empty()
		a.append(items[i])
		a.push_back(items[i])
		a[-1] = items[i]
		var visited := []
		for value in a:
			visited.append(value)
		result.append([empty, a.size(), a[0], a[-1], visited])
	var custom := PackedFloat32Array([0.0])
	var shared := custom
	var original := custom.duplicate()
	custom.append_array([c.r, c.g, c.b, c.a])
	custom.append_array([1.0, 2, 3.0])
	custom.append_array([])
	custom[-1] = -1.0
	result.append([custom, shared, original])
	var ints := PackedInt32Array([1, 2, 3])
	for value in ints:
		result.append(value)
		if value == 1:
			ints.resize(2)
	for i in range(n, -3, -2):
		if i == 3:
			continue
		result.append(i)
		i = 99
	for i in n:
		result.append(i)
		if i == 2:
			break
	for i in range(2, 2):
		result.append(i)
	return result

func array_less(a: int, b: int) -> bool:
	return a < b

func array_odd(value: int) -> bool:
	return value % 2 == 1

func array_sum(a: int, b: int) -> int:
	return a + b

func array_samples(a: Variant) -> Array:
	# Dynamic receiver, default arguments and calls back into GDScript.
	var out := [a.is_empty()]
	a.assign([3])
	out.append(a.pick_random())
	a.push_back(4)
	a.push_front(2)
	a.append(5)
	a.append_array([7, 8])
	a.insert(4, 6)
	a.remove_at(0)
	a.set(0, 1)
	a.erase(8)
	out.append([a.size(), a.hash(), a.get(0), a.front(), a.back()])
	out.append([a.find(5), a.rfind(7), a.find_custom(array_odd), a.rfind_custom(array_odd), a.count(6), a.has(7)])
	a.shuffle()
	a.sort()
	out.append([a.bsearch(5), a.bsearch_custom(6, array_less)])
	a.reverse()
	a.sort_custom(array_less)
	out.append([a.duplicate(), a.duplicate_deep(), a.slice(1), a.slice(3, 0, -1)])
	out.append([a.filter(array_odd), a.map(array_odd), a.reduce(array_sum, 0), a.reduce(array_sum), a.any(array_odd), a.all(array_odd)])
	out.append([a.max(), a.min(), a.pop_at(1), a.pop_front(), a.pop_back()])
	a.resize(3)
	a.fill(9)
	out.append(a.duplicate(true))
	a.clear()
	var typed: Array[int] = [3, 1, 2]
	typed.append(5)
	out.append([typed.find(2), typed.slice(1), typed.reduce(array_sum), typed.min(), typed.max()])
	out.append([a.is_typed(), a.is_same_typed(typed), a.get_typed_builtin(), a.get_typed_class_name(), a.get_typed_script()])
	a.make_read_only()
	out.append([a.is_read_only(), a.is_empty()])
	return out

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

static func transform_tree(value: Variant) -> Variant:
	match typeof(value):
		TYPE_ARRAY:
			var result := []
			for item in value:
				result.append(transform_tree(item))
			return result
		TYPE_INT, TYPE_PACKED_COLOR_ARRAY:
			return null
		_:
			return value


static func transform_leaf(value: Variant) -> Variant:
	match typeof(value):
		TYPE_ARRAY:
			return transform_leaf(value[0])
		_:
			return [value]


static func inferred_square(x):
	return x * x


func inferred_motion(pos, velocity, delta):
	var step = velocity * delta
	return pos + step


static func inferred_partial(x, _context, y):
	return x * y + x


func inferred_pairs(flag):
	var a
	var b
	if flag:
		a = Vector3.ONE
		b = 2.5
	else:
		a = 10
		b = 20
	return a * b + a


static func inferred_loop(seed, count):
	var value = seed
	for i in range(count):
		if i == 1:
			continue
		if i == 5:
			break
		value = value + seed
	return value


func inferred_containers():
	var values = [2, 4, 6]
	var other = [3, 5]
	var alias = values
	var data = {-7: 2, 9000000: 1.5, "cost": 8}
	var shared = data
	var total = 0
	for i in range(3):
		total += values[i] * 2
	var first = data[-7] * data[9000000]
	alias[1] = 2.5
	shared[-7] = 3.5
	var mixed = [values[1] * 2, other[1] * 3, data[-7] * 4, data["cost"] * 2]
	alias.resize(1)
	shared.erase(-7)
	var repeated = []
	for i in range(3):
		var fresh = [i + 1]
		repeated.append(fresh[0] * 2)
	return [total, first, mixed, values[-1], data.get(-7, 42), repeated]


class InferredCard:
	var points = 3
	var reads = 0
	var adjusted_score:
		get:
			reads += 1
			return points + 1

	func score():
		return points


class BonusCard extends InferredCard:
	func score():
		return 1.5


func inferred_card_value(card):
	return [card.points * 2, card.adjusted_score * 3, card.score() * 4, card.reads]


func inferred_cards():
	var card = InferredCard.new()
	var cards = [card]
	var first = inferred_card_value(cards[0])
	var alias = card
	alias.set("points", 2.5)
	var second = inferred_card_value(card)
	# A Callable can supply a subclass unseen at the original call sites.
	var callback = inferred_card_value
	return [first, second, callback.call(BonusCard.new())]


var inferred_field = 3


func inferred_samples(n, change):
	var x = 10
	var y = x * 2
	var total = 0
	for i in range(n):
		if i == 1:
			continue
		total += i
		if i > 5:
			break
	var items = [x, y]
	var table = {"key": y}
	var before = items[0] * table["key"] + inferred_field
	var alias = items
	alias[0] = 2.5
	var after = items[0] * table["key"]
	if change:
		x = Vector3.ONE
	if x is Vector3:
		x = x * 2.0
	elif typeof(x) == TYPE_INT:
		x = x * 2
	match typeof(x):
		TYPE_INT:
			x += 1
		TYPE_VECTOR3:
			x += Vector3.UP
	var packed := PackedInt32Array([3, 5, 7])
	var copy := packed
	for index in range(3):
		packed[index] += 2
	var f = inferred_square
	return [total, before, after, x, inferred_square(10), inferred_square(1.5),
			f.call(Vector2(2, 3)), inferred_motion(Vector3.ONE, Vector3.UP, 0.5),
			inferred_motion(3, 5, 2), inferred_pairs(change),
			inferred_partial(2, self, 3), inferred_partial(2, items, 0.5),
			packed, copy, packed[-1], inferred_containers(), inferred_cards(),
			inferred_loop(3, 8), inferred_loop(1.25, 4), inferred_loop(7, 0)]


func _ready() -> void:
	if OS.get_cmdline_user_args().has("test-bfs"):
		const Traversal = preload("res://fallback.gd")
		var size := int(OS.get_cmdline_user_args()[-1])
		var order: Array[int] = [0]
		Traversal.bfs_graph([[2, 1], [3, 4], [4, 5], [0], [1, 5], [5], []], order, 0)
		print("BFS_GRAPH ", order)
		var queue: Array[int] = [1]
		print("BFS_TREE ", size, " ", Traversal.bfs_levels(size, queue, 0, 0), " ", Traversal.bfs_tail(size, 1, 1, 0))
		get_tree().quit()
		return
	if OS.get_cmdline_user_args().has("test-dfs"):
		const Traversal = preload("res://fallback.gd")
		var size := int(OS.get_cmdline_user_args()[-1])
		var order: Array[int] = []
		Traversal.dfs_graph([[1, 2], [3, 4], [4, 5], [0], [1, 5], [5], []], 0, order)
		print("DFS_GRAPH ", order)
		print("DFS_TREE ", size, " ", Traversal.dfs_tree(size, 1, 0), " ", Traversal.dfs_tail(size, 0, 1, 0, false))
		print("DFS_CHAIN ", size, " ", Traversal.dfs_tail(size, 0, 1, 0, true))
		get_tree().quit()
		return
	if OS.get_cmdline_user_args().has("test-tail"):
		var depth := int(OS.get_cmdline_user_args()[-1])
		print("TAIL_CALLS ", depth, " ", preload("res://features.gd").check_tails(depth))
		get_tree().quit()
		return
	if OS.get_cmdline_user_args().has("test-direct"):
		print("DIRECT_CALLS ", preload("res://features.gd").new().check_direct_calls())
		get_tree().quit()
		return
	if OS.get_cmdline_user_args().has("test-metadata"):
		var path := "res://features.gd"
		var script: GDScript = load(path)
		var constants := script.get_script_constant_map()
		var has_defaults := false
		for method in script.get_script_method_list():
			if method.name == &"change":
				has_defaults = method.default_args == [2, 3]
		if ResourceLoader.exists(path) and script.source_code.is_empty() and has_defaults \
				and constants.Other == preload("res://fallback.gd") and constants.META_CODES.is_read_only() \
				and constants.META_CODES.get_typed_value_builtin() == TYPE_INT and constants.META_CODES.seed == 42 \
				and script.has_script_signal(&"advanced") and [1, 2].map(str) == ["1", "2"]:
			print("NATIVE_METADATA_PASS")
		get_tree().quit()
		return
	if OS.get_cmdline_user_args().has("test-unbound"):
		var script := GDScript.new()
		script.source_code = "extends RefCounted\nfunc probe():\n\treturn 17\n"
		if script.reload() == OK:
			print("UNBOUND_RESULT ", script.new().probe())
		else:
			print("UNBOUND_REJECTED")
		get_tree().quit()
		return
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
	# A recursive call from the base class must still see an override.
	if ref.unwrap([[7]]) != 7 or suite.unwrap([7]) != 42:
		get_tree().quit(16)
		return
	if not await suite.features(self):
		get_tree().quit(8)
		return
	if Globals.inferred != 42 or Globals.slot_name(2) != "Second" or not Globals._set(&"dynamic_probe", 123):
		get_tree().quit(12)
		return
	# Keep the autoload receiver alive until compound writes finish.
	Globals.offset.x += 3.0
	var singleton := Globals
	if not (Globals.inferred == 42) or singleton.reads != 2 or Globals.offset != Vector2(3.0, 0.0):
		get_tree().quit(17)
		return
	var saved := {"z": ["", "a\\b", "c\"d"], "a": "Привет\n🌊"}
	var encoded := var_to_str(saved)
	if encoded != "{\n\"a\": \"Привет\n🌊\",\n\"z\": [\"\", \"a\\\\b\", \"c\\\"d\"]\n}" or str_to_var(encoded) != saved:
		get_tree().quit(13)
		return
	var history: Array[Dictionary] = [saved]
	var typed: Dictionary[String, int] = {"count": count}
	var cases := [saved, history, typed, [], {}, {1: &"name", &"key": null}, "\"\\\"\t\r\n", 1.25, Vector2(3, 4)]
	var tree: Variant = transform_tree(["leaf", [4, PackedColorArray(), Color.WHITE], saved, null])
	if tree != ["leaf", [null, null, Color.WHITE], saved, null] or transform_leaf([42]) != [42]:
		get_tree().quit(15)
		return
	cases.append(tree)
	print("VARIANT_TEXT ", var_to_str(cases).sha256_text())
	var results := math_samples(135.0 / 255.0, PackedFloat32Array([0.25, -0.75, -0.5]))
	if results[0] < 0.99 or results[1] != 0.75 or results[2] != -16383:
		get_tree().quit(14)
		return
	print("MATH_SAMPLES ", var_to_bytes(results).hex_encode())
	var shapes := shape_samples(Color(0.25, 0.5, 0.75, 0.5), Vector3(-1.25, 0.5, 1.75), 7)
	print("SHAPE_SAMPLES ", var_to_bytes(shapes).hex_encode())
	print("ARRAY_SAMPLES ", var_to_bytes(array_samples([])).hex_encode())
	print("INFERENCE_SAMPLES ", var_to_bytes([inferred_samples(8, true), inferred_samples(4, false)]).hex_encode())
	print("GODOT_LLVM_PASS ", count, " ", loops(6), " ", digits(1234))
	get_tree().quit(0)
