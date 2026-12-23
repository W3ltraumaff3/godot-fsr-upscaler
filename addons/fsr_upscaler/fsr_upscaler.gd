# SPDX-License-Identifier: MIT
# Written by an AI (Claude), see "Made with AI" in README.md.
class_name FsrUpscaler
extends CompositorEffect
## AMD FSR 4 / FSR 3.1 for Godot's Forward+ renderer (Windows, Vulkan).
##
## Put one of these at the end of a Compositor's effects, call [method attach]
## for every viewport it should upscale and set those viewports to FSR 2
## (Viewport.SCALING_3D_MODE_FSR2, no MSAA, no FXAA, no TAA). The engine's FSR 2
## runs until the FSR library is ready and takes over again whenever it is not:
## no library, no driver support, an error, [member active] off. Which FSR
## version runs depends on the graphics card, see [method versions].
##
## How it works: the engine keeps jittering the camera (the viewport stays in
## FSR 2 mode), but its render buffers are configured for a temporal upscaler
## that this platform does not have, so the renderer skips its own pass and
## still reads "color_upscaled". This effect fills that texture: one small
## compute pass prepares depth and motion, a second one is
## the place where the native library (native/fsr_upscaler.cpp) puts AMD's
## upscaler into the command buffer. See README.md.

## The library failed and stays off for the rest of this run (see [method failure]);
## the engine's FSR 2 fills in. Emitted once, on the main thread.
signal gave_up

enum State { OFF, UNAVAILABLE, PREPARING, RUNNING, FAILED }

const NATIVE := &"FsrNative"
const CONTEXT := &"fsr_upscaler"
## FfxApiCreateContextUpscaleFlags: HDR, inverted depth, auto exposure, dynamic resolution.
const CONTEXT_FLAGS := (1 << 0) | (1 << 3) | (1 << 5) | (1 << 6)
## A new output size must stay this many frames before a context is made for it.
const SETTLE_FRAMES := 12
## Frames after a takeover in which the plain upscale runs underneath as well.
const COVER_FRAMES := 3
## An unused context (300 MB of video memory at 4K) is released after this many frames.
const KEEP_FRAMES := 120
const MARKER: Array[int] = [0x46535231, 0x9e3779b9, 0x7f4a7c15, 0xc2b2ae35]
const JOB_SIZE := 120
const REQUEST_SIZE := 44

## Upscale through the FSR library. Off = the engine's FSR 2.
var active := true
## 0 = no sharpening pass, 1 = strongest.
var sharpness := 0.0
## Version id to force (see [method versions]), 0 = the best one.
var force_version := 0
## FSR 3.1's own constants, {FfxApiConfigureUpscaleKey: value}, read when its
## context is made; other versions ignore them.
var fsr3_tuning := {}
## A camera that jumps further than this in one frame starts a new history.
var cut_distance := 25.0
var cut_angle := deg_to_rad(40.0)

static var _probed := false
static var _versions: Array[Dictionary] = []
## Why the library was given up for the rest of this run, "" = it was not.
static var _broken := ""
static var _amd := -1
static var _unblocked := false
static var _draining := 0

var _rd: RenderingDevice
var _prepare := RID()
var _prepare_pipeline := RID()
var _upscale := RID()
var _upscale_pipeline := RID()
var _sampler := RID()
var _views: Array[_View] = []
var _frame := 0
var _told := false


class _View:
	var viewport := 0          # instance id
	var target := RID()        # its render target
	var buffers: WeakRef
	var seen := -10            # frame of the last callback
	var wanted := -1000000     # frame it last asked for the upscaler
	var size := Vector2i.ZERO  # output size
	var size_since := 0
	var handle := 0            # FSR context
	var handle_size := Vector2i.ZERO
	var handle_version := 0    # the version it was asked for
	var task := -1
	var result: Array = []     # filled by the worker
	var running := false
	var since := 0             # frame of the takeover
	var reset := true
	var last_us := 0
	var prev_projection := Projection.IDENTITY
	var prev_camera := Transform3D.IDENTITY
	var version := ""
	var mip_bias := 0.0
	var anisotropy := 0


## Everything the native part reads or writes per call, on the worker thread.
class _Request:
	static func run(bytes: PackedByteArray, result: Array) -> void:
		result.append(int(ClassDB.class_call_static(NATIVE, &"create_context", bytes)))


