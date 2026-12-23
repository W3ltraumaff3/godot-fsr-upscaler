# SPDX-License-Identifier: MIT
# Written by an AI (Claude), see "Made with AI" in README.md.
extends Node3D
## Compares FSR 4 / 3.1 from the addon with the engine's own upscalers.
##
## Keys: 1 to 5 choose the upscaler, Up/Down the render scale, Left/Right the
## addon's sharpness, V the FSR version, Space stops the camera.
##
## Self test (for example after an engine update):
##   godot --path . -- --check [--shots FOLDER]
## It runs every mode over the same camera path, compares the last picture with
## the native one and ends with exit code 0 when all of them drew the scene.

enum Mode { ADDON, FSR2, FSR1, BILINEAR, NATIVE }

const NAMES: Array[String] = ["Addon", "Engine FSR 2", "Engine FSR 1", "Bilinear", "Native"]
const SCALES: Array[float] = [0.5, 0.59, 0.67, 0.77]
const CHECK_STEP := 1.0 / 60.0
const CHECK_FRAMES := 90
## Frames the addon gets to load AMD's library and make its context.
const CHECK_PATIENCE := 900

var fsr: FsrUpscaler
var mode := Mode.ADDON
var scale_index := 1
var time := 0.0
var paused := false
var checking := false
var camera := Camera3D.new()
var label := Label.new()
var spinners: Array[Node3D] = []


func _ready() -> void:
	_build_world()
	_build_label()
	fsr = FsrUpscaler.new()
	fsr.sharpness = 0.2
	fsr.gave_up.connect(func() -> void: print("The addon gave up: ", FsrUpscaler.failure()))
	var compositor := Compositor.new()
	compositor.compositor_effects = [fsr]
	(get_node("World") as WorldEnvironment).compositor = compositor
	fsr.attach(get_viewport())
	_apply()
	_place()
	if "--check" in OS.get_cmdline_user_args():
		_check()


func _process(delta: float) -> void:
	if checking:
		return
	if not paused:
		time += delta
	_place()
	label.text = _status()


func _unhandled_key_input(event: InputEvent) -> void:
	var key := event as InputEventKey
	if checking or key == null or not key.pressed:
		return
	match key.keycode:
		KEY_1, KEY_2, KEY_3, KEY_4, KEY_5:
			mode = (key.keycode - KEY_1) as Mode
		KEY_UP:
			scale_index = mini(scale_index + 1, SCALES.size() - 1)
		KEY_DOWN:
			scale_index = maxi(scale_index - 1, 0)
		KEY_RIGHT:
			fsr.sharpness = minf(fsr.sharpness + 0.1, 1.0)
		KEY_LEFT:
			fsr.sharpness = maxf(fsr.sharpness - 0.1, 0.0)
		KEY_V:
			_next_version()
		KEY_SPACE:
			paused = not paused
		_:
			return
	_apply()


## The upscaler of the chosen mode. The addon and FSR 2 share one scaling mode:
## `active` decides which of the two does the work.
func _apply() -> void:
	var vp := get_viewport()
	var temporal := mode == Mode.ADDON or mode == Mode.FSR2
	fsr.active = mode == Mode.ADDON
	vp.msaa_3d = Viewport.MSAA_DISABLED if temporal else Viewport.MSAA_4X
	vp.scaling_3d_scale = 1.0 if mode == Mode.NATIVE else SCALES[scale_index]
	if temporal:
		vp.scaling_3d_mode = Viewport.SCALING_3D_MODE_FSR2
	elif mode == Mode.FSR1:
		vp.scaling_3d_mode = Viewport.SCALING_3D_MODE_FSR
	else:
		vp.scaling_3d_mode = Viewport.SCALING_3D_MODE_BILINEAR


func _next_version() -> void:
	var ids: Array[int] = []
	for v in FsrUpscaler.versions():
		ids.append(int(v["id"]))
	if not ids.is_empty():
		fsr.force_version = ids[(ids.find(fsr.force_version) + 1) % ids.size()]


