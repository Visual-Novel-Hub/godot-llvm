class_name Geodesics
extends RefCounted
## Free fall in the Kerr metric. Units: G = c = M = 1, spin axis Y, prograde orbits turn z -> x.
##
## Each body keeps position, spatial momentum and energy per unit mass in Kerr-Schild
## coordinates. RK4 integrates H = 1/2 (-E^2 + p.p - f (E + l.p)^2) in coordinate time.

const STRIDE := 7

var spin := 0.7
var state := PackedFloat64Array()
## Proper time per coordinate time of every body.
var rates := PackedFloat64Array()


func horizon() -> float:
	return 1.0 + sqrt(1.0 - spin * spin)


## Innermost stable circular orbit for prograde motion (Bardeen, Press and Teukolsky).
func innermost_orbit() -> float:
	var z1 := 1.0 + pow(1.0 - spin * spin, 1.0 / 3.0) * (pow(1.0 + spin, 1.0 / 3.0) + pow(1.0 - spin, 1.0 / 3.0))
	var z2 := sqrt(3.0 * spin * spin + z1 * z1)
	return 3.0 + z2 - sqrt((3.0 - z1) * (3.0 + z1 + 2.0 * z2))


func resize(count: int) -> void:
	state.resize(count * STRIDE)
	rates.resize(count)


func radius(x: float, y: float, z: float) -> float:
	var b := x * x + y * y + z * z - spin * spin
	return sqrt(0.5 * (b + sqrt(b * b + 4.0 * spin * spin * y * y)))


## Set a body from its coordinate velocity dx/dt. Returns false for speeds outside the light cone.
func launch(index: int, x: float, y: float, z: float, vx: float, vy: float, vz: float) -> bool:
	var r := radius(x, y, z)
	var k := 1.0 / (r * r + spin * spin)
	var lx := (r * x - spin * z) * k
	var ly := y / r
	var lz := (r * z + spin * x) * k
	var f := 2.0 * r * r * r / (r * r * r * r + spin * spin * y * y)
	var q := 1.0 + lx * vx + ly * vy + lz * vz
	var norm := 1.0 - vx * vx - vy * vy - vz * vz - f * q * q
	if norm <= 0.0:
		return false
	var ut := 1.0 / sqrt(norm)
	var o := index * STRIDE
	state[o] = x
	state[o + 1] = y
	state[o + 2] = z
	state[o + 3] = ut * (vx + f * q * lx)
	state[o + 4] = ut * (vy + f * q * ly)
	state[o + 5] = ut * (vz + f * q * lz)
	state[o + 6] = ut * (1.0 - f * q)
	rates[index] = 1.0 / ut
	return true


## A circular orbit through azimuth `phi`, tilted about the X axis.
func launch_circular(index: int, r: float, phi: float, tilt: float) -> void:
	var ring := sqrt(r * r + spin * spin)
	var omega := 1.0 / (r * sqrt(r) + spin)
	var x := ring * cos(phi)
	var z := ring * sin(phi)
	var vx := omega * z
	var vz := -omega * x
	launch(index, x, -z * sin(tilt), z * cos(tilt), vx, -vz * sin(tilt), vz * cos(tilt))


## The conserved value is -1/2 for every free body. The drift measures the integration error.
func hamiltonian(index: int) -> float:
	var o := index * STRIDE
	var x := state[o]
	var y := state[o + 1]
	var z := state[o + 2]
	var px := state[o + 3]
	var py := state[o + 4]
	var pz := state[o + 5]
	var e := state[o + 6]
	var r := radius(x, y, z)
	var k := 1.0 / (r * r + spin * spin)
	var f := 2.0 * r * r * r / (r * r * r * r + spin * spin * y * y)
	var q := e + (r * x - spin * z) * k * px + y / r * py + (r * z + spin * x) * k * pz
	return 0.5 * (px * px + py * py + pz * pz - e * e - f * q * q)


func position(index: int) -> Vector3:
	var o := index * STRIDE
	return Vector3(state[o], state[o + 1], state[o + 2])


