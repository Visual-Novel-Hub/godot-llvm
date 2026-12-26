class_name Ship
extends Node3D
## A ring ship assembled from boxes. The ring turns about the flight direction (-Z).

const MODULES := 12
const RING := 4.0

var _vertices := PackedVector3Array()
var _normals := PackedVector3Array()
var _colors := PackedColorArray()
var _ring := MeshInstance3D.new()
var _engine := StandardMaterial3D.new()


func _init() -> void:
	var rng := RandomNumberGenerator.new()
	rng.seed = 12
	var hull := StandardMaterial3D.new()
	hull.vertex_color_use_as_albedo = true
	hull.vertex_color_is_srgb = true
	hull.metallic = 0.25
	hull.roughness = 0.48

	for i in MODULES:
		var at := Transform3D(Basis(Vector3.BACK, TAU * i / MODULES), Vector3.ZERO)
		_module(at, rng, i)
	for i in 4:
		var at := Transform3D(Basis(Vector3.BACK, TAU * i / 4.0 + TAU / 24.0), Vector3.ZERO)
		_box(at, Vector3(0.0, 2.1, 0.0), Vector3(0.16, 3.1, 0.16), Color(0.55, 0.56, 0.58))
		_box(at, Vector3(0.2, 2.1, 0.12), Vector3(0.06, 3.1, 0.06), Color(0.3, 0.3, 0.32))
	_ring.mesh = _take_mesh(hull)
	add_child(_ring)
	var lamp := StandardMaterial3D.new()
	lamp.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	lamp.albedo_color = Color(1.0, 0.86, 0.62)
	for i in MODULES * 5:
		var at := Transform3D(Basis(Vector3.BACK, TAU * (i / 5) / MODULES), Vector3.ZERO)
		if rng.randf() < 0.7:
			_box(at, Vector3((i % 5 - 2) * 0.24, RING - 0.1, 0.77), Vector3(0.1, 0.07, 0.05), Color.WHITE)
	var windows := MeshInstance3D.new()
	windows.mesh = _take_mesh(lamp)
	windows.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	_ring.add_child(windows)

	# The core with two landers and two shuttles does not turn with the ring.
	_box(Transform3D.IDENTITY, Vector3.ZERO, Vector3(1.1, 1.1, 2.6), Color(0.72, 0.72, 0.7))
	_box(Transform3D.IDENTITY, Vector3(0, 0, -1.5), Vector3(0.7, 0.7, 0.5), Color(0.35, 0.35, 0.37))
	for side: float in [-1.0, 1.0]:
		_box(Transform3D.IDENTITY, Vector3(0.0, 0.95 * side, 0.15), Vector3(1.25, 0.75, 1.9), Color(0.82, 0.81, 0.78))
		_box(Transform3D.IDENTITY, Vector3(0.0, 0.95 * side, -0.95), Vector3(0.8, 0.45, 0.4), Color(0.16, 0.17, 0.2))
		_box(Transform3D(Basis(Vector3.UP, 0.22 * side), Vector3.ZERO), Vector3(1.0 * side, 0.0, 0.2), Vector3(0.9, 0.3, 2.2), Color(0.88, 0.87, 0.84))
		_box(Transform3D.IDENTITY, Vector3(1.45 * side, 0.0, 0.8), Vector3(0.6, 0.08, 0.9), Color(0.4, 0.4, 0.42))
	for i in 24:
		var side := Vector3(rng.randf_range(-0.5, 0.5), rng.randf_range(-0.5, 0.5), rng.randf_range(-1.1, 1.1))
		side[i % 2] = 0.56 * (1.0 if rng.randf() > 0.5 else -1.0)
		_box(Transform3D.IDENTITY, side, Vector3(0.18, 0.18, 0.35) * rng.randf_range(0.5, 1.2), _panel(rng))
	var core := MeshInstance3D.new()
	core.mesh = _take_mesh(hull)
	add_child(core)

	_engine.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	for x: float in [-0.3, 0.3]:
		for y: float in [-0.95, 0.95]:
			_box(Transform3D.IDENTITY, Vector3(x, y, 1.12), Vector3(0.3, 0.3, 0.06), Color.WHITE)
	var glow := MeshInstance3D.new()
	glow.mesh = _take_mesh(_engine)
	glow.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	add_child(glow)
	fly(0.0, 0.0)


