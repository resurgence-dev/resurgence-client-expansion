#include "gpu/depth_passes.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>

#include <windows.h>
#include <d3d9.h>

#include "core/core.h"

namespace rcx::gpu::passes
{
	namespace
	{
		// Frames in flight; a frame's set is read once the GPU is past it, normally 2-3 frames later.
		constexpr int kFrameSets = 8;

		// Timestamps a frame can keep: each pass needs its start and end, and a pass's end can start the next.
		constexpr int kStamps = kMaxPasses * 2 + 2;

		// Samples kept per metric in a window: about 5 minutes at 60 frames a second.
		constexpr size_t kMaxSamples = 20000;

		struct Pass
		{
			int startStamp = -1;
			int endStamp = -1;
			double wallMs = 0.0;
			uint64_t busyCycles = 0;
			uint32_t width = 0;
			uint32_t height = 0;
		};

		struct FrameSet
		{
			IDirect3DQuery9* disjoint = nullptr;
			IDirect3DQuery9* frequency = nullptr;
			IDirect3DQuery9* stamps[kStamps]{};
			Pass passes[kMaxPasses]{};
			int passCount = 0;
			bool issued = false;
		};

		struct PassSamples
		{
			uint32_t width = 0;
			uint32_t height = 0;
			std::vector<double> gpu;
			std::vector<double> wall;
			std::vector<double> busyCycles;
		};

		struct Samples
		{
			std::vector<double> count;
			std::vector<double> gpuTotal;
			std::vector<double> wallTotal;
			std::vector<double> busyCyclesTotal;
			PassSamples passes[kMaxPasses];
		};

		std::atomic<bool> enabled{false};

		// The presenting thread's side.
		FrameSet sets[kFrameSets]{};
		std::deque<int> issuedOrder;
		bool queriesMade = false;
		bool queriesFailed = false;
		int nextSet = 0;
		int openSet = -1;

		// The open frame: stamps [0, kept) belong to its passes; open is the stamp the current segment
		// began at (kept or not), -1 when the frame ran out of stamps.
		int kept = 0;
		int open = -1;
		double segmentStartMs = 0.0;
		uint64_t segmentStartCycles = 0;

		// Shared with Lua.
		std::mutex dataMutex;
		Samples samples;
		double windowStartMs = 0.0;
		uint64_t windowFrames = 0;
		uint64_t windowFramesRead = 0;
		uint64_t windowDropped = 0;
		uint64_t windowDisjoint = 0;
		uint64_t windowOverflow = 0;
		uint64_t windowClassifyFailed = 0;
		bool windowTruncated = false;

		double NowMs()
		{
			static const double ticksPerMs = []()
			{
				LARGE_INTEGER frequency{};
				QueryPerformanceFrequency(&frequency);
				return static_cast<double>(frequency.QuadPart) / 1000.0;
			}();

			LARGE_INTEGER counter{};
			QueryPerformanceCounter(&counter);
			return static_cast<double>(counter.QuadPart) / ticksPerMs;
		}

		uint64_t ThreadCycles()
		{
			ULONG64 cycles = 0;
			QueryThreadCycleTime(GetCurrentThread(), &cycles);
			return cycles;
		}

		void ReleaseQuery(IDirect3DQuery9*& query)
		{
			if (query != nullptr)
			{
				query->Release();
				query = nullptr;
			}
		}

		void ReleaseQueries()
		{
			for (FrameSet& set : sets)
			{
				ReleaseQuery(set.disjoint);
				ReleaseQuery(set.frequency);

				for (IDirect3DQuery9*& stamp : set.stamps)
				{
					ReleaseQuery(stamp);
				}

				set.passCount = 0;
				set.issued = false;
			}

			issuedOrder.clear();
			queriesMade = false;
			nextSet = 0;
			openSet = -1;
			open = -1;
		}