# --- what the game asks -----------------------------------------------------

## An AMD card. Only those can get FSR 4, so a program that asks this first
## leaves AMD's library alone on all others: it is loaded by the first call of
## [method versions] or what builds on it.
static func amd_card() -> bool:
	if _amd < 0:
		_amd = 1 if RenderingServer.get_video_adapter_vendor() == "AMD" else 0
	return _amd == 1


## True when this start of the program can run FSR through the library.
static func available() -> bool:
	return _broken == "" and not versions().is_empty()


## FSR versions this graphics card and driver can run, best first:
## {id: int, name: String}. Empty = the engine's FSR 2 stays.
static func versions() -> Array[Dictionary]:
	if _probed:
		return _versions
	_probed = true
	if not ClassDB.class_exists(NATIVE) or RenderingServer.get_current_rendering_method() != "forward_plus":
		return _versions
	var rd := RenderingServer.get_rendering_device()
	if rd == null or OS.get_name() != "Windows":
		return _versions
	var device := rd.get_driver_resource(RenderingDevice.DRIVER_RESOURCE_LOGICAL_DEVICE, RID(), 0)
	var physical := rd.get_driver_resource(RenderingDevice.DRIVER_RESOURCE_PHYSICAL_DEVICE, RID(), 0)
	if int(ClassDB.class_call_static(NATIVE, &"layer_state", device)) == 0:
		return _versions
	for line: String in str(ClassDB.class_call_static(NATIVE, &"versions", device, physical)).split("\n", false):
		_versions.append({"id": line.get_slice(" ", 0).to_int(), "name": line.get_slice(" ", 1)})
	return _versions


## "FSR 4", "FSR 3.1" ... for a version such as "4.1.2"; "" for none.
static func product_name(version: String) -> String:
	var parts := version.split(".")
	if parts.size() < 2 or not parts[0].is_valid_int():
		return ""
	return "FSR %s" % (parts[0] if int(parts[0]) >= 4 else parts[0] + "." + parts[1])


## The product name of what FSR's library runs on this card by default.
static func default_name() -> String:
	return product_name(str(versions()[0]["name"])) if available() else ""


## Its major version (4, 3 ...), 0 when the library cannot run.
static func major() -> int:
	return str(versions()[0]["name"]).to_int() if available() else 0


## The last start died while FSR was starting, so it was left out this time.
static func blocked_by_crash() -> bool:
	return ClassDB.class_exists(NATIVE) and int(ClassDB.class_call_static(NATIVE, &"guard_state")) != 0


## [method unblock] was called: FSR comes back with the next start.
static func waits_for_restart() -> bool:
	return _unblocked


## Tries again at the next start after [method blocked_by_crash].
static func unblock() -> void:
	if blocked_by_crash():
		_unblocked = true
		ClassDB.class_call_static(NATIVE, &"guard_reset")


## Text for a log or a bug report.
static func diagnostics() -> String:
	if not ClassDB.class_exists(NATIVE):
		return "native library not loaded"
	return "%s%s" % [ClassDB.class_call_static(NATIVE, &"report"), ClassDB.class_call_static(NATIVE, &"last_error")]


func _init() -> void:
	effect_callback_type = EFFECT_CALLBACK_TYPE_POST_TRANSPARENT
	access_resolved_color = true
	access_resolved_depth = true
	needs_motion_vectors = true
	enabled = false
	if available():
		RenderingServer.call_on_render_thread(_setup)
		RenderingServer.frame_pre_draw.connect(_pre_draw)


func attach(viewport: Viewport) -> void:
	for v in _views:
		if v.viewport == viewport.get_instance_id():
			return
	var v := _View.new()
	v.viewport = viewport.get_instance_id()
	v.target = RenderingServer.viewport_get_render_target(viewport.get_viewport_rid())
	_views.append(v)


## What happens in a viewport right now.
func state(viewport: Viewport) -> State:
	if _broken != "":
		return State.FAILED
	if not available():
		return State.UNAVAILABLE
	for v in _views:
		if v.viewport == viewport.get_instance_id():
			if v.running:
				return State.RUNNING
			return State.PREPARING if active and viewport.scaling_3d_mode == Viewport.SCALING_3D_MODE_FSR2 else State.OFF
	return State.OFF