func _status() -> String:
	var vp := get_viewport()
	var size := get_window().size
	var lines := PackedStringArray()
	var running := fsr.running_version(vp)
	var what := NAMES[mode]
	if mode == Mode.ADDON:
		if running != "":
			what = "%s (version %s)" % [FsrUpscaler.product_name(running), running]
		elif fsr.state(vp) == FsrUpscaler.State.PREPARING:
			what = "getting ready, the engine's FSR 2 fills in"
		else:
			what = "not available here, the engine's FSR 2 runs"
	lines.append("%s: %s" % [mode + 1, what])
	lines.append("%d x %d -> %d x %d, %d frames/s" % [
			roundi(size.x * vp.scaling_3d_scale), roundi(size.y * vp.scaling_3d_scale), size.x, size.y,
			Engine.get_frames_per_second()])
	if mode == Mode.ADDON:
		lines.append("sharpness %.1f" % fsr.sharpness)
	lines.append("")
	for i in NAMES.size():
		lines.append("%d  %s" % [i + 1, NAMES[i]])
	lines.append("Up/Down scale, Left/Right sharpness, V version, Space stop")
	return "\n".join(lines)


# --- self test ----------------------------------------------------------------

func _check() -> void:
	checking = true
	label.hide()
	var args := OS.get_cmdline_user_args()
	var at := args.find("--shots")
	var folder := args[at + 1] if at >= 0 and at + 1 < args.size() else ""
	print("versions: ", FsrUpscaler.versions(), " by default: ", FsrUpscaler.default_name())
	var good := true
	var reference := await _run_mode(Mode.NATIVE)
	_save(reference, folder, "native")
	for m: Mode in [Mode.BILINEAR, Mode.FSR1, Mode.FSR2]:
		good = _judge(NAMES[m], await _run_mode(m), reference, folder) and good
	if not FsrUpscaler.available():
		good = _judge("Addon, not available, so FSR 2", await _run_mode(Mode.ADDON), reference, folder) and good
	for v in FsrUpscaler.versions():
		fsr.force_version = int(v["id"])
		var picture := await _run_mode(Mode.ADDON)
		var running := fsr.running_version(get_viewport())
		var right := running == str(v["name"])
		if not right:
			printerr("version %s does not run (runs: '%s', %s)" % [v["name"], running, FsrUpscaler.failure()])
		good = _judge("Addon %s" % v["name"], picture, reference, folder) and right and good
	print("diagnostics:\n", FsrUpscaler.diagnostics())
	print("RESULT: ", "ok" if good else "FAILED")
	get_tree().quit(0 if good else 1)


## The same camera path for every mode; the picture of its last frame.
func _run_mode(m: Mode) -> Image:
	mode = m
	_apply()
	time = 0.0
	_place()
	for i in CHECK_PATIENCE:
		await get_tree().process_frame
		if m != Mode.ADDON or not FsrUpscaler.available() or fsr.failure() != "" \
				or fsr.state(get_viewport()) == FsrUpscaler.State.RUNNING and _right_version():
			break
	fsr.reset_history()
	for i in CHECK_FRAMES:
		time = i * CHECK_STEP
		_place()
		await RenderingServer.frame_post_draw
	return get_viewport().get_texture().get_image()


func _right_version() -> bool:
	for v in FsrUpscaler.versions():
		if int(v["id"]) == fsr.force_version:
			return str(v["name"]) == fsr.running_version(get_viewport())
	return true


func _judge(what: String, picture: Image, reference: Image, folder: String) -> bool:
	var difference: Dictionary = picture.compute_image_metrics(reference, false)
	var psnr := float(difference["peak_snr"])
	print("%-34s %5.1f dB against native" % [what, psnr])
	_save(picture, folder, what.to_lower().replace(" ", "_").replace(",", ""))
	return psnr > 20.0


func _save(picture: Image, folder: String, file: String) -> void:
	if folder != "":
		DirAccess.make_dir_recursive_absolute(folder)
		picture.save_png(folder.path_join(file + ".png"))


# --- the scene ----------------------------------------------------------------

func _place() -> void:
	var angle := 0.6 + time * 0.12
	camera.position = Vector3(cos(angle) * 11.0, 3.2 + sin(time * 0.3), sin(angle) * 11.0)
	camera.look_at(Vector3(0.0, 1.2, 0.0))
	for i in spinners.size():
		spinners[i].rotation.y = time * (0.6 + 0.25 * i)


