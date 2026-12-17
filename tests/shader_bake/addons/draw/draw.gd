@tool
extends EditorPlugin

class Capture extends EditorExportPlugin:
	var material: ShaderMaterial
	var shader: Shader

	func _get_name() -> String:
		return "AfterExportDraw"

	func _begin_customize_resources(_platform: EditorExportPlatform, _features: PackedStringArray) -> bool:
		return true

	func _get_customization_configuration_hash() -> int:
		return 1

	func _customize_resource(asset: Resource, path: String) -> Resource:
		if asset is Shader and path == "res://visible.gdshader":
			shader = asset
		elif asset is ShaderMaterial and path == "res://visible.tres":
			material = asset
		return null

var hook := Capture.new()

func _enter_tree():
	if OS.get_environment("GODOT_LLVM_BAKE_TEST").is_empty():
		return
	add_export_plugin(hook)
	call_deferred("run_test")

func _exit_tree():
	if not OS.get_environment("GODOT_LLVM_BAKE_TEST").is_empty():
		remove_export_plugin(hook)

func run_test():
	await get_tree().process_frame
	while EditorInterface.get_resource_filesystem().is_scanning():
		await get_tree().process_frame
	var platform := EditorExportPlatformAndroid.new()
	var preset := platform.create_preset()
	preset.set("shader_baker/enabled", true)
	preset.set("architectures/arm64-v8a", true)
	preset.set("architectures/armeabi-v7a", false)
	preset.set("gradle_build/use_gradle_build", false)
	print("BAKE_TEST export start")
	var err := platform.export_zip(preset, false, OS.get_environment("GODOT_LLVM_BAKE_TEST"))
	print("BAKE_TEST export end ", err)
	if OS.get_environment("GODOT_LLVM_BAKE_REPEAT") == "1":
		# A cache hit skips _customize_resource, so there is no retained material.
		get_tree().quit(0 if err == OK else 25)
		return
	if err != OK or hook.shader == null or hook.material == null:
		get_tree().quit(25)
		return
	# Use the exported material with its original uniform values first.
	# The first local draw must initialize the deferred host variants.
	var vp := SubViewport.new()
	vp.size = Vector2i(16, 8)
	vp.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	vp.disable_3d = true
	add_child(vp)
	var box := ColorRect.new()
	box.size = Vector2(16.0, 8.0)
	box.material = hook.material
	vp.add_child(box)
	var total := 0
	# Moving the edge after the first draw checks subsequent uniform uploads.
	for edge in [6, 12, 3]:
		if edge != 6:
			hook.material.set_shader_parameter("edge", float(edge) / 16.0)
		await get_tree().process_frame
		RenderingServer.force_draw(false, 1.0 / 60.0)
		total += check_colors(vp.get_texture().get_image(), edge)
	print("BAKE_TEST correct after export ", total, "/384")
	vp.queue_free()
	await get_tree().process_frame
	get_tree().quit(0 if total == 384 else 26)

func check_colors(img: Image, edge: int) -> int:
	var matched := 0
	for y in img.get_height():
		for x in img.get_width():
			var expected := Color.RED if x < edge else Color.GREEN
			matched += int(img.get_pixel(x, y).is_equal_approx(expected))
	return matched
