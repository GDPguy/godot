/**************************************************************************/
/*  frame_generation.cpp                                                  */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "frame_generation.h"

#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "servers/display/display_server.h"
#include "servers/rendering/renderer_rd/effects/copy_effects.h"
#include "servers/rendering/renderer_rd/frame_generation_wsi.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server.h"

FrameGeneration *FrameGeneration::singleton = nullptr;
thread_local FrameGenerationPresent *FrameGenerationPresent::current = nullptr;
thread_local int FrameGenerationPresent::timestamp_result_slot = -1;

void FrameGenerationBackend::_bind_methods() {
	BIND_ENUM_CONSTANT(OK);
	BIND_ENUM_CONSTANT(SKIPPED);
	BIND_ENUM_CONSTANT(ERROR);
	GDVIRTUAL_BIND(_generate_frame, "inputs", "output_texture", "alpha");
	GDVIRTUAL_BIND(_reset_history, "reason");
}

void FrameGeneration::_bind_methods() {
	BIND_CONSTANT(API_VERSION);
	BIND_ENUM_CONSTANT(MODE_DUPLICATE);
	BIND_ENUM_CONSTANT(MODE_BACKEND);
	ClassDB::bind_method(D_METHOD("set_enabled", "enabled"), &FrameGeneration::set_enabled);
	ClassDB::bind_method(D_METHOD("set_target_viewport", "viewport"), &FrameGeneration::set_target_viewport);
	ClassDB::bind_method(D_METHOD("set_mode", "mode"), &FrameGeneration::set_mode);
	ClassDB::bind_method(D_METHOD("set_backend", "backend", "api_version"), &FrameGeneration::set_backend);
	ClassDB::bind_method(D_METHOD("reset_history"), &FrameGeneration::reset_history);
	ClassDB::bind_method(D_METHOD("get_stats"), &FrameGeneration::get_stats);
}

FrameGeneration::FrameGeneration() {
	singleton = this;
	published.fallback_reason = SNAME("disabled");
}

FrameGeneration::~FrameGeneration() {
	singleton = nullptr;
}

void FrameGeneration::set_enabled(bool p_enabled) {
	MutexLock lock(mutex);
	if (!stopped && requested.enabled != p_enabled) {
		requested.enabled = p_enabled;
		configuration_dirty.store(true, std::memory_order_relaxed);
	}
}

void FrameGeneration::set_target_viewport(RID p_viewport) {
	MutexLock lock(mutex);
	if (!stopped && requested.viewport != p_viewport) {
		requested.viewport = p_viewport;
		configuration_dirty.store(true, std::memory_order_relaxed);
	}
}

void FrameGeneration::set_mode(Mode p_mode) {
	ERR_FAIL_COND(p_mode != MODE_DUPLICATE && p_mode != MODE_BACKEND);
	MutexLock lock(mutex);
	if (!stopped && requested.mode != p_mode) {
		requested.mode = p_mode;
		configuration_dirty.store(true, std::memory_order_relaxed);
	}
}

Error FrameGeneration::set_backend(const Ref<FrameGenerationBackend> &p_backend, int p_api_version) {
	ERR_FAIL_COND_V(p_api_version != API_VERSION, ERR_INVALID_PARAMETER);
	Ref<FrameGenerationBackend> previous;
	MutexLock lock(mutex);
	ERR_FAIL_COND_V(stopped, ERR_UNAVAILABLE);
	if (requested.backend != p_backend) {
		previous = requested.backend;
		requested.backend = p_backend;
		configuration_dirty.store(true, std::memory_order_relaxed);
	}
	return OK;
}

void FrameGeneration::reset_history() {
	MutexLock lock(mutex);
	if (!stopped) {
		configuration_dirty.store(true, std::memory_order_relaxed);
	}
}

Dictionary FrameGeneration::get_stats() const {
	MutexLock lock(mutex);
	Dictionary result;
	result["supported"] = published.supported;
	result["fallback_reason"] = published.fallback_reason;
	result["real_frames"] = published.real_frames;
	result["real_accepted"] = published.real_accepted;
	result["generated_submitted"] = published.generated_submitted;
	result["generated_accepted"] = published.generated_accepted;
	result["generated_dropped"] = published.generated_dropped;
	result["queue_depth"] = queue_depth.get();
	result["present_mode"] = published.present_mode;
	return result;
}

void FrameGeneration::_publish() {
	MutexLock lock(mutex);
	published = stats;
}

void FrameGeneration::_discard_history() {
	if (have_history) {
		generation_epoch++;
	}
	have_history = false;
	last_real_id = 0;
	candidate = false;
	queue_depth.set(0);
}

