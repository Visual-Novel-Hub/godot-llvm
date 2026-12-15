extends Node

var counter := 10
var reads := 0
var offset := Vector2.ZERO
var inferred := 42:
	get:
		reads += 1
		return inferred

func increment() -> void:
	counter += 1

# This autoload is compiled before the Slots scene is instantiated.
func slot_name(slot: int) -> String:
	return Slots.NAMES[clampi(slot, 1, 2) - 1]

# Only the editor knows the implicit return type of this virtual method.
func _set(property, value):
	return property == &"dynamic_probe" and value == 123
