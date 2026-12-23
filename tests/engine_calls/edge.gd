extends Node
const Tracker = preload("res://tracker.gd")
const Hooked = preload("res://hooked.gd")
var member: Node2D
var spatial: Node3D

func _ready() -> void:
	var t := Tracker.new()
	add_child(t)
	t.name = "T"
	t.set_notify_local_transform(true)
	member = t
	spatial = Node3D.new()
	add_child(spatial)
	member_calls(3)
	print("EDGE member ", t.moves, " ", t.seen, " ", t.position)
	print("EDGE self ", t.nudge(0.25), " ", t.moves)
	print("EDGE temporary ", temporary())
	print("EDGE spatial ", space(0.5))
	print("EDGE discard ", discard(t))
	var other := Node2D.new()
	t.doomed = other
	print("EDGE doomed ", doom(t, other), " ", is_instance_valid(other))
	print("EDGE properties ", properties(t))
	print("EDGE hooked ", hooked(Hooked.new()))
	print("EDGE controls ", controls(Button.new()))
	print("EDGE converted ", converted(t, 2, "group"))
	print("EDGE defaults ", defaults(t))
	print("EDGE objects ", objects(Sprite2D.new()))
	print("EDGE tween ", tween(t))
	print("EDGE texts ", texts(t))
	print("EDGE references ", references(t))
	print("EDGE containers ", containers(t))
	print("EDGE paths ", paths(^"T", "T"))
	print("EDGE statics ", statics())
	print("EDGE untyped ", untyped(t), " ", untyped(Hooked.new()))
	print("EDGE swapped ", swapped())
	print("EDGE owner ", own_properties())
	var gone := Node2D.new()
	gone.free()
	match "".join(OS.get_cmdline_user_args()):
		"null": print("EDGE null ", probe(null, 1.0))
		"freed": print("EDGE freed ", probe(gone, 2.0))
		"set": print("EDGE set ", push(gone))
		"late": print("EDGE late ", late(Node2D.new()))
		"field": print("EDGE field ", field())
		"write": print("EDGE write ", write(Node2D.new()))
		"read": print("EDGE read ", read(null))
		"slots": print("EDGE slots ", slots(Node2D.new()))
		"wrong": print("EDGE wrong ", push(sneak()))
		"text": print("EDGE text ", late_text(Label.new()))
		"name": print("EDGE name ", late_name(null))
		"missing": print("EDGE missing ", missing(t))
	get_tree().quit()

func member_calls(n: int) -> void:
	for i in n:
		member.set_position(member.get_position() * 2.0 + Vector2(i, 1.5))

func temporary() -> Vector2:
	get_node("T").translate(Vector2(1, 1))
	(get_node("T") as Node2D).translate(Vector2(1, 1))
	return (get_node("T") as Node2D).get_position()

func space(angle: float) -> Vector3:
	spatial.rotate_y(angle * 2.0)
	spatial.translate(Vector3(0, 0, angle))
	if spatial.get_position().z > 0.0:
		return spatial.get_position() + spatial.get_rotation()
	return Vector3.ZERO

func discard(node: Node2D) -> int:
	node.get_position()
	var z := node.get_z_index()
	return z if node.is_visible() else -1

# The callback frees another node. The caller keeps its own values.
func doom(node: Node2D, other: Node2D) -> Vector2:
	var before := other.get_position()
	var keep := 1.5
	node.set_position(before + Vector2(keep, keep))
	keep += 1.0
	return node.get_position() * keep

func probe(node: Node2D, scale: float) -> Vector2:
	var at := node.get_position()
	print("EDGE unreachable")
	return at * scale

func push(node: Node2D) -> int:
	node.set_position(Vector2(1, 2))
	print("EDGE unreachable")
	return 1

func sneak() -> Variant:
	return spatial

func late(node: Node2D) -> Vector2:
	node.set_position(Vector2(7, 8))
	print("EDGE before ", node.get_position())
	node.free()
	var at := node.get_position()
	print("EDGE unreachable")
	return at

func field() -> int:
	member.free()
	member.set_position(Vector2(1, 1))
	print("EDGE unreachable")
	return 1

func properties(node: Node2D) -> Array:
	node.position = Vector2(3, 4)
	node.position.x += 0.5
	node.rotation += 0.25
	node.visible = not node.visible
	node.z_index = node.z_index + 3
	node.modulate = Color(0.5, 0.25, 1.0) * 0.5
	node.modulate.a = 0.75
	node.process_mode = Node.PROCESS_MODE_ALWAYS
	var total := 0.0
	for i in 4:
		node.position += Vector2(i, node.rotation)
		total += node.position.length()
	return [node.position, node.rotation, node.visible, node.z_index, node.modulate, node.process_mode, total]