void FrameGeneration::_free_targets() {
	RendererRD::TextureStorage *textures = RendererRD::TextureStorage::get_singleton();
	if (output_target.is_valid()) {
		textures->render_target_free(output_target);
		output_target = RID();
	}
	if (duplicate_history.is_valid()) {
		textures->render_target_free(duplicate_history);
		duplicate_history = RID();
	}
}

void FrameGeneration::_shutdown_on_render_thread() {
	Ref<FrameGenerationBackend> pending;
	{
		MutexLock lock(mutex);
		pending = requested.backend;
		requested = Configuration();
		configuration_dirty.store(false, std::memory_order_relaxed);
	}
	if (active.enabled && active.mode == MODE_BACKEND && active.backend.is_valid()) {
		GDVIRTUAL_CALL_PTR(active.backend.ptr(), _reset_history, SNAME("shutdown"));
	}
	active = Configuration();
	_discard_history();
	_free_targets();
}

void FrameGeneration::shutdown() {
	{
		MutexLock lock(mutex);
		if (stopped) {
			return;
		}
		stopped = true;
	}
	RenderingServer *server = RenderingServer::get_singleton();
	if (server->is_on_render_thread()) {
		_shutdown_on_render_thread();
	} else {
		server->call_on_render_thread(callable_mp(this, &FrameGeneration::_shutdown_on_render_thread));
		server->sync();
	}
}

void FrameGeneration::begin_frame(uint64_t p_real_frame_id, bool p_present) {
	// The mutex protects the configuration. The relaxed flag avoids taking it on unchanged frames.
	if (configuration_dirty.load(std::memory_order_relaxed)) {
		Configuration next;
		{
			MutexLock lock(mutex);
			next = requested;
			configuration_dirty.store(false, std::memory_order_relaxed);
		}
		if (active.enabled && active.mode == MODE_BACKEND && active.backend.is_valid() &&
				(!next.enabled || next.mode != MODE_BACKEND || active.backend != next.backend)) {
			GDVIRTUAL_CALL_PTR(active.backend.ptr(), _reset_history, SNAME("backend_detached"));
		}
		active = next;
		_discard_history();
		_free_targets();
		last_time_usec = 0;
		last_interval_usec = 0;
		if (!active.enabled) {
			stats.fallback_reason = SNAME("disabled");
			_publish();
		}
	}
	if (!active.enabled) {
		return;
	}

	rendered = false;
	history_ready = false;
	real_blit = false;
	can_capture = false;
	selected_target = RID();
	selected_camera = RID();
	real_frame_id = p_real_frame_id;
	time_usec = OS::get_singleton()->get_ticks_usec();
	const uint64_t interval = last_time_usec ? time_usec - last_time_usec : 0;
	// Allow half a recent real-frame interval for recording. FIFO supplies display pacing.
	deadline_usec = time_usec + MIN(interval, last_interval_usec ? last_interval_usec : interval) / 2;
	last_time_usec = time_usec;
	last_interval_usec = interval;

	stats.supported = false;
	stats.present_mode = -1;
	RD *rd = RD::get_singleton();
	if (!rd || OS::get_singleton()->get_current_rendering_driver_name() != "vulkan" ||
			OS::get_singleton()->get_current_rendering_method() != "forward_plus") {
		stats.fallback_reason = SNAME("requires_vulkan_forward_plus");
	} else if (!DisplayServer::get_singleton()->window_can_draw()) {
		stats.fallback_reason = SNAME("window_unavailable");
	} else {
		stats.present_mode = rd->get_context_driver()->window_get_vsync_mode(DisplayServerEnums::MAIN_WINDOW_ID);
		if (stats.present_mode != DisplayServerEnums::VSYNC_ENABLED) {
			stats.fallback_reason = SNAME("requires_fifo");
		} else if (separate_present_queue) {
			stats.fallback_reason = SNAME("separate_present_queue");
		} else {
			stats.supported = true;
			stats.fallback_reason = p_present ? SNAME("target_viewport_unavailable") : SNAME("presentation_disabled");
			can_capture = p_present;
		}
	}
	if (!active.viewport.is_valid() && can_capture) {
		stats.fallback_reason = SNAME("target_viewport_unset");
		can_capture = false;
	}
	if (!can_capture) {
		_discard_history();
		_publish();
	}
}

