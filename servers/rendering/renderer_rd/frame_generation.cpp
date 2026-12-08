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
#include "core/templates/sort_array.h"
#include "core/variant/array.h"
#include "servers/display/display_server.h"
#include "servers/rendering/renderer_rd/effects/copy_effects.h"
#include "servers/rendering/renderer_rd/frame_generation_wsi.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server.h"

FrameGeneration *FrameGeneration::singleton = nullptr;
thread_local FrameGenerationPresent *FrameGenerationPresent::current = nullptr;
thread_local void *FrameGenerationPresent::presenter = nullptr;
thread_local void (*FrameGenerationPresent::stop_presenter)(void *) = nullptr;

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
	BIND_ENUM_CONSTANT(PLACEMENT_BEFORE_REAL);
	BIND_ENUM_CONSTANT(PLACEMENT_AFTER_REAL);
	ClassDB::bind_method(D_METHOD("set_enabled", "enabled"), &FrameGeneration::set_enabled);
	ClassDB::bind_method(D_METHOD("set_target_viewport", "viewport"), &FrameGeneration::set_target_viewport);
	ClassDB::bind_method(D_METHOD("set_mode", "mode"), &FrameGeneration::set_mode);
	ClassDB::bind_method(D_METHOD("set_placement", "placement"), &FrameGeneration::set_placement);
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

