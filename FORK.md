# GDP Godot fork

Upstream Godot stable releases plus a short stack of patches, compiled with `precision=double`
(large world coordinates) for Linux and Windows.

## Rules

- Stay close to upstream. Each branch (`gdp/<major.minor>`) is an upstream stable tag plus our patches;
  on an upgrade, rebase the stack onto the new tag.
- One commit per patch, each listed below with why it exists. Prefer patches that could go upstream;
  propose them there when they are general.
- Large features (rendering techniques, new APIs) go in only when measured and only one at a time:
  every patch is rebase work forever.

## Releases

Patches are batched: commits land on the branch without building, and a release is tagged when a batch
is ready (or built manually with the workflow's "Run workflow" button to test it).

Tags are `<upstream version>-gdp.<n>`, e.g. `4.7.2-gdp.1`. `.github/workflows/gdp_builds.yml` builds the
editor and debug/release export templates for Linux (Ubuntu 22.04, glibc <= 2.35) and Windows (MSVC),
and publishes them with `extension_api.json` and `SHA256SUMS`. GDExtensions must be built against that
`extension_api.json` with double precision (godot-cpp `precision=double`, godot-rust `double-precision`).

## Patch stack (on 4.7.2-stable)

| Commit | Why |
|---|---|
| Build workflow, this file, upstream `runner.yml` removed | Our CI; upstream's full CI matrix should not run on this fork. |
| Billboard stability on double builds (backport of unmerged upstream godotengine/godot#116474) | Billboards jitter far from the origin in double builds (upstream #111521). |
| Wayland: wake the events thread explicitly on shutdown | Exit could hang forever when the main thread read the shutdown roundtrip reply itself (upstream #123059). Candidate for upstream. |
| Vulkan frame generation hooks for Forward+ | Experimental `FrameGeneration` singleton and versioned `FrameGenerationBackend` interface: captures the resolved scene before canvas composition and presents one intermediate image per real frame. Off by default; no backend ships with the engine. |
| Timed Vulkan presenter for frame generation | Paces intermediate and real presents from real-frame cadence and GPU readiness; `RenderingDevice::present_intermediate()` so the extra present does not consume a frame slot. Only active while frame generation is enabled. |
| Frame generation placement after the real frame | `FrameGeneration.set_placement(PLACEMENT_AFTER_REAL)`: the real frame is presented at once and the backend's intermediate (alpha 1.5, predicted from the current and earlier frames) follows about half an interval later, for frame extrapolation without added latency. Default placement unchanged. |
| Frame generation presentation blocking times | `FrameGeneration.get_stats()["blocking"]`: recent durations of swapchain acquire, presenter handoff and present calls, for diagnosing pacing. |