void FrameGeneration::select_viewport(RID p_target, RID p_camera, DisplayServerEnums::WindowID p_window, bool p_mono, bool p_canvas_background, bool p_transparent, RSE::ViewportMSAA p_canvas_msaa) {
	if (!can_capture) {
		return;
	}
	if (p_window != DisplayServerEnums::MAIN_WINDOW_ID || !p_mono || p_camera.is_null()) {
		stats.fallback_reason = SNAME("requires_main_window_mono_3d_viewport");
		return;
	}
	if (p_canvas_background) {
		stats.fallback_reason = SNAME("canvas_background");
		return;
	}
	if (active.mode == MODE_BACKEND && (active.backend.is_null() || p_canvas_msaa != RSE::VIEWPORT_MSAA_DISABLED)) {
		stats.fallback_reason = active.backend.is_null() ? SNAME("backend_unset") : SNAME("canvas_msaa");
		return;
	}

	selected_target = p_target;
	selected_camera = p_camera;
	selected_transparent = p_transparent;
	stats.fallback_reason = SNAME("scene_unavailable");
}

void FrameGeneration::reject_canvas_background(RID p_target) {
	if (selected_target == p_target && p_target.is_valid()) {
		selected_target = RID();
		stats.fallback_reason = SNAME("canvas_background");
	}
}

void FrameGeneration::_ensure_target(RID &r_target) {
	if (r_target.is_valid()) {
		return;
	}
	RendererRD::TextureStorage *textures = RendererRD::TextureStorage::get_singleton();
	r_target = textures->render_target_create();
	textures->render_target_set_use_hdr(r_target, use_hdr);
	textures->render_target_set_use_debanding(r_target, use_debanding);
	textures->render_target_set_transparent(r_target, transparent);
	textures->render_target_set_size(r_target, output_size.x, output_size.y, 1);
	if (textures->render_target_get_rd_texture(r_target).is_null()) {
		textures->render_target_free(r_target);
		r_target = RID();
	}
}

void FrameGeneration::capture(RID p_target, RID p_depth, RID p_motion, const Size2i &p_render_size, const Transform3D &p_transform, const Projection &p_projection, const Vector2 &p_jitter) {
	if (!can_capture || p_target.is_null() || p_target != selected_target) {
		return;
	}
	RendererRD::TextureStorage *textures = RendererRD::TextureStorage::get_singleton();
	const RID color = textures->render_target_get_rd_texture(p_target);
	if (color.is_null()) {
		return;
	}
	const Size2i size = textures->render_target_get_size(p_target);
	const bool hdr = textures->render_target_is_using_hdr(p_target);
	const bool debanding = textures->render_target_is_using_debanding(p_target);
	if (output_size != size || use_hdr != hdr || use_debanding != debanding || transparent != selected_transparent) {
		_free_targets();
		_discard_history();
		output_size = size;
		use_hdr = hdr;
		use_debanding = debanding;
		transparent = selected_transparent;
	}
	if (last_real_id + 1 != real_frame_id || render_size != p_render_size || previous_camera != selected_camera) {
		_discard_history();
	}
	render_size = p_render_size;
	previous_camera = selected_camera;
	rendered = true;
	stats.real_frames++;
	stats.fallback_reason = have_history ? StringName() : SNAME("history_unavailable");

	_ensure_target(output_target);
	if (output_target.is_null()) {
		stats.fallback_reason = SNAME("output_unavailable");
		return;
	}
	if (active.mode == MODE_DUPLICATE) {
		return;
	}
	if (p_depth.is_null() || p_motion.is_null()) {
		_discard_history();
		stats.fallback_reason = SNAME("inputs_unavailable");
		return;
	}

	const Projection inv_projection = p_projection.inverse();
	Projection cur_clip_to_prev_clip;
	if (have_history) {
		// Subtract the camera origins before applying the inverse basis.
		const Basis inverse_basis = previous_transform.basis.inverse();
		const Transform3D relative(inverse_basis * p_transform.basis, inverse_basis.xform(p_transform.origin - previous_transform.origin));
		cur_clip_to_prev_clip = previous_projection * Projection(relative) * inv_projection;
	} else {
		GDVIRTUAL_CALL_PTR(active.backend.ptr(), _reset_history, SNAME("discontinuity"));
	}
	previous_projection = p_projection;
	previous_transform = p_transform;

	Dictionary inputs;
	inputs["api_version"] = API_VERSION;
	inputs["viewport"] = active.viewport;
	inputs["window"] = DisplayServerEnums::MAIN_WINDOW_ID;
	inputs["real_frame_id"] = real_frame_id;
	inputs["time_usec"] = time_usec;
	inputs["generation_epoch"] = generation_epoch;
	inputs["discontinuity"] = !have_history;
	inputs["color"] = color;
	inputs["color_encoding"] = use_hdr ? SNAME("linear") : SNAME("srgb");
	inputs["depth"] = p_depth;
	inputs["motion"] = p_motion;
	inputs["inv_projection"] = inv_projection;
	inputs["cur_clip_to_prev_clip"] = cur_clip_to_prev_clip;
	inputs["jitter"] = p_jitter;
	inputs["render_size"] = render_size;
	inputs["output_size"] = output_size;

	Dictionary result;
	const RID output = textures->render_target_get_rd_texture(output_target);
	if (!GDVIRTUAL_CALL_PTR(active.backend.ptr(), _generate_frame, inputs, output, 0.5, result)) {
		stats.fallback_reason = SNAME("backend_callback_unavailable");
		return;
	}
	const Variant status = result.get("status", FrameGenerationBackend::ERROR);
	if (status.get_type() == Variant::INT && int(status) == FrameGenerationBackend::OK) {
		history_ready = true;
		candidate = have_history;
		queue_depth.set(candidate ? 1 : 0);
	} else {
		if (have_history) {
			stats.generated_dropped++;
		}
		const bool skipped = status.get_type() == Variant::INT && int(status) == FrameGenerationBackend::SKIPPED;
		const Variant reason = result.get("reason", Variant());
		stats.fallback_reason = reason.get_type() == Variant::STRING_NAME || reason.get_type() == Variant::STRING
				? StringName(reason)
				: (skipped ? SNAME("backend_skipped") : SNAME("backend_error"));
		history_ready = skipped;
	}
}