## The direction from the hull to `p` and the distance to the surface, negative inside.
## The hull is a flat ring and a rounded core. The thin spokes between them do not collide.
static func contact(p: Vector3) -> Vector4:
	var across := Vector2(p.x, p.y)
	across = across.normalized() * RING if across.length_squared() > 1e-6 else Vector2(RING, 0.0)
	var from_ring := p - Vector3(across.x, across.y, clampf(p.z, -0.3, 0.3))
	var from_core := p - Vector3(0.0, clampf(p.y, -0.5, 0.5), clampf(p.z, -0.9, 0.7))
	var ring_gap := from_ring.length() - 0.5
	var core_gap := from_core.length() - 0.8
	var away := from_ring if ring_gap < core_gap else from_core
	var n := away.normalized() if away.length_squared() > 1e-9 else Vector3.BACK
	return Vector4(n.x, n.y, n.z, minf(ring_gap, core_gap))


func fly(spin_angle: float, thrust: float) -> void:
	_ring.rotation.z = spin_angle
	_engine.albedo_color = Color(0.05, 0.08, 0.12).lerp(Color(0.65, 0.88, 1.0), thrust)


func _panel(rng: RandomNumberGenerator) -> Color:
	var shade := rng.randf_range(0.32, 0.86)
	return Color(shade, shade * 0.985, shade * 0.95)


func _module(at: Transform3D, rng: RandomNumberGenerator, index: int) -> void:
	var wide := 1.55 if index % 3 else 1.7
	var tall := 0.85 if index % 3 else 1.05
	_box(at, Vector3(0, RING, 0), Vector3(wide, tall, 1.5), Color(0.8, 0.79, 0.76))
	_box(at, Vector3(0, RING, 0), Vector3(wide * 0.86, tall * 1.08, 1.3), Color(0.62, 0.62, 0.61))
	_box(at.rotated(Vector3.BACK, PI / MODULES), Vector3(0, RING, 0), Vector3(0.62, 0.55, 0.8), Color(0.28, 0.28, 0.3))
	for i in 16:
		var size := Vector3(rng.randf_range(0.1, 0.42), 0.07, rng.randf_range(0.1, 0.5))
		var top := 1.0 if rng.randf() > 0.4 else -1.0
		_box(at, Vector3(rng.randf_range(-0.55, 0.55) * wide * 0.7, RING + top * tall * 0.555, rng.randf_range(-0.45, 0.45)), size, _panel(rng))
	for i in 10:
		var size := Vector3(rng.randf_range(0.1, 0.4), rng.randf_range(0.06, 0.25), 0.07)
		var face := 1.0 if i % 2 else -1.0
		_box(at, Vector3(rng.randf_range(-0.5, 0.5) * wide * 0.8, RING + rng.randf_range(-0.36, 0.36) * tall, face * 0.76), size, _panel(rng))


func _box(at: Transform3D, center: Vector3, size: Vector3, color: Color) -> void:
	for axis in 3:
		for side: float in [-1.0, 1.0]:
			var n := Vector3.ZERO
			n[axis] = side
			var u := Vector3.ZERO
			u[(axis + 1) % 3] = 0.5
			var v := n.cross(u)
			var c := center + n * size * 0.5
			var normal := (at.basis * n).normalized()
			for corner: Vector2 in [Vector2(-1, -1), Vector2(1, 1), Vector2(1, -1), Vector2(-1, -1), Vector2(-1, 1), Vector2(1, 1)]:
				_vertices.push_back(at * (c + (u * corner.x + v * corner.y) * size))
				_normals.push_back(normal)
				_colors.push_back(color)


func _take_mesh(material: Material) -> ArrayMesh:
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = _vertices
	arrays[Mesh.ARRAY_NORMAL] = _normals
	arrays[Mesh.ARRAY_COLOR] = _colors
	var mesh := ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	mesh.surface_set_material(0, material)
	_vertices = PackedVector3Array()
	_normals = PackedVector3Array()
	_colors = PackedColorArray()
	return mesh