## Things upscalers find hard: thin posts and wires, a fine pattern that runs
## to the horizon, blades of grass, and objects that move by themselves.
func _build_world() -> void:
	var sky := Sky.new()
	sky.sky_material = ProceduralSkyMaterial.new()
	var environment := Environment.new()
	environment.background_mode = Environment.BG_SKY
	environment.sky = sky
	environment.tonemap_mode = Environment.TONE_MAPPER_AGX
	var world := WorldEnvironment.new()
	world.name = "World"
	world.environment = environment
	add_child(world)
	var sun := DirectionalLight3D.new()
	sun.rotation_degrees = Vector3(-42.0, -65.0, 0.0)
	sun.light_energy = 1.4
	sun.shadow_enabled = true
	add_child(sun)
	camera.fov = 55.0
	add_child(camera)

	var ground := PlaneMesh.new()
	ground.size = Vector2(300.0, 300.0)
	_add(ground, _tiles(), Vector3.ZERO)
	var post := BoxMesh.new()
	post.size = Vector3(0.07, 1.6, 0.07)
	var wire := BoxMesh.new()
	wire.size = Vector3(20.0, 0.02, 0.02)
	var dark := _plain(Color(0.12, 0.11, 0.1))
	for i in 41:
		_add(post, dark, Vector3(-10.0 + i * 0.5, 0.8, -4.5))
	for i in 6:
		_add(wire, dark, Vector3(0.0, 0.25 + i * 0.25, -4.5))
	var shapes: Array[Mesh] = [BoxMesh.new(), TorusMesh.new(), PrismMesh.new()]
	var colours: Array[Color] = [Color(0.8, 0.25, 0.15), Color(0.9, 0.7, 0.2), Color(0.2, 0.45, 0.75)]
	for i in shapes.size():
		var node := _add(shapes[i], _plain(colours[i]), Vector3(-3.0 + i * 3.0, 1.3, 0.0))
		node.rotation.x = 0.5
		spinners.append(node)
	_build_grass()


func _build_grass() -> void:
	var blade := PrismMesh.new()
	blade.size = Vector3(0.05, 0.6, 0.01)
	blade.material = _plain(Color(0.3, 0.5, 0.15))
	var grass := MultiMesh.new()
	grass.transform_format = MultiMesh.TRANSFORM_3D
	grass.mesh = blade
	grass.instance_count = 6000
	var random := RandomNumberGenerator.new()
	random.seed = 7
	for i in grass.instance_count:
		var turn := Basis(Vector3.UP, random.randf() * TAU).rotated(Vector3.RIGHT, random.randf_range(-0.3, 0.3))
		grass.set_instance_transform(i, Transform3D(turn, Vector3(random.randf_range(-9.0, 9.0), 0.28, random.randf_range(1.8, 6.0))))
	var node := MultiMeshInstance3D.new()
	node.multimesh = grass
	add_child(node)


func _add(mesh: Mesh, material: Material, where: Vector3) -> MeshInstance3D:
	var node := MeshInstance3D.new()
	node.mesh = mesh
	node.material_override = material
	node.position = where
	add_child(node)
	return node


func _plain(colour: Color) -> StandardMaterial3D:
	var material := StandardMaterial3D.new()
	material.albedo_color = colour
	material.roughness = 0.7
	return material


func _tiles() -> StandardMaterial3D:
	const HALF := 64
	const LIGHT := Color(0.62, 0.58, 0.52)
	const DARK := Color(0.45, 0.42, 0.38)
	const JOINT := Color(0.2, 0.19, 0.18)
	var image := Image.create_empty(HALF * 2, HALF * 2, false, Image.FORMAT_RGB8)
	image.fill(LIGHT)
	image.fill_rect(Rect2i(0, 0, HALF, HALF), DARK)
	image.fill_rect(Rect2i(HALF, HALF, HALF, HALF), DARK)
	for i: int in [0, HALF]:
		image.fill_rect(Rect2i(i, 0, 3, HALF * 2), JOINT)
		image.fill_rect(Rect2i(0, i, HALF * 2, 3), JOINT)
	image.generate_mipmaps()
	var material := StandardMaterial3D.new()
	material.albedo_texture = ImageTexture.create_from_image(image)
	material.texture_filter = BaseMaterial3D.TEXTURE_FILTER_LINEAR_WITH_MIPMAPS_ANISOTROPIC
	material.uv1_scale = Vector3(150.0, 150.0, 1.0)
	return material


func _build_label() -> void:
	label.position = Vector2(16.0, 12.0)
	label.add_theme_color_override("font_outline_color", Color.BLACK)
	label.add_theme_constant_override("outline_size", 6)
	add_child(label)
