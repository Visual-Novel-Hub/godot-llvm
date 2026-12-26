class_name Hud
extends CanvasLayer

const LEVELS: Array[String] = ["low", "medium", "high", "ultra", "extreme"]

var game: Node3D
var _orbit := Label.new()
var _speed := Label.new()
var _counter := Label.new()
var _details: Array[CanvasItem] = []
var _notice := Label.new()
var _quality := Button.new()
var _beaming := Button.new()
var _fps := 0.0
var _since := 0.0
var _frames := 0
var _driver := ""


func _ready() -> void:
	if get_window().size.x < 1000 or OS.has_feature("mobile"):
		get_window().content_scale_factor = 1.45
	var theme := Theme.new()
	theme.default_font_size = 14
	theme.set_color("font_color", "Label", Color(0.93, 0.9, 0.84, 0.92))
	theme.set_color("font_shadow_color", "Label", Color(0, 0, 0, 0.8))
	theme.set_constant("line_spacing", "Label", 4)
	for state: String in ["normal", "hover", "pressed", "focus"]:
		var box := StyleBoxFlat.new()
		box.bg_color = Color(0.05, 0.05, 0.07, 0.55) if state != "pressed" else Color(0.9, 0.62, 0.32, 0.5)
		box.border_color = Color(1.0, 0.82, 0.6, 0.6 if state == "hover" else 0.28)
		box.set_border_width_all(1)
		box.set_corner_radius_all(4)
		box.content_margin_left = 12
		box.content_margin_right = 12
		box.content_margin_top = 7
		box.content_margin_bottom = 7
		theme.set_stylebox(state, "Button", box)
	theme.set_color("font_color", "Button", Color(0.95, 0.9, 0.82))

	var root := MarginContainer.new()
	root.theme = theme
	root.set_anchors_preset(Control.PRESET_FULL_RECT)
	root.mouse_filter = Control.MOUSE_FILTER_IGNORE
	for side: String in ["left", "right", "top", "bottom"]:
		root.add_theme_constant_override("margin_" + side, 18)
	add_child(root)

	_place(root, _orbit, Control.SIZE_SHRINK_BEGIN, Control.SIZE_SHRINK_BEGIN)
	var stats := VBoxContainer.new()
	stats.add_theme_constant_override("separation", 0)
	_counter.add_theme_font_size_override("font_size", 34)
	for label: Label in [_counter, _speed]:
		label.horizontal_alignment = HORIZONTAL_ALIGNMENT_RIGHT
		label.mouse_filter = Control.MOUSE_FILTER_IGNORE
		stats.add_child(label)
	_place(root, stats, Control.SIZE_SHRINK_END, Control.SIZE_SHRINK_BEGIN)
	_place(root, _notice, Control.SIZE_SHRINK_CENTER, Control.SIZE_SHRINK_CENTER)
	_notice.modulate.a = 0.0

	var flight := HBoxContainer.new()
	flight.add_child(_hold("Slower", Vector2(-1, 0)))
	flight.add_child(_hold("Faster", Vector2(1, 0)))
	flight.add_child(_hold("Up", Vector2(0, 1)))
	flight.add_child(_hold("Down", Vector2(0, -1)))
	_place(root, flight, Control.SIZE_SHRINK_BEGIN, Control.SIZE_SHRINK_END)

	var looks := HBoxContainer.new()
	_quality.pressed.connect(next_quality)
	_beaming.pressed.connect(toggle_beaming)
	for button: Button in [_beaming, _quality]:
		button.focus_mode = Control.FOCUS_NONE
		looks.add_child(button)
	_place(root, looks, Control.SIZE_SHRINK_END, Control.SIZE_SHRINK_END)
	_details = [_orbit, _speed, flight, looks]
	_label_buttons()
	_driver = "%s, %s" % [RenderingServer.get_current_rendering_driver_name(), RenderingServer.get_current_rendering_method()]


func _place(root: Control, item: Control, across: int, down: int) -> void:
	item.size_flags_horizontal = across
	item.size_flags_vertical = down
	if not item is Button:
		item.mouse_filter = Control.MOUSE_FILTER_IGNORE
	root.add_child(item)


func _hold(text: String, push: Vector2) -> Button:
	var button := Button.new()
	button.text = text
	button.focus_mode = Control.FOCUS_NONE
	button.button_down.connect(func() -> void: game.held += push)
	button.button_up.connect(func() -> void: game.held -= push)
	return button


func _label_buttons() -> void:
	_quality.text = "Quality: " + game.quality
	_beaming.text = "Doppler: " + ("film" if game.film else "physical")


## The FPS counter stays on screen without the details.
func show_details(shown: bool) -> void:
	for item in _details:
		item.visible = shown


func next_quality() -> void:
	game.apply_quality(LEVELS[(LEVELS.find(game.quality) + 1) % LEVELS.size()])
	_label_buttons()


func toggle_beaming() -> void:
	game.apply_beaming(not game.film)
	_label_buttons()


func flash(text: String) -> void:
	_notice.text = text
	var tween := create_tween()
	tween.tween_property(_notice, "modulate:a", 1.0, 0.2)
	tween.tween_interval(2.5)
	tween.tween_property(_notice, "modulate:a", 0.0, 0.8)


func _process(delta: float) -> void:
	_since += delta
	_frames += 1
	if _since < 0.25:
		return
	_fps = _frames / _since
	_since = 0.0
	_frames = 0
	var at: Vector3 = game.ship_position()
	var rate: float = game.geodesics.rates[0]
	_orbit.text = "Orbit radius  %.1f M\nSpeed  %.3f c\n1 h aboard  %s far away\nRocks hit  %d" % [
			game.geodesics.radius(at.x, at.y, at.z), game.beta.length(), _clock(3600.0 / rate), game.impacts.hits]
	var size := Vector2(get_window().size) * get_viewport().scaling_3d_scale
	_counter.text = "%.0f FPS" % _fps
	_speed.text = "Frame  %.1f ms\nScripts  %.2f ms for %d bodies%s\n%s\n%d × %d" % [
			1000.0 / _fps, game.script_us / 1000.0, game.geodesics.rates.size(),
			"\nGPU dust  %d grains" % game.dust.amount if game.dust.emitting else "", _driver, size.x, size.y]


func _clock(seconds: float) -> String:
	var total := int(seconds)
	return "%d h %02d min %02d s" % [total / 3600, total / 60 % 60, total % 60]
