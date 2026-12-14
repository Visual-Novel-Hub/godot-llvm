extends SceneTree

func _initialize():
	for trial in 8:
		var start := Time.get_ticks_usec()
		var a := two(Vector2(1,2), 180000)
		var t2 := Time.get_ticks_usec()
		var b := three(Vector3(1,2,3), 180000)
		var t3 := Time.get_ticks_usec()
		var c := four(Vector4(1,2,3,4), 180000)
		var end := Time.get_ticks_usec()
		if trial > 0:
			print("LANES ", t2-start, " ", t3-t2, " ", end-t3, " ", a, " ", b, " ", c)
	quit()

func two(x: Vector2, n: int) -> Vector2:
	var y := Vector2(0.5,-0.5)
	for i in n:
		x = (x + y) * 0.99999 - y * 0.5
	return x

func three(x: Vector3, n: int) -> Vector3:
	var y := Vector3(0.5,-0.5,1.25)
	for i in n:
		x = (x + y) * 0.99999 - y * 0.5
	return x

func four(x: Vector4, n: int) -> Vector4:
	var y := Vector4(0.5,-0.5,1.25,-1.25)
	for i in n:
		x = (x + y) * 0.99999 - y * 0.5
	return x
