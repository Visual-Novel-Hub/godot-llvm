extends Node2D
# Scripts see a property access before the engine does.
var log := PackedStringArray()

func _set(property: StringName, value: Variant) -> bool:
	log.append("%s=%s" % [property, value])
	return property == &"rotation"

func _get(property: StringName) -> Variant:
	return 0.125 if property == &"skew" else null
