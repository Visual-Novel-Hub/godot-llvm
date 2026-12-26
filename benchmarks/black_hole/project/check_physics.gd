extends SceneTree
## godot --headless --path benchmarks/black_hole/project --script check_physics.gd


func _init() -> void:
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
	print("PHYSICS OK" if ok else "PHYSICS FAILED")
	quit(0 if ok else 1)