## The coordinate velocity dx/dt.
func velocity(index: int) -> Vector3:
	var o := index * STRIDE
	var x := state[o]
	var y := state[o + 1]
	var z := state[o + 2]
	var r := radius(x, y, z)
	var k := 1.0 / (r * r + spin * spin)
	var lx := (r * x - spin * z) * k
	var ly := y / r
	var lz := (r * z + spin * x) * k
	var f := 2.0 * r * r * r / (r * r * r * r + spin * spin * y * y)
	var fq := f * (state[o + 6] + lx * state[o + 3] + ly * state[o + 4] + lz * state[o + 5])
	return Vector3(state[o + 3] - fq * lx, state[o + 4] - fq * ly, state[o + 5] - fq * lz) / (state[o + 6] + fq)


## Advance all bodies by the coordinate time `dt`.
func advance(dt: float) -> void:
	var a := spin
	var a2 := a * a
	var count := rates.size()
	for index in count:
		var o := index * STRIDE
		var x0 := state[o]
		var y0 := state[o + 1]
		var z0 := state[o + 2]
		var px0 := state[o + 3]
		var py0 := state[o + 4]
		var pz0 := state[o + 5]
		var e := state[o + 6]
		var x := x0
		var y := y0
		var z := z0
		var px := px0
		var py := py0
		var pz := pz0
		var sx := 0.0
		var sy := 0.0
		var sz := 0.0
		var spx := 0.0
		var spy := 0.0
		var spz := 0.0
		var rate := 1.0
		for stage in 4:
			var b := x * x + y * y + z * z - a2
			var s := sqrt(b * b + 4.0 * a2 * y * y)
			var r2 := 0.5 * (b + s)
			var r := sqrt(r2)
			var k := 1.0 / (r2 + a2)
			var den := r2 * r2 + a2 * y * y
			var d := 1.0 / den
			var f := 2.0 * r * r2 * d
			var lx := (r * x - a * z) * k
			var ly := y / r
			var lz := (r * z + a * x) * k
			var q := e + lx * px + ly * py + lz * pz
			# Dividing by dt/ds turns the affine parameter into coordinate time.
			var per_time := 1.0 / (e + f * q)
			var dx := (px - f * q * lx) * per_time
			var dy := (py - f * q * ly) * per_time
			var dz := (pz - f * q * lz) * per_time

			var rs := 1.0 / (r * s)
			var rx := r2 * x * rs
			var ry := (r2 + a2) * y * rs
			var rz := r2 * z * rs
			var fr := 2.0 * r2 * d * d
			var fc := fr * (3.0 * den - 4.0 * r2 * r2)
			var along := x * px + z * pz
			var around := x * pz - z * px
			var c := along * k - 2.0 * r * (r * along + a * around) * k * k - y * py / r2
			var qf := 0.5 * q * q * per_time
			var ql := f * q * per_time
			var dpx := qf * fc * rx + ql * (c * rx + (r * px + a * pz) * k)
			var dpy := qf * (fc * ry - fr * 2.0 * a2 * r * y) + ql * (c * ry + py / r)
			var dpz := qf * fc * rz + ql * (c * rz + (r * pz - a * px) * k)

			var weight := 1.0 if stage == 0 or stage == 3 else 2.0
			sx += weight * dx
			sy += weight * dy
			sz += weight * dz
			spx += weight * dpx
			spy += weight * dpy
			spz += weight * dpz
			var h := dt if stage == 2 else 0.5 * dt
			if stage < 3:
				x = x0 + h * dx
				y = y0 + h * dy
				z = z0 + h * dz
				px = px0 + h * dpx
				py = py0 + h * dpy
				pz = pz0 + h * dpz
			rate = per_time
		var w := dt / 6.0
		state[o] = x0 + w * sx
		state[o + 1] = y0 + w * sy
		state[o + 2] = z0 + w * sz
		state[o + 3] = px0 + w * spx
		state[o + 4] = py0 + w * spy
		state[o + 5] = pz0 + w * spz
		rates[index] = rate
