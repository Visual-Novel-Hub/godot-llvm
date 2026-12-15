extends "res://course.gd"

const Cell = preload("res://cell.gd")
const Search = preload("res://search.gd")
const Model = preload("res://model.gd")

@onready var model: Model = $Model
@onready var scout: CharacterBody3D = $Scout
@onready var target: CharacterBody3D = $Target
var shell: Node3D
var beacon: Node3D
var home := Vector3.ZERO

func _ready() -> void:
	super._ready()
	print("SCENE 3D")
	$Camera.position = Vector3(2.2, 17.0, 14.0)
	$Camera.look_at(Vector3.ZERO)
	model.platform(Layout[0].length(), Layout.size())
	for y in Layout.size():
		for x in Layout[y].length():
			var pos := point(Vector2i(x, y))
			var tile: String = Layout[y][x]
			model.tile(pos, tile == "#", y * Layout[y].length() + x)
			if tile == "S":
				home = pos
			elif tile == "G":
				target.position = pos
	scout.position = home
	shell = model.bot(scout, Model.CYAN)
	beacon = model.bot(target, Model.GOLD)
	beacon.rotation.y = -0.5
	model.pad(home, Model.CYAN)
	model.pad(target.position, Model.GOLD)

func point(grid: Vector2i) -> Vector3:
	return Vector3(grid.x - (Layout[0].length() - 1) * 0.5, 0, grid.y - (Layout.size() - 1) * 0.5)

func nearest(body: CharacterBody3D) -> Cell:
	var offset := body.global_position - point(Vector2i.ZERO)
	return cells[Vector2i(roundi(offset.x), roundi(offset.z))]

# Query obstacle layer 1 in the physics tick, after all bodies have entered the world.
func scan() -> void:
	var space := scout.get_world_3d().direct_space_state
	for y in Layout.size():
		for x in Layout[y].length():
			var grid := Vector2i(x, y)
			var pos := point(grid)
			var ray := PhysicsRayQueryParameters3D.create(pos + Vector3.UP * 2.0, pos, 1)
			if space.intersect_ray(ray).is_empty():
				var cell := Cell.new()
				cell.grid = grid
				cell.position = pos
				$Waypoints.add_child(cell)
				cells[grid] = cell
	plan(nearest(scout), nearest(target))

func route(start: Node, goal: Node, breadth: bool) -> Array:
	return Search.route(start, goal, breadth)

func reset_scout() -> void:
	scout.position = home
	shell.rotation.y = 0.15
	model.show_paths(paths, lane)

func advance(delta: float) -> void:
	beacon.position.y = 0.035 + 0.035 * sin(3.0 * elapsed)
	shell.position.y = 0.03 + 0.03 * sin(12.0 * elapsed)
	var path: Array = paths[lane]
	var waypoint: Vector3 = path[cursor].global_position
	var last := cursor == path.size() - 1
	var offset := waypoint - scout.global_position
	if last:
		offset -= offset.normalized() * CONTACT
	var step := offset.limit_length(4.5 * delta)
	shell.rotation.y = lerp_angle(shell.rotation.y, atan2(step.x, step.z), 0.32)
	var collision := scout.move_and_collide(step)
	if collision != null:
		fail_run("Wall collision on " + NAMES[lane] + " at " + str(scout.position))
		return
	if step.distance_to(offset) > 0.0001:
		return
	arrive(scout.global_position.distance_to(target.global_position))
