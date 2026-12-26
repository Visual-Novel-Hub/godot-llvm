class_name Debris
extends MultiMeshInstance3D
## Rocks on their own geodesics around the hole. The ship is the origin of the scene.

## Scene units per gravitational radius M.
const SCALE := 50.0
const SPREAD := 6.0
const FIRST := 2
const RINGS := 7
const SEGMENTS := 12
## Rocks within this distance of the ship are tested for a collision.
const NEAR := 9.0

var near := PackedInt32Array()

var _buffer := PackedFloat32Array()
var _look := PackedFloat32Array()
var _rng := RandomNumberGenerator.new()


func setup(count: int, geodesics: Geodesics) -> void:
	_rng.seed = 7
	multimesh = MultiMesh.new()
	multimesh.transform_format = MultiMesh.TRANSFORM_3D
	multimesh.mesh = _rock()
	multimesh.instance_count = count
	# Positions change every frame, so a fixed box replaces per-frame bounds.
	custom_aabb = AABB(Vector3.ONE * -600.0, Vector3.ONE * 1200.0)
	cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	_buffer.resize(count * 12)
	_look.resize(count * 11)
	geodesics.resize(FIRST + count)
	for i in count:
		var u := Vector3(_rng.randfn(), _rng.randfn(), _rng.randfn()).normalized()
		var v := u.cross(Vector3(_rng.randfn(), _rng.randfn(), _rng.randfn())).normalized()
		var w := u.cross(v)
		var size := 0.09 + 0.75 * pow(_rng.randf(), 5.0)
		var parts: Array[float] = [u.x, u.y, u.z, v.x, v.y, v.z, w.x, w.y, w.z, size, _rng.randf_range(-0.5, 0.5)]
		for j in 11:
			_look[i * 11 + j] = parts[j]


func scatter(index: int, geodesics: Geodesics, reach: float) -> void:
	var x := geodesics.state[0]
	var y := geodesics.state[1]
	var z := geodesics.state[2]
	var r := geodesics.radius(x, y, z)
	var dr := clampf(_rng.randfn(0.0, 0.32), -1.0, 1.0) * reach
	var along := clampf(_rng.randfn(0.0, 0.42), -1.0, 1.0) * reach
	var tilt := asin(clampf(-y / (r * sin(atan2(z, x))), -0.6, 0.6)) if absf(z) > 0.3 * r else 0.12
	geodesics.launch_circular(FIRST + index, maxf(r + dr, 4.0), atan2(z, x) + along / r, tilt + _rng.randfn(0.0, 0.012))


func size_of(index: int) -> float:
	return _look[index * 11 + 9]


## The position relative to the ship in scene units.
func offset(index: int, geodesics: Geodesics) -> Vector3:
	var o := (FIRST + index) * Geodesics.STRIDE
	var state := geodesics.state
	return Vector3(state[o] - state[0], state[o + 1] - state[1], state[o + 2] - state[2]) * SCALE


func scatter_all(geodesics: Geodesics) -> void:
	for i in multimesh.instance_count:
		scatter(i, geodesics, SPREAD)


func refresh(geodesics: Geodesics, time: float) -> void:
	var state := geodesics.state
	var ox := state[0]
	var oy := state[1]
	var oz := state[2]
	var count := multimesh.instance_count
	near.clear()
	for i in count:
		var s := (FIRST + i) * Geodesics.STRIDE
		var x := (state[s] - ox) * SCALE
		var y := (state[s + 1] - oy) * SCALE
		var z := (state[s + 2] - oz) * SCALE
		var away := x * x + y * y + z * z
		if away > 460.0 * 460.0:
			scatter(i, geodesics, SPREAD)
		elif away < NEAR * NEAR:
			near.push_back(i)
		var l := i * 11
		var size := _look[l + 9]
		var angle := _look[l + 10] * time
		var c := cos(angle) * size
		var n := sin(angle) * size
		var o := i * 12
		_buffer[o] = c * _look[l] + n * _look[l + 3]
		_buffer[o + 1] = c * _look[l + 3] - n * _look[l]
		_buffer[o + 2] = _look[l + 6] * size
		_buffer[o + 3] = x
		_buffer[o + 4] = c * _look[l + 1] + n * _look[l + 4]
		_buffer[o + 5] = c * _look[l + 4] - n * _look[l + 1]
		_buffer[o + 6] = _look[l + 7] * size
		_buffer[o + 7] = y
		_buffer[o + 8] = c * _look[l + 2] + n * _look[l + 5]
		_buffer[o + 9] = c * _look[l + 5] - n * _look[l + 2]
		_buffer[o + 10] = _look[l + 8] * size
		_buffer[o + 11] = z


func upload() -> void:
	multimesh.buffer = _buffer


func _rock() -> ArrayMesh:
	var noise := FastNoiseLite.new()
	noise.frequency = 1.7
	var vertices := PackedVector3Array()
	var normals := PackedVector3Array()
	# The points come from the CPU because WebGPU cannot read a mesh back synchronously.
	for quad in RINGS * SEGMENTS:
		var ring := quad / SEGMENTS
		var segment := quad % SEGMENTS
		var corners: Array[Vector3] = []
		for corner: Vector2i in [Vector2i(0, 0), Vector2i(1, 0), Vector2i(1, 1), Vector2i(0, 1)]:
			var polar := PI * (ring + corner.y) / RINGS
			var around := TAU * ((segment + corner.x) % SEGMENTS) / SEGMENTS
			var p := Vector3(sin(polar) * cos(around), cos(polar), sin(polar) * sin(around))
			corners.push_back(p * Vector3(1.0, 0.72, 0.84) * (1.0 + 0.55 * noise.get_noise_3dv(p)))
		_facet(corners[0], corners[1], corners[2], vertices, normals)
		_facet(corners[0], corners[2], corners[3], vertices, normals)
	var out := []
	out.resize(Mesh.ARRAY_MAX)
	out[Mesh.ARRAY_VERTEX] = vertices
	out[Mesh.ARRAY_NORMAL] = normals
	var mesh := ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, out)
	var material := StandardMaterial3D.new()
	material.albedo_color = Color(0.34, 0.31, 0.29)
	material.roughness = 0.9
	mesh.surface_set_material(0, material)
	return mesh


func _facet(a: Vector3, b: Vector3, c: Vector3, vertices: PackedVector3Array, normals: PackedVector3Array) -> void:
	var normal := (c - a).cross(b - a)
	if normal.length_squared() < 1e-9:
		return
	normal = normal.normalized()
	for p: Vector3 in [a, b, c]:
		vertices.push_back(p)
		normals.push_back(normal)
