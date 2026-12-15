extends Node2D

const Model = preload("res://model.gd")
const TILE := 55.0
const INK := Color("111e31")
var layout: Array
var origin: Vector2
var paths: Array
var active := 0

func point(grid: Vector2i) -> Vector2:
	return origin + Vector2(grid) * TILE

func build(rows: Array) -> void:
	layout = rows
	origin = Vector2(640, 410) - Vector2(rows[0].length() - 1, rows.size() - 1) * TILE * 0.5
	var shape := RectangleShape2D.new()
	shape.size = Vector2.ONE * TILE
	for y in rows.size():
		for x in rows[y].length():
			if rows[y][x] == "#":
				var wall := StaticBody2D.new()
				wall.position = point(Vector2i(x, y))
				var collider := CollisionShape2D.new()
				collider.shape = shape
				wall.add_child(collider)
				add_child(wall)
	queue_redraw()

func show_paths(routes: Array, lane: int) -> void:
	paths = routes
	active = lane
	queue_redraw()

func plate(rect: Rect2, tint: Color, radius: int) -> void:
	var box := StyleBoxFlat.new()
	box.bg_color = tint
	box.set_corner_radius_all(radius)
	draw_style_box(box, rect)

func tile(pos: Vector2, symbol: String, index: int) -> void:
	var rect := Rect2(pos - Vector2(26, 26), Vector2(52, 52))
	plate(rect, Color("243951") if index % 2 else Color("273e57"), 6)
	if symbol == "#":
		plate(rect, Color("536f8b"), 7)
		plate(Rect2(rect.position, Vector2(52, 46)), Color("96aec5"), 7)
		draw_line(pos + Vector2(-17, -24), pos + Vector2(17, -24), Color("bdd5e7"), 2)
		if index % 4 == 0:
			for i in range(-1, 2):
				draw_line(pos + Vector2(i * 8 + 4, -12), pos + Vector2(i * 8 - 4, 6), Color("58738e"), 4, true)
		else:
			draw_circle(pos + Vector2(-17, 12), 2.5, Color("58738e"), true, -1, true)
	elif symbol == "S" or symbol == "G":
		var tint := Model.CYAN if symbol == "S" else Model.GOLD
		draw_circle(pos, 25, INK, true, -1, true)
		draw_circle(pos, 24, tint, false, 2, true)
	else:
		draw_circle(pos, 2, Color("47617b"), true, -1, true)

func _draw() -> void:
	draw_rect(Rect2(0, 0, 1280, 800), Color("0b131f"))
	if layout.is_empty():
		return
	var bounds := Rect2(origin - Vector2.ONE * TILE / 2, Vector2(layout[0].length(), layout.size()) * TILE)
	plate(bounds.grow(14), Color("3c546e"), 19)
	plate(bounds.grow(12), INK, 17)
	for y in layout.size():
		for x in layout[y].length():
			tile(point(Vector2i(x, y)), layout[y][x], y * layout[y].length() + x)
	for side in [-1, 1]:
		var color := Model.CYAN if side == -1 else Model.GOLD
		for edge in [bounds.position.y, bounds.end.y]:
			var corner := Vector2(640 + side * (bounds.size.x / 2 + 8), edge)
			var direction := 1.0 if edge == bounds.position.y else -1.0
			draw_line(corner, corner + Vector2(0, direction * 34), color, 3, true)
	if paths.size() == 2:
		draw_route(1 - active)
		draw_route(active)

func draw_route(lane: int) -> void:
	var tint := Model.CYAN if lane == 0 else Model.GOLD
	var path: Array = paths[lane]
	for i in range(1, path.size()):
		var a: Vector2 = path[i - 1].position
		var b: Vector2 = path[i].position
		if lane != active:
			draw_dashed_line(a, b, tint, 3, 7, true, true)
			continue
		draw_line(a, b, Color(tint, 0.15), 12, true)
		draw_line(a, b, tint, 5, true)
		draw_circle(b, 5, tint, true, -1, true)
		if i % 3 == 1:
			var axis := (b - a).normalized()
			var mid := (a + b) / 2
			for side in [-1, 1]:
				draw_line(mid + axis * 4, mid - axis * 3 + axis.orthogonal() * side * 6, tint, 3, true)
