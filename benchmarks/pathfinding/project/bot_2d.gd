extends CharacterBody2D

const Model = preload("res://model.gd")
const INK := Color("0d192a")

func _draw() -> void:
	var color := Model.CYAN if name == &"Scout" else Model.GOLD
	draw_circle(Vector2(0, 4), 22, Color("07132499"), true, -1, true)
	draw_line(Vector2(8, -14), Vector2(12, -24), INK, 4, true)
	draw_circle(Vector2(12, -24), 4, INK, true, -1, true)
	draw_circle(Vector2(12, -24), 2.5, Color.WHITE, true, -1, true)
	for side in [-1, 1]:
		draw_circle(Vector2(19 * side, 1), 6, INK, true, -1, true)
		draw_circle(Vector2(19 * side, 1), 4, color, true, -1, true)
	draw_circle(Vector2.ZERO, 21, INK, true, -1, true)
	draw_circle(Vector2.ZERO, 19, color.darkened(0.35), true, -1, true)
	draw_circle(Vector2(0, -2), 18, color, true, -1, true)
	draw_arc(Vector2(0, -2), 15, -2.52, -1.42, 16, Color.WHITE, 2, true)
	draw_line(Vector2(-7, 1), Vector2(7, 1), INK, 15, true)
	for side in [-1, 1]:
		draw_circle(Vector2(7 * side, 1), 7.5, INK, true, -1, true)
		draw_line(Vector2(6 * side, -2), Vector2(6 * side, 4), color, 3, true)
