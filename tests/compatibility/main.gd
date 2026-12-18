extends ColorRect

func _ready():
	# Keep the canvas on the left and draw a 3D surface on the right.
	size.x = 64
	var camera := Camera3D.new()
	camera.position.z = 2
	add_child(camera)
	var mesh := MeshInstance3D.new()
	mesh.mesh = QuadMesh.new()
	mesh.mesh.size = Vector2(4, 4)
	var surface := ShaderMaterial.new()
	surface.shader = preload("res://surface.gdshader")
	mesh.material_override = surface
	add_child(mesh)

	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	var image := get_viewport().get_texture().get_image()
	var right := image.get_pixel(96, 64)
	if right.g < 0.98 or right.r > 0.02 or right.b > 0.02:
		push_error("Unexpected spatial color %s" % right)
		get_tree().quit(1)
		return
	var pixel := image.get_pixel(32, 64)
	if abs(pixel.r - 0.25) > 0.02 or abs(pixel.g - 0.375) > 0.02 or abs(pixel.b - 0.25) > 0.02:
		push_error("Unexpected material color %s" % pixel)
		get_tree().quit(1)
		return
	print("Compatibility readback ", image.get_data().hex_encode().sha256_text())
	get_tree().quit()
