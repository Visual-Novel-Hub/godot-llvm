extends Node3D

const CYAN := Color("35f0d7")
const GOLD := Color("ffac46")
const INK := Color("132237")
const STEEL := Color("506481")

var materials := {}
var cube := BoxMesh.new()
var drum := CylinderMesh.new()
var routes := Node3D.new()

func _ready() -> void:
	drum.top_radius = 0.5
	drum.bottom_radius = 0.5
	drum.height = 1.0
	drum.radial_segments = 24
	add_child(routes)

func part(parent: Node3D, mesh: Mesh, pos: Vector3, dimensions: Vector3, tint: Color, lit: bool = false) -> MeshInstance3D:
	var key := Color(tint, float(lit))
	if not materials.has(key):
		var mat := StandardMaterial3D.new()
		mat.albedo_color = tint
		mat.roughness = 0.74
		if lit:
			mat.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
		materials[key] = mat
	var item := MeshInstance3D.new()
	item.mesh = mesh
	item.material_override = materials[key]
	item.position = pos
	item.scale = dimensions
	if lit:
		item.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	parent.add_child(item)
	return item

func platform(width: int, depth: int) -> void:
	part(self, cube, Vector3(0, -0.5, 0), Vector3(width + 0.55, 0.45, depth + 0.55), INK)
	part(self, cube, Vector3(0, -0.29, 0), Vector3(width + 0.63, 0.08, depth + 0.63), STEEL)
	part(self, cube, Vector3(0, -0.16, 0), Vector3(width + 0.73, 0.24, depth + 0.73), INK)
	for side in [-1, 1]:
		for i in range(-8, 9):
			part(self, cube, Vector3(i, -0.02, side * (depth * 0.5 + 0.18)), Vector3(0.055, 0.03, 0.16), STEEL)
		for i in [-1, 1]:
			var accent := CYAN if i < 0 else GOLD
			part(self, cube, Vector3(i * (width * 0.5 + 0.17), 0, side * (depth * 0.5 - 0.42)), Vector3(0.08, 0.04, 0.92), accent, true)
			part(self, cube, Vector3(i * (width * 0.5 - 0.27), 0, side * (depth * 0.5 + 0.18)), Vector3(0.83, 0.04, 0.08), accent, true)

func tile(pos: Vector3, wall: bool, index: int) -> void:
	part(self, cube, pos - Vector3.UP * 0.05, Vector3(0.966, 0.1, 0.966), Color("283c54") if index % 2 else Color("2e415b"))
	if not wall:
		return
	var body := StaticBody3D.new()
	add_child(body)
	body.position = pos - Vector3.UP * 0.18
	var collider := CollisionShape3D.new()
	var shape := BoxShape3D.new()
	shape.size = Vector3(1, 0.78, 1)
	collider.shape = shape
	collider.position.y = 0.39
	body.add_child(collider)
	part(body, cube, Vector3(0, 0.13, 0), Vector3(0.98, 0.26, 0.98), INK)
	part(body, cube, Vector3(0, 0.46, 0), Vector3(0.946, 0.55, 0.946), Color("627a96"))
	part(body, cube, Vector3(0, 0.756, 0), Vector3(0.91, 0.058, 0.91), Color("98aec2"))
	if index % 4 == 0:
		for i in range(3):
			part(body, cube, Vector3(-0.2 + i * 0.2, 0.792, 0), Vector3(0.083, 0.015, 0.42), STEEL).rotation.y = -0.35
	else:
		part(body, cube, Vector3(-0.26, 0.79, 0.34), Vector3(0.2, 0.016, 0.041), STEEL)

func bot(body: CharacterBody3D, color: Color) -> Node3D:
	var shell := Node3D.new()
	body.add_child(shell)
	part(shell, drum, Vector3(0, 0.18, 0), Vector3(0.64, 0.25, 0.64), INK)
	part(shell, drum, Vector3(0, 0.36, 0), Vector3(0.77, 0.25, 0.77), color)
	part(shell, drum, Vector3(0, 0.645, 0), Vector3(0.84, 0.39, 0.84), Color("101829"))
	part(shell, drum, Vector3(0, 0.902, 0), Vector3(0.86, 0.17, 0.86), color)
	part(shell, drum, Vector3(0, 1.007, 0), Vector3(0.65, 0.05, 0.65), color, true)
	part(shell, drum, Vector3(-0.22, 1.13, -0.09), Vector3(0.04, 0.3, 0.04), INK)
	part(shell, drum, Vector3(-0.22, 1.29, -0.09), Vector3(0.13, 0.105, 0.13), Color.WHITE, true)
	for side in [-1, 1]:
		part(shell, cube, Vector3(0.145 * side, 0.71, 0.416), Vector3(0.105, 0.193, 0.055), color, true)
		part(shell, drum, Vector3(0.43 * side, 0.57, 0), Vector3(0.31, 0.12, 0.31), color).rotation.z = PI / 2
	return shell

func pad(pos: Vector3, color: Color) -> void:
	part(self, drum, pos + Vector3.UP * 0.018, Vector3(1, 0.036, 1), color, true)
	part(self, drum, pos + Vector3.UP * 0.04, Vector3(0.86, 0.02, 0.86), INK)

func show_paths(paths: Array, selected: int) -> void:
	for child in routes.get_children():
		child.queue_free()
	for lane in [1 - selected, selected]:
		var color := CYAN if lane == 0 else GOLD
		var active: bool = lane == selected
		var width := 0.114 if active else 0.065
		var height := 0.066 if active else 0.04
		var path: Array = paths[lane]
		for i in range(1, path.size()):
			var a: Vector3 = path[i - 1].position
			var b: Vector3 = path[i].position
			for t in ([0.5] if active else [0.25, 0.75]):
				var line := part(routes, cube, a.lerp(b, t) + Vector3.UP * height,
						Vector3(width, 0.016, 1.0 if active else 0.22), color, true)
				if a.x != b.x:
					line.rotation.y = PI / 2
			if active:
				part(routes, drum, b + Vector3.UP * height, Vector3(0.175, 0.024, 0.175), color, true)
