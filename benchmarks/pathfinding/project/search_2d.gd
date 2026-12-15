extends RefCounted

const Cell = preload("res://cell_2d.gd")

# The queue and parent map hold actual scene nodes. Mark on enqueue to break cycles.
static func bfs(queue: Array[Cell], head: int, goal: Cell, parents: Dictionary) -> bool:
	if head == queue.size():
		return false
	var current := queue[head]
	if current == goal:
		return true
	for neighbor: Cell in current.links:
		if not parents.has(neighbor):
			parents[neighbor] = current
			queue.append(neighbor)
	return bfs(queue, head + 1, goal, parents)

# Returning from a dead end must resume the caller's neighbor iterator.
static func dfs(current: Cell, goal: Cell, parents: Dictionary) -> bool:
	if current == goal:
		return true
	for neighbor: Cell in current.links:
		if not parents.has(neighbor):
			parents[neighbor] = current
			if dfs(neighbor, goal, parents):
				return true
	return false

static func route(start: Cell, goal: Cell, breadth: bool) -> Array[Cell]:
	var parents := {start: null}
	var path: Array[Cell] = []
	var found := false
	if breadth:
		var queue: Array[Cell] = [start]
		found = bfs(queue, 0, goal, parents)
	else:
		found = dfs(start, goal, parents)
	if found:
		var current := goal
		while current != null:
			path.append(current)
			current = parents[current]
		path.reverse()
	return path