func hooked(node: Node2D) -> Array:
	node.rotation = 1.0
	node.position = Vector2(1, 2)
	node.scale = node.scale * 2.0
	var result := [node.rotation, node.position, node.skew, node.scale, node.get("log")]
	node.free()
	return result

func controls(button: Button) -> Array:
	add_child(button)
	button.text = "text"
	button.add_theme_constant_override("outline_size", 3)
	button.add_theme_font_size_override(&"font_size", 21)
	button.add_theme_color_override("font_color", Color.RED)
	button.add_theme_stylebox_override("normal", StyleBoxFlat.new())
	button.set_anchors_preset(Control.PRESET_CENTER)
	button.set_anchors_and_offsets_preset(Control.PRESET_FULL_RECT, Control.PRESET_MODE_MINSIZE, 4)
	button.size_flags_horizontal = Control.SIZE_EXPAND_FILL
	button.custom_minimum_size = Vector2(12, 34)
	button.mouse_filter = Control.MOUSE_FILTER_IGNORE
	button.set_h_grow_direction(Control.GROW_DIRECTION_BOTH)
	button.set_button_mask(MOUSE_BUTTON_MASK_LEFT | MOUSE_BUTTON_MASK_RIGHT)
	var result := [button.get_theme_constant("outline_size"), button.get_theme_font_size("font_size"), button.get_theme_color("font_color"),
			button.get_theme_stylebox("normal").get_class(), button.anchor_right, button.offset_left, button.size_flags_horizontal,
			button.custom_minimum_size, button.mouse_filter, button.get_h_grow_direction(), button.get_button_mask(), button.has_theme_color_override("nope")]
	button.queue_free()
	return result

# Integers become floats and strings become names, as in MethodBind.
func converted(node: Node2D, turns: int, group: String) -> Array:
	node.set_rotation(turns)
	node.rotate(1)
	node.add_to_group(group)
	node.set_meta("key", {"a": 1})
	var untyped = Vector2(5, 6)
	node.set_position(untyped)
	return [node.get_rotation(), node.is_in_group("group"), node.get_groups(), node.get_meta("key"), node.get_meta("none", 7), node.get_position()]

func defaults(node: Node) -> Array:
	var child := Node.new()
	node.add_child(child)
	child.name = "Child"
	child.add_child(Node.new(), true, Node.INTERNAL_MODE_BACK)
	var result := [node.get_child_count(), child.get_child_count(), child.get_child_count(true), node.find_children("Ch*", "", true, false).size(),
			node.get_path_to(child), node.is_ancestor_of(child), child.get_parent() == node, node.get_children().size()]
	node.remove_child(child)
	child.free()
	return result

func objects(sprite: Sprite2D) -> Array:
	var texture := GradientTexture2D.new()
	sprite.set_texture(texture)
	var same := sprite.get_texture() == texture
	texture = null
	var kept := sprite.get_texture().get_class()
	sprite.set_texture(null)
	var empty := sprite.get_texture()
	sprite.set_script(null)
	var id := sprite.get_instance_id() == instance_from_id(sprite.get_instance_id()).get_instance_id()
	sprite.free()
	return [same, kept, empty, id]

func tween(node: Node2D) -> Array:
	var running := create_tween()
	running.set_parallel(true).set_trans(Tween.TRANS_SINE)
	running.tween_property(node, "position", Vector2(100, 0), 1.0).from(Vector2.ZERO).set_ease(Tween.EASE_IN_OUT)
	running.tween_callback(func() -> void: node.set_z_index(42)).set_delay(0.25)
	var alive := running.custom_step(0.5)
	var result := [alive, running.is_valid(), node.position.x > 40.0, node.get_z_index(), snappedf(running.get_total_elapsed_time(), 0.01)]
	running.kill()
	return result + [running.is_valid()]

# Text, names and paths, with the conversions between them.
func texts(node: Node2D) -> Array:
	var label := Label.new()
	node.add_child(label)
	var words := "one"
	for i in 3:
		label.text = words + str(i)
		words = label.text
	label.name = "Label"
	var title: StringName = label.name
	label.name = title + "2"
	label.tooltip_text = &"name"
	label.focus_neighbor_left = ^"../T"
	label.focus_next = "../T"
	label.text += "!"
	var result := [label.text, words, title, label.name, label.tooltip_text, label.focus_neighbor_left, label.focus_next,
			label.get_path(), label.text.length(), node.get_node(NodePath(label.name)) == label, label.has_method("get_text"), label.has_signal(&"resized")]
	label.free()
	return result