void FrameGeneration::set_placement(Placement p_placement) {
	ERR_FAIL_COND(p_placement != PLACEMENT_BEFORE_REAL && p_placement != PLACEMENT_AFTER_REAL);
	MutexLock lock(mutex);
	if (!stopped && requested.placement != p_placement) {
		requested.placement = p_placement;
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

void FrameGeneration::PresentIntervals::add(uint64_t p_usec, uint64_t p_frame_id, bool p_generated, uint64_t p_present_id) {
	if (p_usec <= previous_usec) {
		return;
	}
	if (p_present_id) {
		observations[next_observation] = { p_usec, p_frame_id, p_present_id, p_generated };
		next_observation = (next_observation + 1) % OBSERVATION_CAPACITY;
		observation_count = MIN(observation_count + 1, OBSERVATION_CAPACITY);
	}
	if (previous_usec) {
		Transition transition = ANY;
		if (previous_frame_id && p_frame_id && previous_generated != p_generated) {
			// An intermediate shares the ID of the real frame it precedes or, when placed after the
			// real frame, of the one it follows. Either way adjacent slots differ by at most one.
			const bool adjacent = p_frame_id == previous_frame_id || p_frame_id == previous_frame_id + 1;
			if (adjacent) {
				transition = p_generated ? REAL_TO_GENERATED : GENERATED_TO_REAL;
			}
		}
		values[next] = p_usec - previous_usec;
		transitions[next] = transition;
		next = (next + 1) % CAPACITY;
		count = MIN(count + 1, CAPACITY);
	}
	previous_usec = p_usec;
	previous_frame_id = p_frame_id;
	previous_generated = p_generated;
}

Dictionary FrameGeneration::PresentIntervals::percentiles(Transition p_transition, uint64_t p_refresh_usec) const {
	uint64_t sorted[CAPACITY];
	uint32_t samples = 0;
	for (uint32_t i = 0; i < count; i++) {
		if (p_transition == ANY || transitions[i] == p_transition) {
			sorted[samples++] = values[i];
		}
	}
	Dictionary result;
	result["samples"] = samples;
	if (samples > 0) {
		SortArray<uint64_t>().sort(sorted, samples);
		result["median_usec"] = sorted[(samples - 1) / 2] * 0.5 + sorted[samples / 2] * 0.5;
		result["p95_usec"] = sorted[(samples * 95 + 99) / 100 - 1];
		result["p99_usec"] = sorted[(samples * 99 + 99) / 100 - 1];
	}
	if (p_refresh_usec) {
		uint32_t bins[4] = {};
		for (uint32_t i = 0; i < samples; i++) {
			const uint64_t refreshes = (sorted[i] + p_refresh_usec / 2) / p_refresh_usec;
			const uint64_t nearest = refreshes * p_refresh_usec;
			const uint64_t error = MAX(nearest, sorted[i]) - MIN(nearest, sorted[i]);
			// Keep sub-refresh intervals and poor fits visible in the histogram.
			if (refreshes == 0 || error > p_refresh_usec / 4) {
				bins[0]++;
			} else {
				bins[MIN(refreshes, uint64_t(3))]++;
			}
		}
		Dictionary histogram;
		histogram["off_grid"] = bins[0];
		histogram["one"] = bins[1];
		histogram["two"] = bins[2];
		histogram["three_or_more"] = bins[3];
		result["vblank_histogram"] = histogram;
	}
	return result;
}

Array FrameGeneration::PresentIntervals::recent_observations() const {
	Array result;
	const uint32_t first = (next_observation + OBSERVATION_CAPACITY - observation_count) % OBSERVATION_CAPACITY;
	for (uint32_t i = 0; i < observation_count; i++) {
		const Observation &observation = observations[(first + i) % OBSERVATION_CAPACITY];
		Dictionary entry;
		entry["timestamp_usec"] = observation.timestamp_usec;
		entry["real_frame_id"] = observation.frame_id;
		entry["present_id"] = observation.present_id;
		entry["generated"] = observation.generated;
		result.push_back(entry);
	}
	return result;
}

Dictionary FrameGeneration::get_stats() const {
	MutexLock lock(mutex);
	Dictionary result;
	result["supported"] = published.supported;
	result["fallback_reason"] = published.fallback_reason;
	result["real_frames"] = published.real_frames;
	result["real_accepted"] = real_accepted;
	result["generated_submitted"] = generated_submitted;
	result["generated_accepted"] = generated_accepted;
	result["generated_dropped"] = generated_dropped;
	result["queue_depth"] = present_queue_depth;
	result["candidate_depth"] = queue_depth.get();
	result["present_mode"] = published.present_mode;
	result["requested_present_mode"] = published.requested_present_mode;

	Dictionary drops;
	for (const KeyValue<StringName, uint64_t> &drop : drop_counts) {
		drops[drop.key] = drop.value;
	}
	result["drops_by_reason"] = drops;
	static const char *blocking_names[] = { "acquire", "handoff", "real_present_call", "generated_present_call" };
	Dictionary blocking_stats;
	for (int i = 0; i < 4; i++) {
		const BlockingSamples &samples = blocking[i];
		if (!samples.count) {
			continue;
		}
		LocalVector<uint32_t> values;
		values.resize(samples.count);
		uint64_t total = 0;
		for (uint32_t j = 0; j < samples.count; j++) {
			values[j] = samples.values[j];
			total += samples.values[j];
		}
		values.sort();
		Dictionary kind;
		kind["samples"] = samples.count;
		kind["mean_usec"] = total / samples.count;
		kind["p95_usec"] = values[MIN(samples.count - 1, samples.count * 95 / 100)];
		kind["max_usec"] = values[samples.count - 1];
		blocking_stats[blocking_names[i]] = kind;
	}
	result["blocking"] = blocking_stats;
	for (int i = 0; i < 2; i++) {
		const PresentSlot &slot = last_present[i];
		Dictionary timing;
		timing["real_frame_id"] = slot.frame_id;
		timing["target_usec"] = slot.target_usec;
		timing["present_call_usec"] = slot.call_usec;
		if (slot.call_usec && slot.target_usec) {
			timing["target_error_usec"] = int64_t(slot.call_usec) - int64_t(slot.target_usec);
		}
		if (slot.drop_reason) {
			timing["drop_reason"] = slot.drop_reason;
		}
		result[i == 0 ? "real_slot" : "generated_slot"] = timing;
	}

	const PresentIntervals &intervals = display_intervals.count ? display_intervals : wait_intervals.count ? wait_intervals
																										   : cpu_intervals;
	const uint64_t display_period_usec = &intervals != &cpu_intervals ? published.refresh_usec : 0;
	Dictionary timing = intervals.percentiles();
	timing["source"] = display_intervals.count ? "present_timing" : wait_intervals.count ? "present_wait"
																						 : "cpu_present_call";
	timing["generated_to_real"] = intervals.percentiles(PresentIntervals::GENERATED_TO_REAL, display_period_usec);
	timing["real_to_generated"] = intervals.percentiles(PresentIntervals::REAL_TO_GENERATED, display_period_usec);
	timing["refresh_usec"] = display_period_usec;
	if (display_intervals.count && display_timing_stage) {
		timing["stage"] = display_timing_stage;
	}
	timing["observations"] = intervals.recent_observations();
	result["present_intervals"] = timing;

	Dictionary calls = cpu_intervals.percentiles();
	calls["source"] = "cpu_present_call";
	calls["generated_to_real"] = cpu_intervals.percentiles(PresentIntervals::GENERATED_TO_REAL);
	calls["real_to_generated"] = cpu_intervals.percentiles(PresentIntervals::REAL_TO_GENERATED);
	result["present_call_intervals"] = calls;
	if (wait_intervals.count) {
		Dictionary waits = wait_intervals.percentiles();
		waits["source"] = "present_wait";
		waits["generated_to_real"] = wait_intervals.percentiles(PresentIntervals::GENERATED_TO_REAL, published.refresh_usec);
		waits["real_to_generated"] = wait_intervals.percentiles(PresentIntervals::REAL_TO_GENERATED, published.refresh_usec);
		waits["observations"] = wait_intervals.recent_observations();
		result["present_wait_intervals"] = waits;
	}
	return result;
}

void FrameGeneration::record_present(bool p_generated, uint64_t p_frame_id, uint64_t p_target_usec, uint64_t p_call_usec, bool p_accepted, const char *p_drop_reason) {
	MutexLock lock(mutex);
	if (p_frame_id >= last_present[p_generated].frame_id) {
		last_present[p_generated] = { p_frame_id, p_target_usec, p_call_usec, p_accepted ? nullptr : p_drop_reason };
	}
	if (p_accepted) {
		cpu_intervals.add(p_call_usec, p_frame_id, p_generated);
		if (p_generated) {
			generated_accepted++;
		} else {
			real_accepted++;
		}
	} else if (p_generated) {
		generated_dropped++;
		drop_counts[StringName(p_drop_reason ? p_drop_reason : "present_failed")]++;
	} else if (p_call_usec) {
		present_failed.set();
	}
}

void FrameGeneration::record_blocking(Blocking p_kind, uint64_t p_usec) {
	MutexLock lock(mutex);
	BlockingSamples &samples = blocking[p_kind];
	samples.values[samples.next] = uint32_t(MIN(p_usec, uint64_t(UINT32_MAX)));
	samples.next = (samples.next + 1) % std_size(samples.values);
	samples.count = MIN(samples.count + 1, uint32_t(std_size(samples.values)));
}

void FrameGeneration::record_generated_submission() {
	MutexLock lock(mutex);
	generated_submitted++;
}

void FrameGeneration::record_present_wait(uint64_t p_usec, uint64_t p_frame_id, bool p_generated, uint64_t p_present_id) {
	MutexLock lock(mutex);
	if (p_usec) {
		wait_intervals.add(p_usec, p_frame_id, p_generated, p_present_id);
	} else {
		wait_intervals.previous_usec = 0;
	}
}

void FrameGeneration::record_present_timing(uint64_t p_usec, uint64_t p_frame_id, bool p_generated, uint64_t p_present_id, const char *p_stage) {
	MutexLock lock(mutex);
	display_timing_stage = p_stage;
	display_intervals.add(p_usec, p_frame_id, p_generated, p_present_id);
}

void FrameGeneration::set_present_queue_depth(uint32_t p_depth) {
	MutexLock lock(mutex);
	present_queue_depth = p_depth;
}

void FrameGeneration::reset_present_intervals() {
	MutexLock lock(mutex);
	cpu_intervals = {};
	wait_intervals = {};
	display_intervals = {};
}

void FrameGeneration::reset_present_feedback(bool p_display_timing) {
	MutexLock lock(mutex);
	(p_display_timing ? display_intervals : wait_intervals) = {};
}

void FrameGeneration::_publish() {
	MutexLock lock(mutex);
	stats.refresh_usec = refresh_usec;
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
	FrameGenerationPresent::stop();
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
		FrameGenerationPresent::stop();
		reset_present_intervals();
		active = next;
		can_capture = false;
		rendered = false;
		real_blit = false;
		_discard_history();
		_free_targets();
		last_time_usec = 0;
		last_interval_usec = 0;
		refresh_budget = 0.0;
		next_refresh_query_usec = 0;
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
	real_early = false;
	generated_after_real = false;
	early_real = RealPresent();
	can_capture = false;
	selected_target = RID();
	selected_camera = RID();
	real_frame_id = p_real_frame_id;
	time_usec = OS::get_singleton()->get_ticks_usec();
	const uint64_t interval = last_time_usec ? time_usec - last_time_usec : 0;
	interval_usec = last_interval_usec ? (interval / 2 + last_interval_usec / 2) : interval;
	if (present_failed.clear_if_set()) {
		_discard_history();
	}
	last_time_usec = time_usec;
	last_interval_usec = interval;

	stats.supported = false;
	RD *rd = RD::get_singleton();
	if (!rd || OS::get_singleton()->get_current_rendering_driver_name() != "vulkan" ||
			OS::get_singleton()->get_current_rendering_method() != "forward_plus") {
		stats.fallback_reason = SNAME("requires_vulkan_forward_plus");
	} else if (!DisplayServer::get_singleton()->window_can_draw()) {
		stats.fallback_reason = SNAME("window_unavailable");
	} else {
		const int requested_mode = rd->get_context_driver()->window_get_vsync_mode(DisplayServerEnums::MAIN_WINDOW_ID);
		if (stats.requested_present_mode != requested_mode) {
			FrameGenerationPresent::stop();
			reset_present_intervals();
			_discard_history();
			refresh_budget = 0.0;
			stats.requested_present_mode = requested_mode;
			stats.present_mode = -1;
			next_refresh_query_usec = 0;
		}
		const int effective_mode = stats.present_mode >= 0 ? stats.present_mode : requested_mode;
		if (effective_mode != DisplayServerEnums::VSYNC_DISABLED && time_usec >= next_refresh_query_usec) {
			// Some display servers query the window system to find the current mode.
			const float refresh_rate = DisplayServer::get_singleton()->screen_get_refresh_rate();
			const uint64_t new_refresh_usec = refresh_rate > 0.0f ? uint64_t(1000000.0 / refresh_rate) : 0;
			if (new_refresh_usec != refresh_usec) {
				refresh_budget = 0.0;
				refresh_usec = new_refresh_usec;
			}
			next_refresh_query_usec = time_usec + 1000000;
		}
		if (separate_present_queue) {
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
		if (FrameGenerationPresent::presenter) {
			FrameGenerationPresent::stop();
			reset_present_intervals();
		}
		last_time_usec = 0;
		last_interval_usec = 0;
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
	r_target = textures->render_target_create(active.mode == MODE_BACKEND ? RD::TEXTURE_USAGE_CAN_COPY_TO_BIT : 0);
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
	if (!GDVIRTUAL_CALL_PTR(active.backend.ptr(), _generate_frame, inputs, output, places_after_real() ? 1.5 : 0.5, result)) {
		stats.fallback_reason = SNAME("backend_callback_unavailable");
		return;
	}
	const Variant status = result.get("status", FrameGenerationBackend::ERROR);
	if (status.get_type() == Variant::INT && int(status) == FrameGenerationBackend::OK) {
		history_ready = true;
		candidate = have_history;
		queue_depth.set(candidate ? 1 : 0);
	} else {
		const bool skipped = status.get_type() == Variant::INT && int(status) == FrameGenerationBackend::SKIPPED;
		if (have_history) {
			record_present(true, real_frame_id, 0, 0, false, skipped ? "backend_skipped" : "backend_error");
		}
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
		record_present(true, real_frame_id, 0, 0, false, "canvas_sdf");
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
		record_present(true, real_frame_id, 0, 0, false, "multiple_window_blits");
		stats.fallback_reason = SNAME("multiple_window_blits");
		return RID();
	}
	const bool fifo = stats.present_mode == DisplayServerEnums::VSYNC_ENABLED || stats.present_mode == DisplayServerEnums::VSYNC_ADAPTIVE;
	const bool mailbox = stats.present_mode == DisplayServerEnums::VSYNC_MAILBOX;
	const char *reason = nullptr;
	if (interval_usec < 2000) {
		reason = "interval_too_short";
	} else if ((fifo || mailbox) && !refresh_usec) {
		reason = "refresh_rate_unavailable";
	} else if (mailbox && interval_usec < refresh_usec * 2) {
		// Leave a refresh for each slot before allowing the next request to replace it.
		reason = "mailbox_refresh_budget";
	} else if (fifo) {
		// Each real frame consumes a refresh. Save spare refreshes for intermediate frames.
		refresh_budget = CLAMP(refresh_budget + double(interval_usec) / refresh_usec - 1.0, 0.0, 2.0);
		if (refresh_budget < 0.96) {
			reason = "refresh_budget";
		}
	}
	if (reason) {
		record_present(true, real_frame_id, 0, 0, false, reason);
		stats.fallback_reason = StringName(reason);
		return RID();
	}
	return active.mode == MODE_DUPLICATE ? duplicate_history : output_target;
}

void FrameGeneration::configure_present(FrameGenerationPresent &r_present) {
	r_present.frame_id = real_frame_id;
	r_present.after_real = places_after_real();
	if (r_present.generated) {
		r_present.interval_usec = interval_usec;
		r_present.refresh_usec = refresh_usec;
	} else {
		r_present.target_usec = OS::get_singleton()->get_ticks_usec();
	}
}

void FrameGeneration::generated_presented(const FrameGenerationPresent &p_present) {
	if (p_present.result == FrameGenerationPresent::SUBMITTED) {
		record_generated_submission();
		refresh_budget = MAX(0.0, refresh_budget - 1.0);
	} else {
		record_present(true, real_frame_id, p_present.target_usec, 0, false, p_present.drop_reason);
		stats.fallback_reason = StringName(p_present.drop_reason);
		if (stats.fallback_reason == SNAME("unsupported_present_mode") || stats.fallback_reason == SNAME("external_frame_pacer") ||
				stats.fallback_reason == SNAME("presentation_thread_unavailable")) {
			stats.supported = false;
		}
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

void FrameGeneration::mark_real_blit(bool p_drawn, const FrameGenerationPresent &p_present) {
	real_blit = p_drawn;
	if (p_present.present_mode >= 0) {
		stats.present_mode = p_present.present_mode;
	}
	if (p_present.recreate) {
		reset_present_intervals();
		_discard_history();
		history_ready = active.mode == MODE_DUPLICATE && history_ready;
		stats.fallback_reason = SNAME("swapchain_recreation");
	}
}

void FrameGeneration::finish_frame(const FrameGenerationPresent *p_present) {
	if (p_present) {
		_finish_frame(true, p_present->result, p_present->target_usec, p_present->call_usec, p_present->recreate);
	} else {
		_finish_frame(false, FrameGenerationPresent::UNAVAILABLE, 0, 0, false);
	}
}

void FrameGeneration::real_presented_early(const FrameGenerationPresent &p_present) {
	real_early = true;
	early_real.result = p_present.result;
	early_real.target_usec = p_present.target_usec;
	early_real.call_usec = p_present.call_usec;
	early_real.recreate = p_present.recreate;
}

void FrameGeneration::drop_generated_after_real(const char *p_reason) {
	generated_after_real = false;
	record_present(true, real_frame_id, 0, 0, false, p_reason);
	stats.fallback_reason = StringName(p_reason);
}

void FrameGeneration::finish_frame_after_real() {
	real_early = false;
	generated_after_real = false;
	_finish_frame(true, early_real.result, early_real.target_usec, early_real.call_usec, early_real.recreate);
}

void FrameGeneration::_finish_frame(bool p_presented, FrameGenerationPresent::Result p_result, uint64_t p_target_usec, uint64_t p_call_usec, bool p_recreate) {
	if (!active.enabled) {
		return;
	}
	const bool accepted_or_queued = p_presented && p_result != FrameGenerationPresent::UNAVAILABLE;
	if (p_presented && p_call_usec) {
		record_present(false, real_frame_id, p_target_usec, p_call_usec, p_result == FrameGenerationPresent::ACCEPTED);
	}
	if (accepted_or_queued && history_ready && !p_recreate) {
		have_history = true;
		last_real_id = real_frame_id;
		if (active.mode == MODE_DUPLICATE) {
			SWAP(output_target, duplicate_history);
		}
	} else {
		if (candidate) {
			record_present(true, real_frame_id, 0, 0, false, "real_frame_unavailable");
		}
		_discard_history();
	}
	_publish();
}
