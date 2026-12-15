extends Control

signal selected(index: int)

const Model = preload("res://model.gd")
const TEXT := Color("f1f5fa")
const MUTED := Color("9bafc7")
const PANEL := Color("162538")
var cards: Array[String] = []
var lane := 0
var state := ""
var step := 0
var total := 0
var hover := -1

func update_info(paths: Array, times: Array, mode: int, status: String) -> void:
	lane = mode
	state = status
	total = paths[mode].size() - 1
	cards.clear()
	for i in 2:
		var n: int = paths[i].size() - 1
		var units := "шага" if n % 10 in [2, 3, 4] and n % 100 not in [12, 13, 14] else "шагов"
		cards.append("%d %s  ·  %.1f мкс" % [n, units, times[i]])
	queue_redraw()

func progress(value: int) -> void:
	step = value
	queue_redraw()

func card(index: int) -> Rect2:
	return Rect2(size.x - 704 + index * 340, 22, 328, 58)

func _gui_input(event: InputEvent) -> void:
	if event is InputEventMouseMotion or event is InputEventMouseButton:
		var over := -1
		for i in 2:
			if card(i).has_point(event.position):
				over = i
		if hover != over:
			hover = over
			mouse_default_cursor_shape = CURSOR_POINTING_HAND if hover >= 0 else CURSOR_ARROW
			queue_redraw()
		if hover >= 0 and event is InputEventMouseButton and event.pressed and event.button_index == MOUSE_BUTTON_LEFT:
			selected.emit(hover)

func text_at(pos: Vector2, value: String, height: int, color: Color) -> void:
	draw_string(ThemeDB.fallback_font, pos, value, HORIZONTAL_ALIGNMENT_LEFT, -1, height, color)

func panel(rect: Rect2, fill: Color, edge: Color, radius: int) -> void:
	var box := StyleBoxFlat.new()
	box.bg_color = fill
	box.border_color = edge
	box.set_corner_radius_all(radius)
	box.set_border_width_all(1)
	draw_style_box(box, rect)

func key(pos: Vector2, label: String, width: float) -> void:
	panel(Rect2(pos, Vector2(width, 28)), PANEL, Color("32465e"), 6)
	draw_string(ThemeDB.fallback_font, pos + Vector2(0, 19), label, HORIZONTAL_ALIGNMENT_CENTER, width, 14, TEXT)

func _draw() -> void:
	if cards.size() != 2:
		return
	var cyan := Model.CYAN
	var gold := Model.GOLD
	var colors := [cyan, gold]
	var accent: Color = colors[lane]
	# Route glyph and heading.
	var points := PackedVector2Array([Vector2(42, 63), Vector2(42, 46), Vector2(64, 46), Vector2(64, 32)])
	draw_polyline(points, cyan, 3, true)
	draw_circle(points[0], 6, cyan, true, -1, true)
	draw_circle(points[3], 6, gold, true, -1, true)
	text_at(Vector2(86, 47), "RELAY   ·   " + ("2D" if get_parent().get_parent() is Node2D else "3D"), 27, TEXT)
	text_at(Vector2(86, 70), "Рекурсивный поиск пути", 15, MUTED)
	for i in 2:
		var rect := card(i)
		var pos := rect.position
		var color: Color = colors[i]
		var active := i == lane
		panel(rect, Color("203349") if i == hover else PANEL, color if active else Color("30435a"), 11)
		key(pos + Vector2(13, 15), str(i + 1), 27)
		text_at(pos + Vector2(54, 36), "BFS" if i == 0 else "DFS", 20, color)
		if active:
			draw_line(pos + Vector2(105, 29), pos + Vector2(130, 29), color, 3, true)
		else:
			draw_dashed_line(pos + Vector2(105, 29), pos + Vector2(130, 29), color, 3, 5)
		text_at(pos + Vector2(143, 35), cards[i], 16, TEXT)
	var y := size.y - 44.0
	draw_circle(Vector2(43, y), 5, accent, true, -1, true)
	text_at(Vector2(60, y + 6), state, 18, TEXT)
	draw_rect(Rect2(210, y - 2, 190, 5), PANEL)
	draw_rect(Rect2(210, y - 2, 190.0 * step / total, 5), accent)
	text_at(Vector2(418, y + 6), "%d / %d" % [step, total], 16, MUTED)
	key(Vector2(size.x - 505, y - 14), "Tab", 44)
	text_at(Vector2(size.x - 450, y + 6), "2D / 3D", 15, MUTED)
	key(Vector2(size.x - 357, y - 14), "Пробел", 82)
	text_at(Vector2(size.x - 264, y + 6), "Пауза / пуск", 15, MUTED)
	key(Vector2(size.x - 146, y - 14), "R", 30)
	text_at(Vector2(size.x - 104, y + 6), "Заново", 15, MUTED)
