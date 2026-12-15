extends RefCounted

func echo_ref(value: Node) -> Node:
	return value

func via_lambda(n: int) -> int:
	var add := func(x: int) -> int: return x + 1
	return add.call(n)

func describe(value: String) -> String:
	return value.strip_edges()

static func scale_leaf(x: float, factor: float) -> float:
	return x * factor + 2.0

func offset_leaf(x: int) -> int:
	return x + 7

func unwrap(value: Variant) -> Variant:
	match typeof(value):
		TYPE_ARRAY:
			return unwrap(value[0])
		_:
			return value

func virtual_offset(x: int) -> int:
	return offset_leaf(x)

func add_pair(a: int, b: int) -> int:
	return a + b

static func move_if(v: Vector3, enabled: bool) -> Vector3:
	if enabled:
		return shift_twice(v)
	return v

static func shift_twice(v: Vector3) -> Vector3:
	return shift_once(shift_once(v))

static func shift_once(v: Vector3) -> Vector3:
	return v + Vector3(2, 1, 0)

static func flip(value: bool) -> bool:
	return not value

static func copy_box(box: AABB) -> AABB:
	return box

static func countdown(x: int) -> int:
	if x <= 0:
		return 0
	return countdown(x - 1) + 1

static func factorial(n: int) -> int:
	if n <= 1:
		return 1
	return n * factorial(n - 1)

static func sum_to(n: int) -> int:
	if n <= 0:
		return 0
	return n + sum_to(n - 1)

static func fibonacci(n: int) -> int:
	if n < 2:
		return n
	return fibonacci(n - 1) + fibonacci(n - 2)

static func frame_swap(n: int, state: Dictionary, a: Array[int], b: Array[int]) -> int:
	if n == 0:
		return a[0]
	state[0] = n
	return frame_swap(n - 1, state, b, a)

# A weak reference lets the next call observe the lifetime of the caller's local.
static func retain_local(n: int, state: Dictionary) -> bool:
	if n == 0:
		return state[0].get_ref() != null
	var owner := RefCounted.new()
	state[0] = weakref(owner)
	return retain_local(n - 1, state)

static func retain_array(n: int, state: Dictionary) -> bool:
	if n == 0:
		return state[0].get_ref() != null
	var items: Array[RefCounted] = [RefCounted.new()]
	state[0] = weakref(items[0])
	return retain_array(n - 1, state)

# Both the local and the order of writes must survive each recursive call.
static func unwind(n: int, path: Array[int]) -> int:
	if n == 0:
		return 0
	var saved := n * 2 + 1
	var previous := unwind(n - 1, path)
	path.append(saved)
	return saved - previous

func recursive_instance(n: int) -> int:
	if n == 0:
		return 0
	return n - recursive_instance(n - 1)

static func tail_sum(n: int, acc: int) -> int:
	if n <= 0:
		return acc
	return tail_sum(n - 1, acc + n)

func tail_instance(n: int, acc: int) -> int:
	if n <= 0:
		return acc
	return tail_instance(n - 1, acc + n)

static func tail_even(n: int) -> bool:
	if n <= 0:
		return true
	return tail_odd(n - 1)

static func tail_odd(n: int) -> bool:
	if n <= 0:
		return false
	return tail_even(n - 1)

static func tail_swap(n: int, a: Vector3, b: Vector3) -> Vector3:
	if n <= 0:
		return a
	if n > 1:
		return tail_swap(n - 2, a, b)
	return tail_swap(n - 1, b, a)

static func mixed_a(n: int) -> int:
	if n <= 0:
		return 0
	return mixed_b(n - 1)

static func mixed_b(n: int) -> int:
	if n <= 0:
		return 0
	return mixed_a(n - 1) + 1

func first_step(n: int, acc: int) -> int:
	if n <= 0:
		return acc
	return second_step(n - 1, acc + 1)

func second_step(n: int, acc: int) -> int:
	if n <= 0:
		return acc
	return first_step(n - 1, acc + 2)

static func dfs_graph(graph: Array, node: int, order: Array[int]) -> void:
	if node in order:
		return
	order.append(node)
	for child: int in graph[node]:
		dfs_graph(graph, child, order)

# Hash the preorder traversal of a binary tree numbered from 1.
static func dfs_tree(size: int, node: int, acc: int) -> int:
	acc = (acc * 31 + node) & 0x7fffffff
	if node * 2 <= size:
		acc = dfs_tree(size, node * 2, acc)
	if node * 2 + 1 <= size:
		acc = dfs_tree(size, node * 2 + 1, acc)
	return acc

# The previous node tells us whether we're entering the subtree or returning from a child.
static func dfs_tail(size: int, previous: int, node: int, acc: int, chain: bool) -> int:
	if node == 0:
		return acc
	var left := node * 2
	var parent := node >> 1
	if chain:
		left = node + 1
		parent = node - 1
	if previous < node:
		acc = (acc * 31 + node) & 0x7fffffff
		if left <= size:
			return dfs_tail(size, node, left, acc, chain)
	elif not chain and previous == left and left + 1 <= size:
		return dfs_tail(size, node, left + 1, acc, chain)
	return dfs_tail(size, node, parent, acc, chain)

static func bfs_graph(graph: Array, queue: Array[int], head: int) -> void:
	if head == queue.size():
		return
	for child: int in graph[queue[head]]:
		if child not in queue:
			queue.append(child)
	bfs_graph(graph, queue, head + 1)

# Recurse once per level. Visit right siblings first so the order differs from node IDs.
static func bfs_levels(size: int, queue: Array[int], head: int, acc: int) -> int:
	var end := queue.size()
	if head == end:
		return acc
	while head < end:
		var node := queue[head]
		acc = (acc * 31 + node) & 0x7fffffff
		if node * 2 + 1 <= size:
			queue.append(node * 2 + 1)
		if node * 2 <= size:
			queue.append(node * 2)
		head += 1
	return bfs_levels(size, queue, head, acc)

# On this tree each level is a contiguous range. Consume one node per tail call.
static func bfs_tail(size: int, first: int, node: int, acc: int) -> int:
	acc = (acc * 31 + node) & 0x7fffffff
	if node > first:
		return bfs_tail(size, first, node - 1, acc)
	first *= 2
	if first > size:
		return acc
	var last := first * 2 - 1
	if last > size:
		last = size
	return bfs_tail(size, first, last, acc)