RID FrameGeneration::get_canvas_target(RID p_target) const {
	return candidate && active.mode == MODE_BACKEND && selected_target == p_target ? output_target : RID();
}

void FrameGeneration::reject_canvas_sdf(RID p_target) {
	if (get_canvas_target(p_target).is_valid()) {
		candidate = false;
		queue_depth.set(0);
		stats.generated_dropped++;
		stats.fallback_reason = SNAME("canvas_sdf");
	}
}

void FrameGeneration::finish_viewport(RID p_target) {
	if (!rendered || selected_target != p_target || output_target.is_null() || active.mode != MODE_DUPLICATE) {
		return;
	}
	RendererRD::TextureStorage *textures = RendererRD::TextureStorage::get_singleton();
	const RID source = textures->render_target_get_rd_texture(p_target);
	const RID framebuffer = textures->render_target_get_rd_framebuffer(output_target);
	history_ready = true;
	RendererRD::CopyEffects::get_singleton()->copy_to_fb_rect(source, framebuffer, Rect2i(Point2i(), output_size), false, false, false, false, RID(), false, false, false, false, Rect2(), 1.0, false);
	candidate = have_history && duplicate_history.is_valid();
	queue_depth.set(candidate ? 1 : 0);
}

RID FrameGeneration::take_candidate(DisplayServerEnums::WindowID p_window, RID p_target, int p_blit_count) {
	if (!candidate || p_window != DisplayServerEnums::MAIN_WINDOW_ID) {
		return RID();
	}
	candidate = false;
	queue_depth.set(0);
	if (p_blit_count != 1 || selected_target != p_target) {
		stats.generated_dropped++;
		stats.fallback_reason = SNAME("multiple_window_blits");
		return RID();
	}
	if (OS::get_singleton()->get_ticks_usec() >= deadline_usec) {
		stats.generated_dropped++;
		stats.fallback_reason = SNAME("presentation_deadline");
		return RID();
	}
	return active.mode == MODE_DUPLICATE ? duplicate_history : output_target;
}

void FrameGeneration::generated_presented(const FrameGenerationPresent &p_present) {
	if (p_present.result != FrameGenerationPresent::UNAVAILABLE) {
		stats.generated_submitted++;
	}
	if (p_present.result == FrameGenerationPresent::ACCEPTED) {
		stats.generated_accepted++;
	} else {
		stats.generated_dropped++;
		stats.fallback_reason = SNAME("swapchain_image_unavailable");
	}
	if (p_present.recreate) {
		_discard_history();
		history_ready = active.mode == MODE_DUPLICATE;
		stats.fallback_reason = SNAME("swapchain_recreation");
	} else if (p_present.separate_queue) {
		separate_present_queue = true;
		_discard_history();
		stats.supported = false;
		stats.fallback_reason = SNAME("separate_present_queue");
	}
}

void FrameGeneration::mark_real_blit(bool p_drawn, bool p_recreated) {
	real_blit = p_drawn;
	if (p_recreated) {
		_discard_history();
		history_ready = active.mode == MODE_DUPLICATE && history_ready;
		stats.fallback_reason = SNAME("swapchain_recreation");
	}
}

void FrameGeneration::finish_frame(bool p_real_accepted) {
	if (!active.enabled) {
		return;
	}
	if (p_real_accepted) {
		stats.real_accepted++;
	}
	if (p_real_accepted && history_ready) {
		have_history = true;
		last_real_id = real_frame_id;
		if (active.mode == MODE_DUPLICATE) {
			SWAP(output_target, duplicate_history);
		}
	} else {
		if (candidate) {
			stats.generated_dropped++;
		}
		_discard_history();
	}
	_publish();
}
