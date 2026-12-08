/**************************************************************************/
/*  frame_generation.h                                                    */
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

#pragma once

#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "core/object/gdvirtual.gen.h"
#include "core/object/ref_counted.h"
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"
#include "core/templates/safe_refcount.h"
#include "core/variant/dictionary.h"
#include "servers/display/display_server_enums.h"
#include "servers/rendering/renderer_rd/frame_generation_wsi.h"
#include "servers/rendering/rendering_server_enums.h"

#include <atomic>

class Array;

class FrameGenerationBackend : public RefCounted {
	GDCLASS(FrameGenerationBackend, RefCounted);

	friend class FrameGeneration;
	GDVIRTUAL3R(Dictionary, _generate_frame, Dictionary, RID, double)
	GDVIRTUAL1(_reset_history, StringName)

protected:
	static void _bind_methods();

public:
	enum Status {
		OK,
		SKIPPED,
		ERROR,
	};
};

VARIANT_ENUM_CAST(FrameGenerationBackend::Status);

class FrameGeneration : public Object {
	GDCLASS(FrameGeneration, Object);

public:
	enum Mode {
		MODE_DUPLICATE,
		MODE_BACKEND,
	};

	enum Placement {
		PLACEMENT_BEFORE_REAL,
		PLACEMENT_AFTER_REAL,
	};

	static constexpr int API_VERSION = 1;

private:
	static FrameGeneration *singleton;

	struct Configuration {
		bool enabled = false;
		RID viewport;
		Mode mode = MODE_DUPLICATE;
		Placement placement = PLACEMENT_BEFORE_REAL;
		Ref<FrameGenerationBackend> backend;
	};

	struct Stats {
		bool supported = false;
		StringName fallback_reason;
		int present_mode = -1;
		uint64_t real_frames = 0;
		int requested_present_mode = -1;
		uint64_t refresh_usec = 0;
	};

	mutable Mutex mutex;
	Configuration requested;
	Stats published;
	struct PresentSlot {
		uint64_t frame_id = 0;
		uint64_t target_usec = 0;
		uint64_t call_usec = 0;
		const char *drop_reason = nullptr;
	};
	struct PresentIntervals {
		static constexpr uint32_t CAPACITY = 240;
		enum Transition : uint8_t {
			ANY,
			GENERATED_TO_REAL,
			REAL_TO_GENERATED,
		};
		uint64_t previous_usec = 0;
		uint64_t previous_frame_id = 0;
		bool previous_generated = false;
		uint64_t values[CAPACITY] = {};
		Transition transitions[CAPACITY] = {};
		uint32_t count = 0;
		uint32_t next = 0;

		static constexpr uint32_t OBSERVATION_CAPACITY = 16;
		struct Observation {
			uint64_t timestamp_usec = 0;
			uint64_t frame_id = 0;
			uint64_t present_id = 0;
			bool generated = false;
		};
		Observation observations[OBSERVATION_CAPACITY];
		uint32_t observation_count = 0;
		uint32_t next_observation = 0;

		void add(uint64_t p_usec, uint64_t p_frame_id, bool p_generated, uint64_t p_present_id = 0);
		Dictionary percentiles(Transition p_transition = ANY, uint64_t p_refresh_usec = 0) const;
		Array recent_observations() const;
	};
	PresentSlot last_present[2];
	PresentIntervals cpu_intervals;
	PresentIntervals wait_intervals;
	PresentIntervals display_intervals;
	const char *display_timing_stage = nullptr;
	HashMap<StringName, uint64_t> drop_counts;
	// Recent durations of calls that can block presentation, for diagnostics (see get_stats()).
	struct BlockingSamples {
		uint32_t values[256] = {};
		uint32_t next = 0;
		uint32_t count = 0;
	} blocking[4];
	uint64_t real_accepted = 0;
	uint64_t generated_submitted = 0;
	uint64_t generated_accepted = 0;
	uint64_t generated_dropped = 0;
	uint32_t present_queue_depth = 0;
	SafeFlag present_failed;
	std::atomic<bool> configuration_dirty{ false };
	SafeNumeric<uint32_t> queue_depth{ 0 };
	bool stopped = false;

	// Render-thread state.
	Configuration active;
	Stats stats;
	uint64_t generation_epoch = 0;
	uint64_t real_frame_id = 0;
	uint64_t time_usec = 0;
	uint64_t last_time_usec = 0;
	uint64_t last_interval_usec = 0;
	uint64_t interval_usec = 0;
	uint64_t refresh_usec = 0;
	uint64_t next_refresh_query_usec = 0;
	double refresh_budget = 0.0;
	uint64_t last_real_id = 0;

