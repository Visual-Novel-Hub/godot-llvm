extends Node3D
## Fly a ship on a geodesic around a ray traced Kerr black hole.
##
## Options come after `--` on the command line or from the URL query on Web:
## bench=1, quality=low|medium|high|ultra|extreme, bodies=N, gas=N, dust=N, substeps=N, height=N, frames=N, hud=0, shot=PATH

const SCALE := Debris.SCALE
const START_RADIUS := 22.0
const START_PHI := -1.15
const TILT := 0.13
## Coordinate time per second. One orbit takes about 100 seconds.
const PACE := 6.5
const PLANET := 0.75
## Azimuth steps of the integrator: step length relative to r and the step limit.
const QUALITY := {
	"low": {"step": 0.14, "limit": 64, "scale": 0.5},
	"medium": {"step": 0.10, "limit": 96, "scale": 0.75},
	"high": {"step": 0.07, "limit": 150, "scale": 1.0},
	"ultra": {"step": 0.04, "limit": 260, "scale": 1.0},
	"extreme": {"step": 0.05, "limit": 220, "scale": 1.0, "gas": 6, "dust": 300000},
}

var geodesics := Geodesics.new()
var options := {}
var quality := "high"
var clock := 0.0
var proper := 0.0
var thrust := Vector2.ZERO
var held := Vector2.ZERO
var yaw := 0.0
var pitch := 0.0
var zoom := 19.0
var idle := 100.0
var script_us := 0.0
var last_us := 0.0
var film := true
var details := true
var beta := Vector3.ZERO

var ship := Ship.new()
var debris := Debris.new()
var impacts := Impacts.new()
@onready var dust: Dust = $Dust
var camera := Camera3D.new()
var sun := DirectionalLight3D.new()
var fill := DirectionalLight3D.new()
## Materials live in the scene so that the export bakes their shaders.
@onready var hole: ShaderMaterial = $Hole.material_override
var hud: Hud
var bench: Bench


func _ready() -> void:
	_read_options()
	var mobile := OS.has_feature("mobile") or OS.has_feature("web_android") or OS.has_feature("web_ios")
	quality = options.get("quality", "low" if mobile else "medium" if OS.has_feature("web") else "high")
	if not QUALITY.has(quality):
		quality = "medium"
	geodesics.resize(Debris.FIRST)
	_build_scene()
	debris.setup(int(options.get("bodies", "1500")), geodesics)
	restart()
	apply_quality(quality)
	hud = Hud.new()
	hud.game = self
	add_child(hud)
	hud.visible = options.get("hud", "1") != "0"
	if options.has("bench"):
		bench = Bench.new()
		bench.game = self
		add_child(bench)


func _read_options() -> void:
	var words := OS.get_cmdline_user_args()
	if OS.has_feature("web"):
		var query: Variant = JavaScriptBridge.eval("location.search.slice(1)")
		if query is String:
			words.append_array((query as String).split("&", false))
	for word in words:
		var pair := word.trim_prefix("--").split("=", true, 1)
		options[pair[0]] = pair[1] if pair.size() > 1 else "1"


func _build_scene() -> void:
	var env := Environment.new()
	env.background_mode = Environment.BG_COLOR
	env.background_color = Color.BLACK
	env.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	env.ambient_light_color = Color(0.55, 0.57, 0.62)
	env.ambient_light_energy = 0.22
	env.glow_enabled = true
	env.glow_intensity = 0.55
	env.glow_bloom = 0.04
	env.glow_hdr_threshold = 0.75
	env.glow_blend_mode = Environment.GLOW_BLEND_MODE_SCREEN
	var world := WorldEnvironment.new()
	world.environment = env
	add_child(world)

	camera.fov = 52.0
	camera.near = 0.2
	camera.far = 1500.0
	add_child(camera)
	camera.make_current()

	sun.light_color = Color(1.0, 0.74, 0.48)
	sun.light_energy = 2.4
	sun.shadow_enabled = true
	sun.directional_shadow_mode = DirectionalLight3D.SHADOW_ORTHOGONAL
	sun.directional_shadow_max_distance = 40.0
	add_child(sun)
	fill.light_color = Color(0.92, 0.95, 1.0)
	fill.light_energy = 0.55
	add_child(fill)

	hole.set_shader_parameter("spin", geodesics.spin)
	hole.set_shader_parameter("horizon", geodesics.horizon())
	hole.set_shader_parameter("disk_in", geodesics.innermost_orbit())
	add_child(ship)
	add_child(debris)
	add_child(impacts)


func apply_quality(level: String) -> void:
	quality = level
	var preset: Dictionary = QUALITY[level]
	hole.set_shader_parameter("step_k", preset["step"])
	hole.set_shader_parameter("max_steps", preset["limit"])
	hole.set_shader_parameter("gas_samples", int(options.get("gas", preset.get("gas", 0))))
	dust.resize(int(options.get("dust", preset.get("dust", 0))), int(options.get("substeps", 4)))
	var scale3d: float = preset["scale"]
	if options.has("height"):
		scale3d = clampf(float(options["height"]) / get_window().size.y, 0.25, 2.0)
	get_viewport().scaling_3d_scale = scale3d


func apply_beaming(as_film: bool) -> void:
	film = as_film
	hole.set_shader_parameter("beaming", 0.35 if film else 1.0)


