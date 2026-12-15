extends RefCounted

class Parent extends Node:
	var history: Array[String] = ["parent"]
	var values: Dictionary[String, int]
	@onready var first: int = record_step("parent_ready")

	func record_step(label: String) -> int:
		history.append(label)
		return history.size()

class Child extends Parent:
	static var state: Dictionary[String, int] = {"seed": 40, "instances": 0}
	static var initial_seed: int = state["seed"] + 1
	var sequence: int = record_step("child")
	var snapshot: int = state["seed"]
	@onready var anchor: Node = $Anchor
	@onready var last: int = record_step("child_ready")

	static func _static_init() -> void:
		state["seed"] = initial_seed + 1

	func _init() -> void:
		state["instances"] += 1
		values["number"] = state["instances"]
		record_step("init")

	func _ready() -> void:
		record_step("ready")

static func run_initializers(parent: Node) -> bool:
	for i in range(2):
		var child := Child.new()
		var marker := Node.new()
		marker.name = "Anchor"
		child.add_child(marker)
		var before := child.history == ["parent", "child", "init"] and child.sequence == 2 and child.first == 0 and child.anchor == null
		parent.add_child(child)
		var ordered := child.history == ["parent", "child", "init", "parent_ready", "child_ready", "ready"]
		var ready_ok := child.first == 4 and child.last == 5 and child.anchor == marker
		var shared := child.snapshot == 42 and child.values["number"] == i + 1
		# A statically known parent can hold a different runtime class.
		var as_parent: Parent = child
		as_parent.first += child.sequence
		var inherited := as_parent.first == 6 and child.first == 6
		child.free()
		if not (before and ordered and ready_ok and shared and inherited):
			return false
	return true