## The exact version that runs in a viewport ("4.1.2"), "" while it does not.
func running_version(viewport: Viewport) -> String:
	for v in _views:
		if v.viewport == viewport.get_instance_id() and v.running:
			return v.version
	return ""


## Why the library was given up for the rest of this run, "" = it was not.
static func failure() -> String:
	return _broken


## Forget the previous frames: call it for a hard cut the camera checks miss.
func reset_history() -> void:
	for v in _views:
		v.reset = true


# --- every frame ------------------------------------------------------------

## Main thread, just before the engine draws: decides who upscales this frame.
func _pre_draw() -> void:
	if _broken != "" and not _told:
		_told = true
		gave_up.emit()
	var shots: Array = []
	var any := false
	for v in _views:
		var vp := instance_from_id(v.viewport) as Viewport
		if vp == null:
			shots.append([v])
			continue
		var want := active and _broken == "" and vp.scaling_3d_mode == Viewport.SCALING_3D_MODE_FSR2 \
				and vp.scaling_3d_scale <= 1.0 and not vp.use_xr
		any = any or want
		shots.append([v, want, log(vp.scaling_3d_scale) / log(2.0) + vp.texture_mipmap_bias, vp.anisotropic_filtering_level])
	if enabled != any:
		enabled = any
	RenderingServer.call_on_render_thread(_before_frame.bind(shots))


func _before_frame(shots: Array) -> void:
	_frame += 1
	if _rd == null:
		return
	ClassDB.class_call_static(NATIVE, &"tick")
	if _broken == "" and int(ClassDB.class_call_static(NATIVE, &"failed")) != 0:
		_give_up(str(ClassDB.class_call_static(NATIVE, &"last_error")))
	for shot: Array in shots:
		var v: _View = shot[0]
		if shot.size() == 1:
			_release(v)
			_views.erase(v)
			continue
		var want := bool(shot[1]) and _broken == ""
		if want:
			v.wanted = _frame
		_poll(v)
		var rb: RenderSceneBuffersRD = v.buffers.get_ref() if v.buffers != null else null
		if rb == null:
			v.running = false
			continue
		v.mip_bias = shot[2]
		v.anisotropy = shot[3]
		var mode := rb.get_scaling_3d_mode()
		# The engine set the buffers up again (size, scale, another mode).
		v.running = v.running and mode == RenderingServer.VIEWPORT_SCALING_3D_MODE_METALFX_TEMPORAL
		var drawn := v.seen >= _frame - 1
		var fits := v.handle > 0 and v.handle_size == rb.get_target_size() and v.handle_version == _version()
		if v.running and not (want and drawn and fits):
			_configure(rb, RenderingServer.VIEWPORT_SCALING_3D_MODE_FSR2, v.mip_bias, v.anisotropy)
			v.running = false
		elif not v.running and want and drawn and fits and mode == RenderingServer.VIEWPORT_SCALING_3D_MODE_FSR2:
			_configure(rb, RenderingServer.VIEWPORT_SCALING_3D_MODE_METALFX_TEMPORAL, v.mip_bias, v.anisotropy)
			rb.create_texture(&"render_buffers", &"color_upscaled", RenderingDevice.DATA_FORMAT_R16G16B16A16_SFLOAT,
					RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice.TEXTURE_USAGE_STORAGE_BIT
					| RenderingDevice.TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RenderingDevice.TEXTURE_USAGE_INPUT_ATTACHMENT_BIT
					| RenderingDevice.TEXTURE_USAGE_CAN_COPY_TO_BIT, RenderingDevice.TEXTURE_SAMPLES_1, rb.get_target_size(), 1, 1, true, false)
			v.running = true
			v.since = _frame
			# Another resolution alone keeps the history: the output size is the same.
		if want:
			_want_context(v, rb.get_target_size())
		elif v.handle > 0 and _frame - v.wanted > KEEP_FRAMES:
			_release(v)