	RID selected_target;
	RID selected_camera;
	bool selected_transparent = false;
	bool rendered = false;
	bool history_ready = false;
	bool real_blit = false;
	bool can_capture = false;
	bool have_history = false;
	bool separate_present_queue = false;
	bool candidate = false;
	// After-real placement: the real frame was presented early in this frame, and the intermediate
	// drawn after it is presented by the frame's own swap.
	bool real_early = false;
	bool generated_after_real = false;
	struct RealPresent {
		FrameGenerationPresent::Result result = FrameGenerationPresent::UNAVAILABLE;
		uint64_t target_usec = 0;
		uint64_t call_usec = 0;
		bool recreate = false;
	} early_real;

	RID output_target;
	RID duplicate_history;
	Size2i output_size;
	Size2i render_size;
	bool use_hdr = false;
	bool use_debanding = false;
	bool transparent = false;
	Transform3D previous_transform;
	Projection previous_projection;
	RID previous_camera;

	void _discard_history();
	void _free_targets();
	void _publish();
	void _ensure_target(RID &r_target);
	void _shutdown_on_render_thread();
	void _finish_frame(bool p_presented, FrameGenerationPresent::Result p_result, uint64_t p_target_usec, uint64_t p_call_usec, bool p_recreate);

protected:
	static void _bind_methods();

public:
	static FrameGeneration *get_singleton() { return singleton; }
	FrameGeneration();
	~FrameGeneration();

	void set_enabled(bool p_enabled);
	void set_target_viewport(RID p_viewport);
	void set_mode(Mode p_mode);
	void set_placement(Placement p_placement);
	Error set_backend(const Ref<FrameGenerationBackend> &p_backend, int p_api_version);
	void reset_history();
	Dictionary get_stats() const;
	void shutdown();

	void begin_frame(uint64_t p_real_frame_id, bool p_present);
	bool is_target(RID p_viewport) const { return active.enabled && active.viewport == p_viewport; }
	void select_viewport(RID p_target, RID p_camera, DisplayServerEnums::WindowID p_window, bool p_mono, bool p_canvas_background, bool p_transparent, RSE::ViewportMSAA p_canvas_msaa);
	bool is_capture_target(RID p_render_target) const { return can_capture && selected_target.is_valid() && selected_target == p_render_target; }
	bool needs_motion(RID p_render_target) const { return active.mode == MODE_BACKEND && is_capture_target(p_render_target); }
	bool needs_motion_history() const { return can_capture && active.mode == MODE_BACKEND && active.backend.is_valid(); }
	void capture(RID p_target, RID p_depth, RID p_motion, const Size2i &p_render_size, const Transform3D &p_transform, const Projection &p_projection, const Vector2 &p_jitter);
	RID get_canvas_target(RID p_target) const;
	void reject_canvas_sdf(RID p_target);
	void reject_canvas_background(RID p_target);
	void finish_viewport(RID p_target);
	RID take_candidate(DisplayServerEnums::WindowID p_window, RID p_target, int p_blit_count);
	uint64_t get_real_frame_id() const { return real_frame_id; }
	void configure_present(FrameGenerationPresent &r_present);
	void generated_presented(const FrameGenerationPresent &p_present);
	bool tracks_real_blit(RID p_target) const { return rendered && selected_target == p_target; }
	void mark_real_blit(bool p_drawn, const FrameGenerationPresent &p_present);
	bool should_track_real_present() const { return active.enabled && real_blit; }
	void finish_frame(const FrameGenerationPresent *p_present = nullptr);
	// Only a backend can produce an image after the newest real frame; duplicates always precede it.
	bool places_after_real() const { return active.enabled && active.mode == MODE_BACKEND && active.placement == PLACEMENT_AFTER_REAL; }
	void real_presented_early(const FrameGenerationPresent &p_present);
	bool presented_real_early() const { return real_early; }
	void set_generated_after_real(bool p_pending) { generated_after_real = p_pending; }
	bool has_generated_after_real() const { return generated_after_real; }
	void drop_generated_after_real(const char *p_reason);
	void finish_frame_after_real();

	void record_present(bool p_generated, uint64_t p_frame_id, uint64_t p_target_usec, uint64_t p_call_usec, bool p_accepted, const char *p_drop_reason = nullptr);
	void record_generated_submission();
	enum Blocking {
		BLOCKING_ACQUIRE, // render thread: acquiring a swapchain image, including waits for older slots
		BLOCKING_HANDOFF, // render thread: handing a submitted image to the presenter
		BLOCKING_REAL_PRESENT, // vkQueuePresentKHR for a real image
		BLOCKING_GENERATED_PRESENT, // vkQueuePresentKHR for an intermediate image
	};
	void record_blocking(Blocking p_kind, uint64_t p_usec);
	void record_present_wait(uint64_t p_usec, uint64_t p_frame_id, bool p_generated, uint64_t p_present_id);
	void record_present_timing(uint64_t p_usec, uint64_t p_frame_id, bool p_generated, uint64_t p_present_id, const char *p_stage = "actual_present");
	void set_present_queue_depth(uint32_t p_depth);
	void reset_present_intervals();
	void reset_present_feedback(bool p_display_timing);
};

VARIANT_ENUM_CAST(FrameGeneration::Mode);
VARIANT_ENUM_CAST(FrameGeneration::Placement);