func restart() -> void:
	geodesics.launch_circular(0, START_RADIUS, START_PHI, TILT)
	geodesics.launch_circular(1, 17.0, START_PHI + PI + 0.55, 0.0)
	debris.scatter_all(geodesics)
	impacts.hits = 0
	beta = Vector3.ZERO


func ship_position() -> Vector3:
	return Vector3(geodesics.state[0], geodesics.state[1], geodesics.state[2])


func _process(delta: float) -> void:
	if bench and bench.running:
		return
	idle += delta
	if idle > 12.0:
		yaw = lerpf(yaw, 0.30 * sin(clock * 0.017), 1.0 - exp(-0.4 * delta))
		pitch = lerpf(pitch, 0.05 * sin(clock * 0.011), 1.0 - exp(-0.4 * delta))
	var keys := Vector2(
			float(Input.is_physical_key_pressed(KEY_W)) - float(Input.is_physical_key_pressed(KEY_S)),
			float(Input.is_physical_key_pressed(KEY_E)) - float(Input.is_physical_key_pressed(KEY_Q)))
	thrust = thrust.lerp((keys + held).limit_length(1.0), 1.0 - exp(-6.0 * delta))
	tick(minf(delta, 0.05))


## One simulation step. The benchmark calls it with a fixed `delta`.
func tick(delta: float) -> void:
	var dt := delta * PACE
	var started := Time.get_ticks_usec()
	var before := ship_position()
	geodesics.advance(dt)
	debris.refresh(geodesics, clock)
	var spent := float(Time.get_ticks_usec() - started)
	script_us = lerpf(script_us, spent, 0.1) if script_us > 0.0 else spent
	last_us = spent
	debris.upload()

	var at := ship_position()
	var velocity := (at - before) / dt
	var r := geodesics.radius(at.x, at.y, at.z)
	var push := Vector3.ZERO
	# The benchmark flies without collisions, so its frames match the recorded samples.
	var solid := not (bench and bench.running)
	if solid:
		push = impacts.strike(geodesics, debris, ship.basis, dt, PACE)
	if thrust.length_squared() > 1e-4:
		var ahead := velocity.normalized()
		var up := at.cross(velocity).normalized()
		push += (ahead * thrust.x + up * thrust.y * signf(up.y)) * 0.0045 * dt
	if push != Vector3.ZERO and r > 3.0:
		var pushed := velocity + push
		geodesics.launch(0, at.x, at.y, at.z, pushed.x, pushed.y, pushed.z)
	if r < 2.6 or r > 60.0:
		restart()
		hud.flash("Lost beyond the horizon. Back to a stable orbit." if r < 10.0 else "Too far out. Back to a stable orbit.")
		return
	if solid and at.distance_to(geodesics.position(1)) < PLANET + Ship.RING / SCALE:
		restart()
		hud.flash("Crashed into the planet. Back to a stable orbit.")
		return
	clock += dt
	proper += dt * geodesics.rates[0]
	beta = (velocity / sqrt(1.0 - 2.0 / r)).limit_length(0.9)
	dust.move(at, velocity, dt)
	_place(at, velocity, impacts.tremble(delta))


func _place(at: Vector3, velocity: Vector3, shake: Vector3) -> void:
	var inward := -at.normalized()
	sun.look_at_from_position(Vector3.ZERO, -inward, Vector3.UP)
	ship.basis = Basis.looking_at(velocity.normalized(), Vector3.UP)
	ship.fly(clock * 0.06, thrust.length())

	var frame := Basis.looking_at(Vector3(inward.x, 0.0, inward.z).normalized(), Vector3.UP)
	frame = frame * Basis(Vector3.UP, yaw + 0.10) * Basis(Vector3.RIGHT, pitch + asin(inward.y) * 0.8)
	camera.basis = frame
	fill.basis = frame * Basis.from_euler(Vector3(-0.7, -0.9, 0.0))
	camera.position = frame * (Vector3(0.40 * zoom, 0.17 * zoom, zoom) + shake)
	hole.set_shader_parameter("cam_pos", at + camera.position / SCALE)
	hole.set_shader_parameter("cam_beta", beta)
	hole.set_shader_parameter("clock", clock)
	var s := geodesics.state
	hole.set_shader_parameter("planet", Vector4(s[7], s[8], s[9], PLANET))


func _unhandled_input(event: InputEvent) -> void:
	if event is InputEventMouseMotion and event.button_mask & MOUSE_BUTTON_MASK_LEFT:
		yaw -= event.relative.x * 0.0035
		pitch = clampf(pitch - event.relative.y * 0.0035, -1.2, 1.2)
		idle = 0.0
	elif event is InputEventMouseButton and event.pressed:
		if event.button_index == MOUSE_BUTTON_WHEEL_UP:
			zoom = maxf(zoom * 0.92, 7.5)
		elif event.button_index == MOUSE_BUTTON_WHEEL_DOWN:
			zoom = minf(zoom * 1.08, 40.0)
	elif event is InputEventMagnifyGesture:
		zoom = clampf(zoom / event.factor, 7.5, 40.0)
	elif event is InputEventKey and event.pressed and not event.echo:
		match event.physical_keycode:
			KEY_H:
				details = not details
				hud.show_details(details)
			KEY_R:
				restart()
			KEY_B:
				hud.toggle_beaming()
			KEY_T:
				hud.next_quality()