## The engine's own set-up of these buffers with another upscaler in it.
static func _configure(rb: RenderSceneBuffersRD, mode: RenderingServer.ViewportScaling3DMode, mip_bias: float, anisotropy: int) -> void:
	var c := RenderSceneBuffersConfiguration.new()
	c.render_target = rb.get_render_target()
	c.internal_size = rb.get_internal_size()
	c.target_size = rb.get_target_size()
	c.view_count = rb.get_view_count()
	c.scaling_3d_mode = mode
	c.msaa_3d = rb.get_msaa_3d()
	c.screen_space_aa = rb.get_screen_space_aa()
	c.fsr_sharpness = rb.get_fsr_sharpness()
	c.texture_mipmap_bias = mip_bias
	c.anisotropic_filtering_level = anisotropy as RenderingServer.ViewportAnisotropicFiltering
	rb.configure(c)


func _version() -> int:
	return force_version if force_version != 0 else int(versions()[0]["id"])


## Makes a context for this output size on a worker thread (it takes a while).
func _want_context(v: _View, size: Vector2i) -> void:
	if size != v.size:
		v.size_since = _frame if v.size != Vector2i.ZERO else _frame - SETTLE_FRAMES
		v.size = size
	if v.handle > 0 and (v.handle_size != size or v.handle_version != _version()):
		_release(v)
	if v.handle > 0 or v.task >= 0 or _frame - v.size_since < SETTLE_FRAMES or mini(size.x, size.y) < 64:
		return
	var b := PackedByteArray()
	b.resize(REQUEST_SIZE)
	b.encode_u64(0, _rd.get_driver_resource(RenderingDevice.DRIVER_RESOURCE_LOGICAL_DEVICE, RID(), 0))
	b.encode_u64(8, _rd.get_driver_resource(RenderingDevice.DRIVER_RESOURCE_PHYSICAL_DEVICE, RID(), 0))
	b.encode_s64(16, _version())
	# Any render resolution up to the output's: dynamic resolution needs no new context.
	for i in 4:
		b.encode_u32(24 + i * 4, size[i % 2])
	b.encode_u32(40, CONTEXT_FLAGS)
	v.handle_size = size
	v.handle_version = _version()
	v.result = []
	v.task = WorkerThreadPool.add_task(_Request.run.bind(b, v.result), false, "FSR context")


func _poll(v: _View) -> void:
	if v.task < 0 or not WorkerThreadPool.is_task_completed(v.task):
		return
	WorkerThreadPool.wait_for_task_completion(v.task)
	v.task = -1
	v.handle = v.result[0] if not v.result.is_empty() else -1
	if v.handle <= 0:
		v.handle = 0
		_give_up(str(ClassDB.class_call_static(NATIVE, &"last_error")))
		return
	v.version = str(ClassDB.class_call_static(NATIVE, &"context_version", v.handle))
	for key: int in fsr3_tuning:
		ClassDB.class_call_static(NATIVE, &"tune_context", v.handle, key, roundi(float(fsr3_tuning[key]) * 1000.0))
	v.reset = true


static func _release(v: _View) -> void:
	if v.task >= 0:
		WorkerThreadPool.wait_for_task_completion(v.task)
		v.task = -1
		v.handle = v.result[0] if not v.result.is_empty() else 0
	if v.handle > 0:
		ClassDB.class_call_static(NATIVE, &"retire_context", v.handle)
	v.handle = 0


static func _give_up(why: String) -> void:
	_broken = why if why != "" else "unknown error"
	push_warning("FSR upscaler: %s. The engine's FSR 2 runs instead." % _broken)


func _render_callback(_type: int, data: RenderData) -> void:
	var rb := data.get_render_scene_buffers() as RenderSceneBuffersRD
	var scene := data.get_render_scene_data() as RenderSceneDataRD
	if rb == null or scene == null or not _upscale_pipeline.is_valid():
		return
	var v: _View = null
	for candidate in _views:
		if candidate.target == rb.get_render_target():
			v = candidate
			break
	if v == null:
		return
	if v.buffers == null or v.buffers.get_ref() != rb:
		v.buffers = weakref(rb)
	# The projection the scene was drawn with: the jitter sits in its third column.
	var projection := scene.get_cam_projection()
	var camera := scene.get_cam_transform()
	var size := rb.get_internal_size()
	var jitter := Vector2(-projection.z.x, -projection.z.y)
	projection.z.x = 0.0
	projection.z.y = 0.0
	# An orthogonal or off-centre camera is nothing for this upscaler.
	var usual := projection.w.w == 0.0 and absf(jitter.x) * size.x < 2.0 and absf(jitter.y) * size.y < 2.0 and rb.get_view_count() == 1
	if usual:
		v.seen = _frame
	if v.running and rb.get_scaling_3d_mode() == RenderingServer.VIEWPORT_SCALING_3D_MODE_METALFX_TEMPORAL:
		_upscale_view(v, rb, rb.get_texture(&"render_buffers", &"color_upscaled"), projection, camera, jitter * Vector2(size) * 0.5)
	v.prev_projection = projection
	v.prev_camera = camera


