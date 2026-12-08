/**************************************************************************/
/*  frame_generation_wsi.h                                                */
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

#include <cstdint>

// Carries the optional acquisition policy and present result through the existing RD/WSI path.
struct FrameGenerationPresent {
	enum Result {
		UNAVAILABLE,
		SUBMITTED,
		ACCEPTED,
	};

	static thread_local FrameGenerationPresent *current;
	// The render thread owns the registration and drains it before changing configuration.
	static thread_local void *presenter;
	static thread_local void (*stop_presenter)(void *);
	static void stop() {
		if (presenter) {
			stop_presenter(presenter);
		}
	}

	FrameGenerationPresent *previous;
	uint64_t surface;
	bool generated;
	// The intermediate follows the real frame it was generated from (extrapolation) instead of
	// preceding it; the real frame is then presented without delay.
	bool after_real = false;
	bool recreate = false;
	bool separate_queue = false;
	Result result = UNAVAILABLE;
	uint64_t frame_id = 0;
	uint64_t target_usec = 0;
	uint64_t interval_usec = 0;
	uint64_t refresh_usec = 0;
	uint64_t call_usec = 0;
	int present_mode = -1;
	const char *drop_reason = "swapchain_image_unavailable";

	FrameGenerationPresent(uint64_t p_surface, bool p_generated) :
			previous(current), surface(p_surface), generated(p_generated) {
		current = this;
	}

	~FrameGenerationPresent() {
		current = previous;
	}
};
