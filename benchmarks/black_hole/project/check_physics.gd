extends SceneTree
## godot --headless --path benchmarks/black_hole/project --script check_physics.gd


func _initialize() -> void:
	await process_frame
	var g := Geodesics.new()
	g.resize(3)
	g.launch_circular(0, 22.0, 0.3, 0.0)
	g.launch_circular(1, 8.0, 1.0, 0.0)
	g.launch_circular(2, 22.0, 0.3, 0.2)
	var period := TAU * (22.0 * sqrt(22.0) + g.spin)
	var steps := 4000
	var worst := 0.0
	for i in steps:
		g.advance(period / steps)
		for j in 3:
			worst = maxf(worst, absf(g.hamiltonian(j) + 0.5))
	var o := g.state
	var back := Vector3(o[0], o[1], o[2]).distance_to(Vector3(cos(0.3), 0.0, sin(0.3)) * sqrt(22.0 * 22.0 + 0.49))
	var r8 := g.radius(o[7], o[8], o[9])
	# Known values: the ISCO at a = 0.7 is 3.3931 M and dtau/dt of a circular orbit is analytic.
	var w := 22.0 * sqrt(22.0)
	var rate := sqrt(22.0 ** 3 - 3.0 * 22.0 ** 2 + 2.0 * 0.7 * w) / (w + 0.7)
	prints("closure", back, "radius drift", absf(r8 - 8.0), "H drift", worst,
			"ISCO", g.innermost_orbit(), "dtau/dt error", absf(g.rates[0] - rate))
	var ok := back < 1e-3 and absf(r8 - 8.0) < 1e-4 and worst < 1e-8 \
			and absf(g.innermost_orbit() - 3.3931) < 1e-3 and absf(g.rates[0] - rate) < 1e-8
	ok = _check_velocity() and ok
	ok = _check_collisions() and ok
	print("PHYSICS OK" if ok else "PHYSICS FAILED")
	quit(0 if ok else 1)


func _check_velocity() -> bool:
	var g := Geodesics.new()
	g.resize(1)
	g.launch_circular(0, 8.0, 1.0, 0.3)
	var before := g.state.duplicate()
	var expected := g.velocity(0)
	var dt := 1e-3
	g.advance(dt)
	var step := Vector3(g.state[0] - before[0], g.state[1] - before[1], g.state[2] - before[2]) / dt
	var error := step.distance_to(expected)
	prints("velocity error", error)
	return error < 1e-4


func _check_collisions() -> bool:
	var g := Geodesics.new()
	g.resize(Debris.FIRST)
	g.launch_circular(0, 22.0, 0.3, 0.1)
	g.launch_circular(1, 17.0, 3.0, 0.0)
	var debris := Debris.new()
	debris.setup(1, g)
	var impacts := Impacts.new()
	root.add_child(impacts)
	var size := debris.size_of(0)
	var mass := size * size * size
	var pace := 6.5
	var dt := pace / 60.0
	var ok := true
	# Offset at the end of the frame, speed in scene units per second, and whether the hull is in the way.
	var cases := [
		[Vector3(4.0, 0.0, 0.6), Vector3(0.0, 0.0, -3.0), true],
		[Vector3(0.0, -4.0, -1.3), Vector3(0.0, 0.0, -150.0), true],
		[Vector3(0.0, 0.0, 1.4), Vector3(0.0, 0.0, -12.0), true],
		[Vector3(2.1, 0.0, -1.0), Vector3(0.0, 0.0, -120.0), false],
		[Vector3(4.0, 0.0, 0.8), Vector3(0.0, 0.0, 6.0), false],
		[Vector3(8.0, 0.0, 0.0), Vector3(-6.0, 0.0, 0.0), false],
	]
	for case: Array in cases:
		var own := g.velocity(0)
		var at: Vector3 = g.position(0) + case[0] / Debris.SCALE
		var relative: Vector3 = case[1] / (Debris.SCALE * pace)
		var v := own + relative
		g.launch(Debris.FIRST, at.x, at.y, at.z, v.x, v.y, v.z)
		debris.near = PackedInt32Array([0])
		impacts.hits = 0
		var kick := impacts.strike(g, debris, Basis.IDENTITY, dt, pace)
		var after := g.velocity(Debris.FIRST)
		var leak := ((after - v) * mass + kick * Impacts.SHIP_MASS).length() / (relative.length() * mass)
		var apart := (after - own - kick).dot(relative) <= 0.0
		var good: bool = impacts.hits == int(case[2]) and leak < 1e-2 and (apart or not case[2]) and (case[2] or kick == Vector3.ZERO)
		prints("collision", case[0], "hits", impacts.hits, "momentum leak", leak, "ok" if good else "WRONG")
		ok = ok and good
	impacts.free()
	debris.free()
	return ok