func _upscale_view(v: _View, rb: RenderSceneBuffersRD, out: RID, projection: Projection, camera: Transform3D, jitter: Vector2) -> void:
	var size := rb.get_internal_size()
	var target := rb.get_target_size()
	var color := rb.get_color_layer(0)
	var depth := _own_texture(rb, &"depth", RenderingDevice.DATA_FORMAT_R32_SFLOAT)
	var motion := _own_texture(rb, &"motion", RenderingDevice.DATA_FORMAT_R16G16_SFLOAT)

	# 1. Depth without a stencil half, motion for the sky (the engine leaves
	#    it at zero).
	var move := v.prev_camera.affine_inverse() * camera
	var cut := move.origin.length() > cut_distance or move.basis.get_rotation_quaternion().get_angle() > cut_angle
	var pc := PackedFloat32Array()
	var reproject := v.prev_projection * Projection(move) * projection.inverse()
	for i in 4:
		pc.append_array([reproject[i].x, reproject[i].y, reproject[i].z, reproject[i].w])
	pc.append_array([size.x, size.y, 0.0, 0.0])
	var set := UniformSetCacheRD.get_cache(_prepare, 0, [
			_sampled(0, rb.get_depth_layer(0)), _sampled(1, rb.get_velocity_layer(0)),
			_storage(2, depth), _storage(3, motion)])
	_run(_prepare_pipeline, set, pc.to_byte_array(), size)

	# 2. The upscale. Without the native part the same dispatch is a plain
	#    bicubic one, so there is a picture whatever happens.
	set = UniformSetCacheRD.get_cache(_upscale, 0, [
			_sampled(0, color), _sampled(1, depth), _sampled(2, motion), _storage(3, out)])
	var now := Time.get_ticks_usec()
	var job := 0
	if v.handle > 0 and v.handle_size == target:
		var b := PackedByteArray()
		b.resize(JOB_SIZE)
		# The fourth is the "reactive" mask, which stays empty: the engine leaves
		# the coverage of transparent surfaces in alpha only for its own FSR 2.
		# With this scaling mode alpha is 1 on every solid surface, and such a
		# mask tells FSR 3.1 to forget its history everywhere (all edges shake).
		var images := [color, depth, motion, RID(), out]
		for i in 5:
			if (images[i] as RID).is_valid():
				b.encode_u64(i * 8, _rd.get_driver_resource(RenderingDevice.DRIVER_RESOURCE_TEXTURE, images[i], 0))
				b.encode_u32(40 + i * 4, _rd.get_driver_resource(RenderingDevice.DRIVER_RESOURCE_TEXTURE_DATA_FORMAT, images[i], 0))
		b.encode_u32(60, size.x)
		b.encode_u32(64, size.y)
		b.encode_u32(68, target.x)
		b.encode_u32(72, target.y)
		b.encode_float(76, jitter.x)
		b.encode_float(80, jitter.y)
		b.encode_float(84, size.x)
		b.encode_float(88, size.y)
		b.encode_float(92, clampf((now - v.last_us) / 1000.0, 1.0, 200.0))
		b.encode_float(96, sharpness)
		b.encode_float(100, _near(projection))
		b.encode_float(104, _far(projection))
		b.encode_float(108, 2.0 * atan(1.0 / absf(projection.y.y)))
		b.encode_float(112, 1.0)
		b.encode_u32(116, 1 if v.reset or cut else 0)
		job = int(ClassDB.class_call_static(NATIVE, &"queue_upscale", v.handle, b))
	v.last_us = now
	if job == 0 or _frame - v.since < COVER_FRAMES:
		_run(_upscale_pipeline, set, _upscale_params(0, target), target)
	if job != 0:
		_run(_upscale_pipeline, set, _upscale_params(job, target), target)
		v.reset = false


