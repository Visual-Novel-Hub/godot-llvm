class_name Dust
extends GPUParticles3D
## Dust grains whose geodesics are integrated by the particle shader.

@onready var _motion: ShaderMaterial = process_material


func _ready() -> void:
	_motion.set_shader_parameter("scene_scale", Debris.SCALE)
	# The shader moves every grain once per frame by the time step of the game.
	fixed_fps = 0
	interpolate = false
	explosiveness = 1.0
	lifetime = 36000.0
	use_fixed_seed = true
	seed = 7
	visibility_aabb = AABB(Vector3.ONE * -700.0, Vector3.ONE * 1400.0)
	cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	emitting = false
	visible = false


func resize(count: int, substeps: int) -> void:
	visible = count > 0
	emitting = count > 0
	_motion.set_shader_parameter("substeps", substeps)
	if count > 0 and count != amount:
		amount = count
		restart(true)


func move(ship: Vector3, velocity: Vector3, dt: float) -> void:
	_motion.set_shader_parameter("ship", ship)
	_motion.set_shader_parameter("orbit_normal", ship.cross(velocity).normalized())
	_motion.set_shader_parameter("dt", dt)
