extends Node

var frames := 0

func _process(_delta: float) -> void:
	frames += 1
	if frames == 10:
		print("RENDERED ", RenderingServer.get_current_rendering_driver_name(), " ", RenderingServer.get_current_rendering_method())