func _upscale_params(job: int, target: Vector2i) -> PackedByteArray:
	var b := PackedByteArray()
	b.resize(32)
	if job != 0:
		for i in 4:
			b.encode_u32(i * 4, MARKER[i])
		b.encode_u32(16, job)
	b.encode_float(20, target.x)
	b.encode_float(24, target.y)
	return b


## Near and far plane of an engine projection (reversed depth, 1 = near).
static func _near(p: Projection) -> float:
	return p.w.z / (p.z.z + 1.0)


static func _far(p: Projection) -> float:
	return p.w.z / p.z.z if absf(p.z.z) > 1e-9 else 1.0e6


func _own_texture(rb: RenderSceneBuffersRD, name: StringName, format: RenderingDevice.DataFormat) -> RID:
	if rb.has_texture(CONTEXT, name):
		return rb.get_texture(CONTEXT, name)
	return rb.create_texture(CONTEXT, name, format, RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice.TEXTURE_USAGE_STORAGE_BIT,
			RenderingDevice.TEXTURE_SAMPLES_1, rb.get_internal_size(), 1, 1, true, false)


func _sampled(binding: int, texture: RID) -> RDUniform:
	var u := RDUniform.new()
	u.uniform_type = RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE
	u.binding = binding
	u.add_id(_sampler)
	u.add_id(texture)
	return u


func _storage(binding: int, texture: RID) -> RDUniform:
	var u := RDUniform.new()
	u.uniform_type = RenderingDevice.UNIFORM_TYPE_IMAGE
	u.binding = binding
	u.add_id(texture)
	return u


func _run(pipeline: RID, set: RID, params: PackedByteArray, size: Vector2i) -> void:
	var list := _rd.compute_list_begin()
	_rd.compute_list_bind_compute_pipeline(list, pipeline)
	_rd.compute_list_bind_uniform_set(list, set, 0)
	_rd.compute_list_set_push_constant(list, params, params.size())
	_rd.compute_list_dispatch(list, ceili(size.x / 8.0), ceili(size.y / 8.0), 1)
	_rd.compute_list_end()


# --- set-up -----------------------------------------------------------------

func _setup() -> void:
	_rd = RenderingServer.get_rendering_device()
	if _rd == null:
		return
	var s := RDSamplerState.new()
	s.min_filter = RenderingDevice.SAMPLER_FILTER_LINEAR
	s.mag_filter = RenderingDevice.SAMPLER_FILTER_LINEAR
	_sampler = _rd.sampler_create(s)
	_prepare = _compile(PREPARE_SOURCE)
	_upscale = _compile(UPSCALE_SOURCE)
	if _prepare.is_valid() and _upscale.is_valid():
		_prepare_pipeline = _rd.compute_pipeline_create(_prepare)
		_upscale_pipeline = _rd.compute_pipeline_create(_upscale)


static func _hand_back(buffers: WeakRef, mip_bias: float, anisotropy: int) -> void:
	var rb: RenderSceneBuffersRD = buffers.get_ref()
	if rb != null and rb.get_scaling_3d_mode() == RenderingServer.VIEWPORT_SCALING_3D_MODE_METALFX_TEMPORAL:
		_configure(rb, RenderingServer.VIEWPORT_SCALING_3D_MODE_FSR2, mip_bias, anisotropy)


static func _drain() -> void:
	RenderingServer.call_on_render_thread(ClassDB.class_call_static.bind(NATIVE, &"tick"))
	_draining -= 1
	if _draining == 0:
		RenderingServer.frame_pre_draw.disconnect(FsrUpscaler._drain)


func _compile(source: String) -> RID:
	var src := RDShaderSource.new()
	src.language = RenderingDevice.SHADER_LANGUAGE_GLSL
	src.source_compute = source
	var spirv := _rd.shader_compile_spirv_from_source(src)
	if spirv.compile_error_compute != "":
		push_error("FSR upscaler: " + spirv.compile_error_compute)
		return RID()
	return _rd.shader_create_from_spirv(spirv)