# Objects, null and references that only the engine keeps.
func references(node: Node2D) -> Array:
	var sprite := Sprite2D.new()
	node.add_child(sprite)
	sprite.owner = node
	var texture := GradientTexture2D.new()
	texture.gradient = Gradient.new()
	sprite.texture = texture
	var count := texture.get_reference_count()
	texture = null
	texture = sprite.texture
	var kept := texture.gradient != null and texture.get_reference_count() == count
	sprite.texture = sprite.texture
	sprite.material = ShaderMaterial.new()
	sprite.material = null
	var result := [kept, sprite.texture == texture, sprite.material, sprite.owner == node, sprite.get_parent() == node, sprite.get_viewport() == get_viewport()]
	sprite.texture = null
	sprite.owner = null
	result.append_array([sprite.texture, sprite.owner, texture.get_reference_count()])
	sprite.free()
	return result

func containers(node: Node) -> Array:
	var shape := Polygon2D.new()
	var points := PackedVector2Array([Vector2(1, 2), Vector2(3, 4)])
	shape.polygon = points
	points.push_back(Vector2(5, 6))
	var copy := shape.polygon
	copy.push_back(Vector2(7, 8))
	shape.polygons = [[0, 1], [1, 0]]
	var children: Array[Node] = node.get_children()
	node.set_meta("list", [1, 2])
	var list: Array = node.get_meta("list")
	list.push_back(3)
	var line := Line2D.new()
	line.set_points([Vector2(1, 1)])
	var result := [shape.polygon.size(), points.size(), copy.size(), shape.polygons, children.size(), children.is_typed(), node.get_meta("list"), line.points, line.get_point_count()]
	node.remove_meta("list")
	shape.free()
	line.free()
	return result

func paths(path: NodePath, text: String) -> Array:
	return [has_node(path), get_node(path) == get_node(text), get_node_or_null(^"Nope"), get_node_or_null("Nope"), get_path_to(get_node(path)), get_node(path).get_index()]

func statics() -> Array:
	var image := Image.create_empty(4, 2, false, Image.FORMAT_RGBA8)
	var file := FileAccess.open("res://nope.txt", FileAccess.READ)
	var code := FileAccess.get_open_error()
	return [image.get_size(), image.get_format(), file, code, Thread.is_main_thread(), FileAccess.file_exists("res://nope.txt"),
			DirAccess.dir_exists_absolute("user://"), Tween.interpolate_value(0.0, 1.0, 0.5, 1.0, Tween.TRANS_LINEAR, Tween.EASE_IN), JSON.stringify({"a": 1}), JSON.parse_string("[1]")]

# The name decides at run time. Scripts come first, then the engine class.
func untyped(node) -> Array:
	node.set_position(Vector2(2, 3))
	node.rotate(1)
	var result := [node.get_position(), node.get_rotation(), node.has_method("nudge"), node.get_class(), node.get_child_count(true)]
	for i in 3:
		result.push_back(node.get_z_index() + i)
	if node.has_method("nudge"):
		result.push_back(node.nudge(0.5))
	else:
		node.free()
	return result

# The setter emits a signal that replaces the member it was called with.
var word := "first"
func swapped() -> Array:
	var node := Node.new()
	add_child(node)
	node.renamed.connect(func() -> void: word = "second" + node.name)
	node.name = word
	var result := [node.name, word]
	node.name = word
	result.append_array([node.name, word])
	node.free()
	return result

func late_text(label: Label) -> int:
	label.text = "a"
	label.free()
	label.text = "b"
	print("EDGE unreachable")
	return 1

func late_name(node: Node) -> StringName:
	var title := node.name
	print("EDGE unreachable")
	return title

func missing(node) -> int:
	node.get_z_index()
	node.no_such_method(1)
	print("EDGE unreachable")
	return 1

func own_properties() -> Array:
	process_priority = 5
	process_priority += 2
	editor_description = "text"
	unique_name_in_owner = not unique_name_in_owner
	name = "Edge"
	editor_description += name
	return [process_priority, editor_description, unique_name_in_owner, physics_interpolation_mode, name, owner, get_script() == self.get_script()]

func write(node: Node2D) -> int:
	node.position = Vector2(1, 1)
	node.free()
	node.position = Vector2(2, 2)
	print("EDGE unreachable")
	return 1

func read(node: Node2D) -> float:
	var turn := node.rotation
	print("EDGE unreachable")
	return turn

func slots(node: Node2D) -> int:
	node.free()
	node.add_to_group("late")
	print("EDGE unreachable")
	return 1
