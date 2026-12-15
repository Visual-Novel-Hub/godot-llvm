@abstract
extends Node

const Layout = [
	"....##......#....",
	".##....####...#..",
	"..##.#....#...#G.",
	"...#.#.##.#.#.#..",
	"##...#..#.....#..",
	"...####...###..#.",
	".#......#...#..#.",
	".#.##.#.##..#.##.",
	".S..#....##...#..",
	".##...##....#....",
	"....#....##...##.",
]
const DIRECTIONS := [Vector2i.UP, Vector2i.RIGHT, Vector2i.DOWN, Vector2i.LEFT]
const NAMES := ["BFS", "DFS"]
const BATCH := 40
const CONTACT := 0.84

@onready var hud = $Overlay/HUD
var cells := {}
var paths := []
var times := []
var lane := 0
var cursor := 1
var paused := false
var finished := false
var arrival_time := 0.0
var elapsed := 0.0
var ticks := 0
var checking := false
var tracing := false

@abstract func scan() -> void
@abstract func route(start: Node, goal: Node, breadth: bool) -> Array
@abstract func reset_scout() -> void
@abstract func advance(delta: float) -> void

func _ready() -> void:
	var args := OS.get_cmdline_user_args()
	checking = args.has("--check")
	tracing = args.has("--trace")
	if not checking:
		hud.selected.connect(start_run)

func connect_cells() -> void:
	for cell in cells.values():
		for direction: Vector2i in DIRECTIONS:
			if cells.has(cell.grid + direction):
				cell.links.append(cells[cell.grid + direction])
		if checking and tracing:
			print("LINKS ", index_of(cell.grid), " ", indices(cell.links))

func index_of(grid: Vector2i) -> int:
	return grid.y * Layout[0].length() + grid.x

func indices(nodes: Array) -> Array[int]:
	var result: Array[int] = []
	for cell in nodes:
		result.append(index_of(cell.grid))
	return result

func fail_run(reason: String) -> void:
	push_error(reason)
	set_physics_process(false)
	get_tree().quit(1)

func measure(start: Node, goal: Node, breadth: bool) -> float:
	var samples: Array[int] = []
	var checksum := 0
	for i in 5:
		route(start, goal, breadth)
	for i in 9:
		var before := Time.get_ticks_usec()
		for j in BATCH:
			checksum += route(start, goal, breadth).size()
		samples.append(Time.get_ticks_usec() - before)
	print("SAMPLES ", "BFS" if breadth else "DFS", " ", BATCH, " ", checksum, " ", samples)
	samples.sort()
	return float(samples[4]) / BATCH

func plan(start: Node, goal: Node) -> void:
	connect_cells()
	print("GRAPH ", cells.size(), " ", Layout[0].length() * Layout.size() - cells.size())
	for mode in 2:
		var before := Time.get_ticks_usec()
		var path := route(start, goal, mode == 0)
		var micros := float(Time.get_ticks_usec() - before)
		if path.is_empty() or path.front() != start or path.back() != goal:
			fail_run("No valid route for " + NAMES[mode])
			return
		print("PATH ", NAMES[mode], " ", indices(path))
		paths.append(path)
		if not tracing:
			micros = measure(start, goal, mode == 0)
		times.append(micros)
	if checking:
		# A disconnected target and a zero-length route exercise both base cases.
		var isolated: Node = start.get_script().new()
		$Waypoints.add_child(isolated)
		for breadth in [true, false]:
			if not route(start, isolated, breadth).is_empty() or route(start, start, breadth) != [start]:
				fail_run("Invalid result for an unreachable or coincident target")
				return
		isolated.queue_free()
	start_run(0)

func start_run(mode: int) -> void:
	lane = mode
	cursor = 1
	reset_scout()
	finished = false
	arrival_time = 0.0
	paused = false
	hud.progress(0)
	refresh()

func refresh() -> void:
	var status := "Target reached" if finished else "Moving"
	hud.update_info(paths, times, lane, "Paused" if paused else status)

func _unhandled_key_input(event: InputEvent) -> void:
	if checking or paths.is_empty() or not event.is_pressed() or event.is_echo():
		return
	if event.keycode == KEY_TAB:
		get_tree().change_scene_to_file("res://yard.tscn" if is_class("Node2D") else "res://yard_2d.tscn")
	elif event.keycode == KEY_1:
		start_run(0)
	elif event.keycode == KEY_2:
		start_run(1)
	elif event.keycode == KEY_R or (finished and event.keycode == KEY_SPACE):
		start_run(lane)
	elif event.keycode == KEY_SPACE:
		paused = not paused
		refresh()

func _physics_process(delta: float) -> void:
	ticks += 1
	if ticks == 1:
		scan()
		return
	if checking and ticks > 1500:
		fail_run("Movement timed out")
		return
	if paused:
		return
	elapsed += delta
	if finished:
		arrival_time += delta
		if checking and arrival_time >= 1.0:
			if lane == 0:
				start_run(1)
			else:
				print("RELAY_PASS")
				get_tree().quit()
		return
	advance(delta)

func arrive(distance: float) -> void:
	cursor += 1
	hud.progress(cursor - 1)
	if cursor == paths[lane].size():
		if absf(distance - CONTACT) > 0.001:
			fail_run("Scout missed target")
			return
		print("CONTACT ", NAMES[lane], " ", cursor - 1, " ", snappedf(distance, 0.001))
		finished = true
		refresh()