func _notification(what: int) -> void:
	if what != NOTIFICATION_PREDELETE:
		return
	for v in _views:
		if v.running:
			# The viewport stays (the next level uses it): the engine upscales again.
			RenderingServer.call_on_render_thread(FsrUpscaler._hand_back.bind(v.buffers, v.mip_bias, v.anisotropy))
		_release(v)
	# Released contexts go a few frames later, also when this was the last user.
	if not _views.is_empty() and _rd != null:
		if _draining == 0:
			RenderingServer.frame_pre_draw.connect(FsrUpscaler._drain)
		_draining = 12
	if _rd != null:
		for r: RID in [_prepare, _upscale, _sampler]:
			if r.is_valid():
				_rd.free_rid(r)   # pipelines go with their shaders


const PREPARE_SOURCE := """
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 0) uniform sampler2D depth_buffer;
layout(set = 0, binding = 1) uniform sampler2D velocity_buffer;
layout(r32f, set = 0, binding = 2) uniform restrict writeonly image2D out_depth;
layout(rg16f, set = 0, binding = 3) uniform restrict writeonly image2D out_motion;
layout(push_constant, std430) uniform Params {
	mat4 reproject;   // this frame's clip space -> last frame's, both without jitter
	vec2 size;
	vec2 pad;
} params;

void main() {
	ivec2 px = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(vec2(px), params.size))) {
		return;
	}
	float depth = texelFetch(depth_buffer, px, 0).r;
	vec2 motion = texelFetch(velocity_buffer, px, 0).rg;
	// Nothing solid was drawn here (sky), or an "invalid" value: the camera's
	// own motion at that depth.
	if (depth <= 0.0 || all(lessThanEqual(motion, vec2(-1.0)))) {
		vec2 uv = (vec2(px) + 0.5) / params.size;
		vec4 before = params.reproject * vec4(uv * 2.0 - 1.0, depth, 1.0);
		motion = before.xy / before.w * 0.5 + 0.5 - uv;
	}
	imageStore(out_depth, px, vec4(depth));
	imageStore(out_motion, px, vec4(motion, 0.0, 0.0));
}
"""

const UPSCALE_SOURCE := """
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 0) uniform sampler2D color_buffer;
layout(set = 0, binding = 1) uniform sampler2D depth_buffer;
layout(set = 0, binding = 2) uniform sampler2D motion_buffer;
layout(rgba16f, set = 0, binding = 3) uniform restrict writeonly image2D out_color;
layout(push_constant, std430) uniform Params {
	uint marker0;   // four numbers the native layer looks for, then its job
	uint marker1;
	uint marker2;
	uint marker3;
	uint job;
	float width;
	float height;
	float pad;
} params;

// Catmull-Rom in five bilinear reads (the corners hardly count).
vec3 bicubic(vec2 uv) {
	vec2 size = vec2(textureSize(color_buffer, 0));
	vec2 p = uv * size;
	vec2 c = floor(p - 0.5) + 0.5;
	vec2 f = p - c;
	vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
	vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
	vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
	vec2 w3 = f * f * (-0.5 + 0.5 * f);
	vec2 w12 = w1 + w2;
	vec2 p0 = (c - 1.0) / size;
	vec2 p3 = (c + 2.0) / size;
	vec2 p12 = (c + w2 / w12) / size;
	vec3 sum = textureLod(color_buffer, vec2(p12.x, p0.y), 0.0).rgb * w12.x * w0.y;
	sum += textureLod(color_buffer, vec2(p0.x, p12.y), 0.0).rgb * w0.x * w12.y;
	sum += textureLod(color_buffer, vec2(p12.x, p12.y), 0.0).rgb * w12.x * w12.y;
	sum += textureLod(color_buffer, vec2(p3.x, p12.y), 0.0).rgb * w3.x * w12.y;
	sum += textureLod(color_buffer, vec2(p12.x, p3.y), 0.0).rgb * w12.x * w3.y;
	float w = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
	return max(sum / w, vec3(0.0));
}

void main() {
	ivec2 px = ivec2(gl_GlobalInvocationID.xy);
	if (px.x >= int(params.width) || px.y >= int(params.height)) {
		return;
	}
	vec2 uv = (vec2(px) + 0.5) / vec2(params.width, params.height);
	vec3 color = bicubic(uv);
	if (params.pad > 0.0) {
		// Never taken: keeps every binding of the native upscale in the shader.
		color += textureLod(depth_buffer, uv, 0.0).r + textureLod(motion_buffer, uv, 0.0).rgr;
	}
	imageStore(out_color, px, vec4(color, 1.0));
}
"""
