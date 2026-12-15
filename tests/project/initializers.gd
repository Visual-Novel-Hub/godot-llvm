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
	var flipped: bool = false
	var point: Vector3 = Vector3.ONE
	var snapshot: int = state["seed"]
	@onready var anchor: Node = $Anchor
	@onready var last: int = record_step("child_ready")

	static func _static_init() -> void:
		state["seed"] = initial_seed + 1

	func _init() -> void:
		state["instances"] += 1
		values["number"] = state["instances"]
		record_step("init")

	func shift_point(offset: Vector3) -> Vector3:
		flipped = not flipped
		point += offset
		return point

	func shift_snapshot(offset: int) -> void:
		if offset == 0:
			return
		snapshot += offset

	func _ready() -> void:
		record_step("ready")

static func update_children(a: Child, b: Child, steps: int) -> int:
	for i in steps:
		a.snapshot += i
		b.snapshot *= 2
	return a.snapshot

static func update_parent(value: Parent, change: int) -> int:
	if change == 0:
		return 0
	value.first += change
	return value.first

static func indexed_fields(items: Array[Child], index: int, delta: int) -> int:
	items[index].snapshot += delta
	items[-1].point += Vector3.RIGHT
	return items[index].snapshot * 2 + items[0].snapshot

static func null_checks(value: Variant) -> bool:
	return value == null and null == value and not (value != null or null != value)

static func frame_loop(scale: float, count: int, log: Array) -> float:
	var total := 0.0
	for i in count:
		total += scale * i
		total -= scale
	log.append(total)
	return total * scale

static func run_initializers(parent: Node) -> bool:
	var log := []
	if frame_loop(2.0, 4, log) != 8.0 or frame_loop(1.0, 0, log) != 0.0 or log != [4.0, 0.0]:
		return false
	if not null_checks(null) or null_checks(0) or null_checks(false):
		return false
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
		# Two references to the same slot must observe each other's stores.
		var alias_ok := update_children(child, child, 2) == 170 and child.snapshot == 170
		alias_ok = alias_ok and child.shift_point(Vector3.RIGHT) == Vector3(2, 1, 1) and child.flipped
		alias_ok = alias_ok and child.shift_point(Vector3.LEFT) == Vector3.ONE and not child.flipped
		child.shift_snapshot(0)
		child.shift_snapshot(-2)
		alias_ok = alias_ok and child.snapshot == 168
		# A subclass and an unused null receiver both take the original body.
		var fallback_ok := update_parent(as_parent, 2) == 8 and child.first == 8 and update_parent(null, 0) == 0
		var items: Array[Child] = [child, child]
		alias_ok = alias_ok and indexed_fields(items, 1, 2) == 510 and child.point == Vector3(2, 1, 1)
		var alive := child != null and null != child and not null_checks(child)
		child.free()
		if not (alive and child == null and null == child and null_checks(child)):
			return false
		if not (before and ordered and ready_ok and shared and inherited and alias_ok and fallback_ok):
			return false
	return true
