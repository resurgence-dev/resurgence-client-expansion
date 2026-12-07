#pragma once

#include <cstdint>
#include <vector>

#include "gpu/gpu_timing.h"

struct IDirect3DDevice9;

/*
	rcx.gpu's depth pass timing (rcx 0.86): each shadow depth pass of a frame timed on its own, for
	RealCSM's cascades and any other shadowed projected texture (gamemode docs/realcsm-design.md,
	Native (rcx)). Direct3D 9 only, no engine internals.

	The frame is cut into segments at every SetRenderTarget(0, ...) the game makes, and at Present.
	When a segment ends, the depth surface still bound tells what it was: a depth surface that is
	the level of a texture is a shadow depth map (the scene's own depth buffer is a plain surface),
	so the segment was one projected texture's depth pass. Passes are numbered in the order the
	frame draws them, which is the order the shadow manager hands out its depth textures.

	Per pass: gpu, the GPU time between the timestamps at the segment's edges; wall and busy, the
	presenting thread's wall time and own CPU time in the segment (its Direct3D calls for the pass,
	DXVK's front end included). The main thread's part (building the pass's lists) isn't here: that
	is VProf's CClientShadowMgr::ComputeShadowDepthTextures.

	Everything runs on the presenting thread, called from rcx.gpu's observer, and only while
	rcx.gpu is running and depth pass timing is on.
*/
namespace rcx::gpu::passes
{
	constexpr int kMaxPasses = 16;

	struct PassWindow
	{
		uint32_t width = 0;
		uint32_t height = 0;
		Summary gpu;
		Summary wall;
		Summary busy;
	};

	struct DepthWindow
	{
		bool enabled = false;
		double seconds = 0.0;
		uint64_t frames = 0;
		uint64_t framesRead = 0;
		uint64_t dropped = 0;
		uint64_t disjoint = 0;
		uint64_t overflow = 0;
		uint64_t classifyFailed = 0;
		bool truncated = false;
		Summary count;
		Summary gpuTotal;
		Summary wallTotal;
		Summary busyTotal;
		std::vector<PassWindow> passes;
	};

	// Main thread.
	void SetEnabled(bool enabled);
	bool IsEnabled();
	void BeginWindow();
	DepthWindow GetWindow(double cyclesPerMs);

	// The presenting thread, from rcx.gpu's observer.
	void OnFrameStart(IDirect3DDevice9* device);
	void OnSetRenderTarget(IDirect3DDevice9* device);
	void OnFrameEnd(IDirect3DDevice9* device);

	// Releases the queries (timing stopped); OnReset also lets a device that failed to make them try again.
	void Release();
	void OnReset();
}