		bool MakeQueries(IDirect3DDevice9* device)
		{
			if (queriesMade)
			{
				return true;
			}

			if (queriesFailed)
			{
				return false;
			}

			for (FrameSet& set : sets)
			{
				bool made = SUCCEEDED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMPDISJOINT, &set.disjoint))
					&& SUCCEEDED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ, &set.frequency));

				for (int index = 0; index < kStamps && made; index++)
				{
					made = SUCCEEDED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &set.stamps[index]));
				}

				if (!made)
				{
					ReleaseQueries();
					queriesFailed = true;
					rcx::core::Log("gpu: depth pass timing has no timestamp queries; it stays off");
					return false;
				}
			}

			queriesMade = true;
			return true;
		}

		void Append(std::vector<double>& list, double value)
		{
			if (list.size() >= kMaxSamples)
			{
				windowTruncated = true;
				return;
			}

			list.push_back(value);
		}

		/*
			Whether the depth surface bound now is a level of a texture (a shadow depth map), and its
			size. failed: the device wouldn't say (a pure device refuses Get calls).
		*/
		bool BoundDepthIsTexture(IDirect3DDevice9* device, uint32_t& width, uint32_t& height, bool& failed)
		{
			IDirect3DSurface9* depth = nullptr;
			HRESULT result = device->GetDepthStencilSurface(&depth);

			if (result == D3DERR_NOTFOUND || (SUCCEEDED(result) && depth == nullptr))
			{
				return false;
			}

			if (FAILED(result))
			{
				failed = true;
				return false;
			}

			D3DSURFACE_DESC desc{};
			bool isTexture = false;

			if (SUCCEEDED(depth->GetDesc(&desc)) && (desc.Usage & D3DUSAGE_DEPTHSTENCIL) != 0)
			{
				IDirect3DTexture9* texture = nullptr;

				if (SUCCEEDED(depth->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&texture))) && texture != nullptr)
				{
					isTexture = true;
					width = desc.Width;
					height = desc.Height;
					texture->Release();
				}
			}

			depth->Release();
			return isTexture;
		}

		// Ends the current segment and starts the next at a new timestamp.
		void Boundary(IDirect3DDevice9* device)
		{
			if (openSet < 0 || open < 0)
			{
				return;
			}

			FrameSet& set = sets[openSet];
			double now = NowMs();
			uint64_t cycles = ThreadCycles();
			uint32_t width = 0;
			uint32_t height = 0;
			bool failed = false;
			bool depth = BoundDepthIsTexture(device, width, height, failed);

			if (failed)
			{
				std::lock_guard<std::mutex> lock(dataMutex);
				windowClassifyFailed++;
			}

			if (depth)
			{
				// The pass keeps its start stamp and takes the next as its end, which starts the next segment.
				int start = open;
				int end = start < kept ? kept : start + 1;

				if (end >= kStamps || set.passCount >= kMaxPasses)
				{
					open = -1;

					std::lock_guard<std::mutex> lock(dataMutex);
					windowOverflow++;
					return;
				}

				set.stamps[end]->Issue(D3DISSUE_END);
				Pass& pass = set.passes[set.passCount];
				pass.startStamp = start;
				pass.endStamp = end;
				pass.wallMs = now - segmentStartMs;
				pass.busyCycles = cycles - segmentStartCycles;
				pass.width = width;
				pass.height = height;
				set.passCount++;
				kept = end + 1;
				open = end;
			}
			else
			{
				// Not a depth pass: its start stamp is free again unless a pass kept it as its end.
				int next = open < kept ? kept : open;

				if (next >= kStamps)
				{
					open = -1;
					return;
				}

				set.stamps[next]->Issue(D3DISSUE_END);
				open = next;
			}

			segmentStartMs = now;
			segmentStartCycles = cycles;
		}

		// Reads every finished frame, oldest first, and stops at the first the GPU hasn't reached.
		void ReadFinished()
		{
			while (!issuedOrder.empty())
			{
				FrameSet& set = sets[issuedOrder.front()];
				BOOL disjoint = FALSE;
				UINT64 frequency = 0;
				UINT64 ticks[kStamps]{};
				bool pending = false;
				bool failed = false;

				HRESULT head[2] = {set.disjoint->GetData(&disjoint, sizeof(disjoint), 0), set.frequency->GetData(&frequency, sizeof(frequency), 0)};

				for (HRESULT result : head)
				{
					pending = pending || result == S_FALSE;
					failed = failed || FAILED(result);
				}

				for (int index = 0; index < set.passCount && !pending && !failed; index++)
				{
					const Pass& pass = set.passes[index];
					HRESULT results[2] = {
						set.stamps[pass.startStamp]->GetData(&ticks[pass.startStamp], sizeof(UINT64), 0),
						set.stamps[pass.endStamp]->GetData(&ticks[pass.endStamp], sizeof(UINT64), 0)
					};

					for (HRESULT result : results)
					{
						pending = pending || result == S_FALSE;
						failed = failed || FAILED(result);
					}
				}

				if (pending && !failed)
				{
					return;
				}

				issuedOrder.pop_front();
				set.issued = false;

				std::lock_guard<std::mutex> lock(dataMutex);

				if (failed || disjoint || frequency == 0)
				{
					windowDisjoint++;
					continue;
				}

				double ticksPerMs = static_cast<double>(frequency) / 1000.0;
				double gpuTotal = 0.0;
				double wallTotal = 0.0;
				double busyTotal = 0.0;

				for (int index = 0; index < set.passCount; index++)
				{
					const Pass& pass = set.passes[index];
					UINT64 start = ticks[pass.startStamp];
					UINT64 end = ticks[pass.endStamp];
					double gpu = end >= start ? static_cast<double>(end - start) / ticksPerMs : 0.0;
					PassSamples& target = samples.passes[index];
					target.width = pass.width;
					target.height = pass.height;
					Append(target.gpu, gpu);
					Append(target.wall, pass.wallMs);
					Append(target.busyCycles, static_cast<double>(pass.busyCycles));
					gpuTotal += gpu;
					wallTotal += pass.wallMs;
					busyTotal += static_cast<double>(pass.busyCycles);
				}

				windowFramesRead++;
				Append(samples.count, static_cast<double>(set.passCount));
				Append(samples.gpuTotal, gpuTotal);
				Append(samples.wallTotal, wallTotal);
				Append(samples.busyCyclesTotal, busyTotal);
			}
		}

		std::vector<double> Scaled(const std::vector<double>& values, double divisor)
		{
			std::vector<double> scaled;

			if (divisor <= 0.0)
			{
				return scaled;
			}

			scaled.reserve(values.size());

			for (double value : values)
			{
				scaled.push_back(value / divisor);
			}

			return scaled;
		}
	}

	void SetEnabled(bool on)
	{
		if (enabled.exchange(on) != on)
		{
			rcx::core::Log("gpu: depth pass timing %s", on ? "on" : "off");
		}
	}

	bool IsEnabled()
	{
		return enabled.load();
	}

	void BeginWindow()
	{
		std::lock_guard<std::mutex> lock(dataMutex);
		samples = Samples{};
		windowStartMs = NowMs();
		windowFrames = 0;
		windowFramesRead = 0;
		windowDropped = 0;
		windowDisjoint = 0;
		windowOverflow = 0;
		windowClassifyFailed = 0;
		windowTruncated = false;
	}

	DepthWindow GetWindow(double cyclesPerMs)
	{
		Samples copy;
		DepthWindow window{};
		window.enabled = enabled.load();

		{
			std::lock_guard<std::mutex> lock(dataMutex);
			copy = samples;
			window.seconds = (NowMs() - windowStartMs) / 1000.0;
			window.frames = windowFrames;
			window.framesRead = windowFramesRead;
			window.dropped = windowDropped;
			window.disjoint = windowDisjoint;
			window.overflow = windowOverflow;
			window.classifyFailed = windowClassifyFailed;
			window.truncated = windowTruncated;
		}

		window.count = Summarize(std::move(copy.count));
		window.gpuTotal = Summarize(std::move(copy.gpuTotal));
		window.wallTotal = Summarize(std::move(copy.wallTotal));
		window.busyTotal = Summarize(Scaled(copy.busyCyclesTotal, cyclesPerMs));

		for (PassSamples& pass : copy.passes)
		{
			if (pass.gpu.empty())
			{
				break;
			}

			PassWindow summary{};
			summary.width = pass.width;
			summary.height = pass.height;
			summary.busy = Summarize(Scaled(pass.busyCycles, cyclesPerMs));
			summary.gpu = Summarize(std::move(pass.gpu));
			summary.wall = Summarize(std::move(pass.wall));
			window.passes.push_back(summary);
		}

		return window;
	}

	void OnFrameStart(IDirect3DDevice9* device)
	{
		if (!enabled.load())
		{
			if (queriesMade)
			{
				ReleaseQueries();
			}

			return;
		}

		if (!MakeQueries(device))
		{
			return;
		}

		FrameSet& set = sets[nextSet];

		if (set.issued)
		{
			// The GPU is more than kFrameSets frames behind: reuse the oldest set unread.
			issuedOrder.erase(std::remove(issuedOrder.begin(), issuedOrder.end(), nextSet), issuedOrder.end());
			set.issued = false;

			std::lock_guard<std::mutex> lock(dataMutex);
			windowDropped++;
		}

		set.passCount = 0;
		set.disjoint->Issue(D3DISSUE_BEGIN);
		set.stamps[0]->Issue(D3DISSUE_END);
		openSet = nextSet;
		nextSet = (nextSet + 1) % kFrameSets;
		kept = 0;
		open = 0;
		segmentStartMs = NowMs();
		segmentStartCycles = ThreadCycles();
	}

	void OnSetRenderTarget(IDirect3DDevice9* device)
	{
		if (!enabled.load() || !queriesMade)
		{
			return;
		}

		Boundary(device);
	}

	void OnFrameEnd(IDirect3DDevice9* device)
	{
		if (!queriesMade)
		{
			return;
		}

		if (openSet >= 0)
		{
			Boundary(device);
			FrameSet& set = sets[openSet];
			set.frequency->Issue(D3DISSUE_END);
			set.disjoint->Issue(D3DISSUE_END);
			set.issued = true;
			issuedOrder.push_back(openSet);
			openSet = -1;
			open = -1;

			std::lock_guard<std::mutex> lock(dataMutex);
			windowFrames++;
		}

		ReadFinished();
	}

	void Release()
	{
		if (queriesMade)
		{
			ReleaseQueries();
		}
	}

	void OnReset()
	{
		ReleaseQueries();
		queriesFailed = false;
	}
}
