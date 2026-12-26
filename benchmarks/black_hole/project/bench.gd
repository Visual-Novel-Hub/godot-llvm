class_name Bench
extends Node
## Renders a fixed flight and prints one JSON line. Every platform draws the same frames.

const WARMUP := 90
const FLIGHT_SECONDS := 40.0

var game: Node3D
var running := true
var _frames := 300
var _index := 0
var _last := 0
var _wall := PackedFloat64Array()
var _script := PackedFloat64Array()
var _gpu := PackedFloat64Array()


func _ready() -> void:
	_frames = int(game.options.get("frames", "300"))
	DisplayServer.window_set_vsync_mode(DisplayServer.VSYNC_DISABLED)
	Engine.max_fps = 0
	DisplayServer.screen_set_keep_on(true)
	RenderingServer.viewport_set_measure_render_time(get_viewport().get_viewport_rid(), true)


func _process(_delta: float) -> void:
	if not running:
		return
	var now := Time.get_ticks_usec()
	var measured := _index - WARMUP
	if measured > 0:
		_wall.push_back((now - _last) / 1000.0)
		_script.push_back(game.last_us / 1000.0)
		_gpu.push_back(RenderingServer.viewport_get_measured_render_time_gpu(get_viewport().get_viewport_rid()))
	_last = now
	if measured == _frames:
		_finish()
		return
	if measured == 0:
		game.clock = 0.0
		game.restart()
	var progress := maxf(measured, 0) / float(_frames)
	game.yaw = 0.30 * sin(progress * TAU)
	game.pitch = 0.06 * sin(progress * TAU * 1.5)
	game.tick(FLIGHT_SECONDS / _frames)
	_index += 1


func _finish() -> void:
	running = false
	var total := 0.0
	for value in _wall:
		total += value
	var size := Vector2(get_window().size) * get_viewport().scaling_3d_scale
	var result := {
		"fps": snappedf(1000.0 * _wall.size() / total, 0.01),
		"median_ms": _rank(_wall, 0.5),
		"p95_ms": _rank(_wall, 0.95),
		"p99_ms": _rank(_wall, 0.99),
		"script_ms": _rank(_script, 0.5),
		"gpu_ms": _rank(_gpu, 0.5),
		"frames": _wall.size(),
		"bodies": game.geodesics.rates.size(),
		"dust": game.dust.amount if game.dust.emitting else 0,
		"quality": game.quality,
		"width": int(size.x),
		"height": int(size.y),
		"driver": RenderingServer.get_current_rendering_driver_name(),
		"method": RenderingServer.get_current_rendering_method(),
		"gpu": RenderingServer.get_video_adapter_name(),
	}
	var line := JSON.stringify(result)
	print("BLACK_HOLE_RESULT ", line)
	if OS.has_feature("web"):
		JavaScriptBridge.eval("window.blackHoleResult = %s" % line)
	if game.options.has("shot"):
		await RenderingServer.frame_post_draw
		get_viewport().get_texture().get_image().save_png(game.options["shot"])
	if game.options.get("bench", "1") == "quit":
		get_tree().quit()


func _rank(values: PackedFloat64Array, at: float) -> float:
	var sorted := values.duplicate()
	sorted.sort()
	return snappedf(sorted[mini(int(sorted.size() * at), sorted.size() - 1)], 0.001)
