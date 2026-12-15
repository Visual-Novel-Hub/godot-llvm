extends "res://course.gd"

const Cell = preload("res://cell_2d.gd")
const Search = preload("res://search_2d.gd")
const Board = preload("res://board_2d.gd")

@onready var board: Board = $Board
@onready var scout: CharacterBody2D = $Scout
@onready var target: CharacterBody2D = $Target
var home := Vector2.ZERO

func _ready() -> void:
	super._ready()
	if checking and OS.get_cmdline_user_args().has("--3d"):
		set_physics_process(false)
		get_tree().change_scene_to_file.call_deferred("res://yard.tscn")
		return
	print("SCENE 2D")
	board.build(Layout)
	for y in Layout.size():
		for x in Layout[y].length():
			var tile: String = Layout[y][x]
			if tile == "S":
				home = board.point(Vector2i(x, y))
			elif tile == "G":
				target.position = board.point(Vector2i(x, y))
	scout.position = home

func nearest(body: CharacterBody2D) -> Cell:
	return cells[Vector2i(((body.global_position - board.point(Vector2i.ZERO)) / Board.TILE).round())]

func scan() -> void:
	var space := scout.get_world_2d().direct_space_state
	var query := PhysicsPointQueryParameters2D.new()
	query.collision_mask = 1
	for y in Layout.size():
		for x in Layout[y].length():
			var grid := Vector2i(x, y)
			query.position = board.point(grid)
			if space.intersect_point(query, 1).is_empty():
				var cell := Cell.new()
				cell.grid = grid
				cell.position = query.position
				$Waypoints.add_child(cell)
				cells[grid] = cell
	plan(nearest(scout), nearest(target))

func route(start: Node, goal: Node, breadth: bool) -> Array:
	return Search.route(start, goal, breadth)

func reset_scout() -> void:
	scout.position = home
	board.show_paths(paths, lane)

func advance(delta: float) -> void:
	var path: Array = paths[lane]
	var waypoint: Vector2 = path[cursor].global_position
	var offset := waypoint - scout.global_position
	if cursor == path.size() - 1:
		offset -= offset.normalized() * CONTACT * Board.TILE
	var step := offset.limit_length(4.5 * Board.TILE * delta)
	if scout.move_and_collide(step) != null:
		fail_run("Wall collision on " + NAMES[lane] + " at " + str(scout.position))
		return
	if step.distance_to(offset) < 0.0001:
		arrive(scout.global_position.distance_to(target.global_position) / Board.TILE)
