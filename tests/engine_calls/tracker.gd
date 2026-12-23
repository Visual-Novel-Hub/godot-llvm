extends Node2D
var moves := 0
var seen := Vector2.ZERO
var doomed: Node2D = null

func _notification(what: int) -> void:
	if what == NOTIFICATION_LOCAL_TRANSFORM_CHANGED:
		moves += 1
		seen = get_position()
		if doomed:
			doomed.free()
			doomed = null

func nudge(by: float) -> float:
	rotate(by * 2.0)
	translate(Vector2(by, -by))
	return get_rotation()
