class_name Impacts
extends Node3D
## Collisions of the ship with the rocks. Lengths are scene units with the ship at the origin.

const BURSTS := 4
const SPARKS := 28
## Masses relative to a rock with a size of one unit.
const SHIP_MASS := 12.0
const BOUNCE := 0.5
## Slower contacts push the rock away without sparks. Scene units per second.
const FAINT := 0.6
const STEP := 0.25
const ROCK := 0.8

var hits := 0
var shake := 0.0
var _sparks: Array[CPUParticles3D] = []
var _next := 0


func _init() -> void:
	var material := StandardMaterial3D.new()
	material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	material.albedo_color = Color(1.0, 0.72, 0.36)
	var grain := BoxMesh.new()
	grain.size = Vector3.ONE * 0.09
	grain.material = material
	var fade := Curve.new()
	fade.add_point(Vector2(0.0, 1.0))
	fade.add_point(Vector2(1.0, 0.0))
	for i in BURSTS:
		var sparks := CPUParticles3D.new()
		sparks.mesh = grain
		sparks.amount = SPARKS
		sparks.one_shot = true
		sparks.emitting = false
		sparks.explosiveness = 1.0
		sparks.lifetime = 1.1
		sparks.gravity = Vector3.ZERO
		sparks.spread = 65.0
		sparks.scale_amount_curve = fade
		sparks.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
		add_child(sparks)
		_sparks.push_back(sparks)


## Bounce the rocks near the ship off its hull. Returns the velocity change of the ship.
func strike(geodesics: Geodesics, debris: Debris, hull: Basis, dt: float, pace: float) -> Vector3:
	var kick := Vector3.ZERO
	var own := geodesics.velocity(0)
	var to_hull := hull.inverse()
	for index in debris.near:
		var body := Debris.FIRST + index
		var velocity := geodesics.velocity(body)
		var size := debris.size_of(index)
		var reach := size * ROCK
		var at := to_hull * debris.offset(index, geodesics)
		var path := to_hull * (velocity - own - kick) * dt * Debris.SCALE
		# A fast rock can cross the ring within one frame, so test points along its path.
		var steps := clampi(ceili(path.length() / STEP), 1, 64)
		for i in steps + 1:
			var p := at - path * (1.0 - float(i) / steps)
			var contact := Ship.contact(p)
			if contact.w >= reach:
				continue
			if i == 0 and contact.w < reach - 0.3:
				# The rock appeared inside the hull.
				debris.scatter(index, geodesics, Debris.SPREAD)
				break
			var normal := Vector3(contact.x, contact.y, contact.z)
			var closing := -path.dot(normal)
			if closing <= 0.0:
				continue
			var mass := size * size * size
			var speed := closing / (dt * Debris.SCALE)
			var impulse := (1.0 + BOUNCE) * speed * mass * SHIP_MASS / (mass + SHIP_MASS)
			var push := hull * normal * impulse
			var place := hull * (p + normal * (reach - contact.w + 0.01))
			var origin := geodesics.position(0) + place / Debris.SCALE
			velocity += push / mass
			geodesics.launch(body, origin.x, origin.y, origin.z, velocity.x, velocity.y, velocity.z)
			kick -= push / SHIP_MASS
			var visible_speed := speed * Debris.SCALE * pace
			if visible_speed > FAINT:
				hits += 1
				shake = minf(shake + 0.02 * visible_speed * sqrt(mass), 0.35)
				_burst(place - hull * normal * reach, hull * normal, visible_speed)
			break
	return kick


func _burst(at: Vector3, normal: Vector3, speed: float) -> void:
	var sparks := _sparks[_next]
	_next = (_next + 1) % BURSTS
	sparks.position = at
	sparks.direction = normal
	sparks.initial_velocity_min = 0.6
	sparks.initial_velocity_max = 2.0 + minf(speed, 12.0) * 0.5
	sparks.restart()


## The offset of the camera after a hit.
func tremble(delta: float) -> Vector3:
	shake *= exp(-5.0 * delta)
	if shake < 0.002:
		return Vector3.ZERO
	return Vector3(randf_range(-1.0, 1.0), randf_range(-1.0, 1.0), 0.0) * shake
