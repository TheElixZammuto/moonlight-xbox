// clang-format off
#include "pch.h"
// clang-format on
#include "Pacer.h"
#include <algorithm>
#include <chrono>
#include <thread>
#include <windows.h>
#include "..\Common\DirectXHelper.h"
#include "../Plot/ImGuiPlots.h"
#include "FFmpegDecoder.h"
#include "FrameQueue.h"
#include "Utils.hpp"

// Frame Pacing operation
//
// 3 threads use this class:
//
// Decoder thread (run from moonlight-common-c)
//   * calls submitFrame() to queue a new AVFrame to FrameQueue class via FrameQueue::instance().enqueue(frame)
//   * Frames are dropped at enqueue time, in an alternating manner, when high water mark (default 2 + 1) is exceeded
//   * IDR frames are never dropped
//
// vsyncHardware thread:
//   * low-priority background thread responsible for tracking accurate vsync stats via GetFrameStatistics()
//
// main render loop thread:
//   * calls waitForFrame() with a timeout, to wait for new frames to become available in FrameQueue
//   * calls renderOnMainThread to render decoded video frame via VideoRenderer
//   * calls waitBeforePresent() using vsync timing data to align with the next vblank interval (or half-vblank for 120hz on Xbox)
//
// Calls to FQLog() and functions called within FQLog() are no-op unless you define FRAME_QUEUE_VERBOSE in pch.h
// and build in Debug mode.

constexpr int FRAME_QUEUE_LOW = 1;
constexpr int FRAME_QUEUE_HIGH = 3;

using steady_clock = std::chrono::steady_clock;
using namespace moonlight_xbox_dx;

Pacer &Pacer::instance() {
	static Pacer inst;
	return inst;
}

/// Initialize the singleton with no active stream or hardware timing history.
Pacer::Pacer()
    : m_Running(false),
      m_DeviceResources(),
      m_VsyncThread(),
      m_Stopping(false),
      m_StreamFps(0),
      m_RefreshRate(0.0),
      m_PacingMode(FramePacingMode::Immediate),
      m_FrameCadence(),
      m_LastSyncRefreshCount(0),
      m_LastSyncQpc(0),
      m_VsyncIntervalQpc(0),
      m_PresentTracker(8) {
}

void Pacer::deinit() {
	m_Running.store(false, std::memory_order_release);
	m_Stopping.store(true, std::memory_order_release);

	// Stop and clear out FrameQueue
	FrameQueue::instance().stop();

	// Stop the vsync thread
	if (m_VsyncThread.joinable()) {
		m_VsyncThread.join();
	}

	m_DeviceResources = nullptr;

	if (m_CurrentFrame) {
		av_frame_free(&m_CurrentFrame);
		m_CurrentFrame = nullptr;
	}

	Utils::Logf("Pacer: deinit\n");
}

/// Reset per-stream timing under the statistics lock before starting the pacing worker.
void Pacer::init(const std::shared_ptr<DX::DeviceResources> &res, int streamFps, double refreshRate, FramePacingMode mode) {
	// The render loop can query pacing before decoder initialization finishes.
	std::scoped_lock<std::mutex> lock(m_FrameStatsLock);
	m_Stopping.store(false, std::memory_order_release);
	m_DeviceResources = res;
	m_StreamFps = streamFps;
	m_RefreshRate = refreshRate;
	m_PacingMode.store(mode, std::memory_order_release);
#ifdef _DEBUG
	m_GpuPerformanceTimer = std::make_unique<DX::GpuPerformanceTimer>(res);
#endif

	m_FrameCadence.init(m_RefreshRate > 0.0 ? m_RefreshRate : 60.0, static_cast<double>(streamFps));

	Utils::Logf("Frame Pacer init: mode %s, streamFps %d, refreshRate %.2f\n",
	            pacingName(), m_StreamFps, m_RefreshRate);

	m_vhsum = 0;
	m_vhcount = 0;
	m_vhidx = 0;
	std::fill(m_vhistory.begin(), m_vhistory.end(), 0);
	m_LastSyncRefreshCount = 0;
	m_LastSyncQpc = 0;
	m_VsyncIntervalQpc = 0;
	m_LastSyncTarget = 0;
	m_ewmaVsyncDriftQpc = MsToQpc(0.0001);

	// Start FrameQueue so it's ready to receive new frames
	FrameQueue::instance().setHighWaterMark(FRAME_QUEUE_HIGH);
	FrameQueue::instance().start();

	if (!m_VsyncThread.joinable()) {
		m_VsyncThread = std::thread(&Pacer::vsyncHardware, this);
	}

	m_Running.store(true, std::memory_order_release);
}

FramePacingMode Pacer::pacingMode() const {
	return m_PacingMode.load(std::memory_order_acquire);
}

const char *Pacer::pacingName() const {
	switch (pacingMode()) {
	case FramePacingMode::Immediate: return "immediate";
	case FramePacingMode::DisplayLockedFifo: return "display-locked FIFO";
	default: return "display-locked";
	}
}

void Pacer::cyclePacingMode() {
	auto mode = pacingMode();
	switch (mode) {
	case FramePacingMode::Immediate: mode = FramePacingMode::DisplayLocked; break;
	case FramePacingMode::DisplayLocked: mode = FramePacingMode::DisplayLockedFifo; break;
	case FramePacingMode::DisplayLockedFifo: mode = FramePacingMode::Immediate; break;
	}
	m_PacingMode.store(mode, std::memory_order_release);
}

void Pacer::vsyncHardware() {
	if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL)) {
		Utils::Logf("Failed to set vsyncHardware priority: %d\n", GetLastError());
	}

	Utils::Logf("vsyncHardware stats thread started, qpcFreq=%lld ticksPerMs=%lld\n",
	            QpcFreq(), MsToQpc(1.0));

	while (!stopping()) {
		// All this thread does is wake up every vsync and record the precise vsync QPC the system
		// tracks. This data is several frames out of date but it's enough to
		// very precisely time present calls and to determine the vsync interval.
		m_DeviceResources->GetDXGIOutput()->WaitForVBlank();
		FrameMarkNamed("VBlank");
		updateFrameStats();
	}

	Utils::Logf("vsyncHardware stats thread stopped\n");
}

/// Update the vsync estimate from consecutive hardware samples, or seed fallback timing.
// Based on mpv's d3d11_get_vsync().
void Pacer::updateFrameStats() {
	std::scoped_lock<std::mutex> lock(m_FrameStatsLock);

	// After we've presented a couple of frames, we can obtain the true vsync interval
	DXGI_FRAME_STATISTICS stats;
	HRESULT hr = m_DeviceResources->GetSwapChain()->GetFrameStatistics(&stats);
	if (hr == DXGI_ERROR_FRAME_STATISTICS_DISJOINT) {
		m_PresentTracker.Reset();
	}
	else if (hr == S_OK && stats.SyncRefreshCount != 0 && stats.SyncQPCTime.QuadPart > 0) {
		UINT srcPassed = 0;
		int64_t sqtPassed = 0;
		// Only compare consecutive hardware samples from the same timing epoch.
		if (m_LastSyncRefreshCount != 0 && m_LastSyncQpc > 0 &&
		    stats.SyncRefreshCount > m_LastSyncRefreshCount && stats.SyncQPCTime.QuadPart > m_LastSyncQpc) {
			srcPassed = stats.SyncRefreshCount - m_LastSyncRefreshCount;
			sqtPassed = stats.SyncQPCTime.QuadPart - m_LastSyncQpc;
		}
		m_LastSyncRefreshCount = stats.SyncRefreshCount;
		m_LastSyncQpc = stats.SyncQPCTime.QuadPart;

		// compare with the last sync target we used in waitBeforePresent
		int64_t driftQpc = 0;
		int64_t lastTargetQpc = m_LastSyncTarget.load(std::memory_order_acquire);
		if (lastTargetQpc) {
			driftQpc = m_LastSyncQpc - lastTargetQpc;
			if (std::llabs(driftQpc) < MsToQpc(0.03)) {
				const double alpha = 0.05; // slow moving average
				m_ewmaVsyncDriftQpc = (1.0 - alpha) * m_ewmaVsyncDriftQpc + alpha * static_cast<double>(driftQpc);
			}
		}

		// If any vsyncs have passed, we can calculate a very accurate interval
		if (srcPassed && sqtPassed) {
			const int64_t intervalQpc = sqtPassed / srcPassed;
			if (intervalQpc <= 0) return;

			// use average from past 10 intervals
			if (m_vhcount == VSYNC_HISTORY_SIZE) {
				m_vhsum -= m_vhistory[m_vhidx];
			} else {
				++m_vhcount;
			}
			m_vhsum += intervalQpc;
			m_vhistory[m_vhidx] = intervalQpc;
			m_vhidx = (m_vhidx + 1) % VSYNC_HISTORY_SIZE;

			// Compute average
			m_VsyncIntervalQpc = m_vhsum / m_vhcount;

			FQLog("updateFrameStats(): LastSyncQpc %lld, Estimated vsync interval: %.3fms (%.2f Hz) (%lld ticks), "
			      "driftQpc %lld (%fms), driftAvg %lld\n",
			      m_LastSyncQpc, QpcToMs(m_VsyncIntervalQpc), 1000.0 / QpcToMs(m_VsyncIntervalQpc), m_VsyncIntervalQpc,
			      driftQpc, QpcToMs(driftQpc), static_cast<int64_t>(m_ewmaVsyncDriftQpc));
		}

		// Compute present-to-display latency
		if (auto entry = m_PresentTracker.Consume(stats)) {
			int32_t refreshDelta = static_cast<int32_t>(stats.PresentRefreshCount - stats.SyncRefreshCount);
			int64_t displayQpc = stats.SyncQPCTime.QuadPart + (refreshDelta * m_VsyncIntervalQpc);
			double latencyMs = QpcToMs(displayQpc - entry->qpcBeforePresent);
			Stats::instance().SubmitPresentDisplayMs(latencyMs);
		}
	} else {
		// We have a chicken and the egg problem here in that no frame stats are available before presenting real frames,
		// so we need to fake some numbers early on so Pacer can at least limp through a few frames.
		double vsyncRR = m_RefreshRate > 0.0 ? m_RefreshRate : 60.0;

		if (IsXbox()) {
			if (vsyncRR >= 120.0) {
				vsyncRR = 60.0;
			} else if (vsyncRR >= 119.0) {
				vsyncRR = 59.94;
			} else if (vsyncRR >= 60.0) {
				vsyncRR = 60.0;
			} else if (vsyncRR >= 59.0) {
				vsyncRR = 59.94;
			}
		}

		// A synthetic timestamp must not be paired with an earlier hardware count.
		m_LastSyncRefreshCount = 0;
		m_LastSyncQpc = QpcNow();
		m_VsyncIntervalQpc = MsToQpc(1000.0 / vsyncRR);

		LogOnce("vsyncHardware(): starting up with interval %.2f based on system rate %.2f\n", vsyncRR, m_RefreshRate);
	}
}

// Main render thread

void Pacer::waitForFrame(double timeoutMs) {
	ZoneScopedC(tracy::Color::Cyan);
	if (!running()) return;

	// Wait for a decoded frame to be available
	const int queueHas = 1;
	FrameQueue::instance().waitForEnqueue(queueHas, timeoutMs);
}

// called by render thread
bool Pacer::renderOnMainThread(std::shared_ptr<VideoRenderer> &sceneRenderer) {
	if (!running()) return false;

	// Use one snapshot even if the user switches modes mid-frame.
	const auto mode = pacingMode();
	if (mode == FramePacingMode::Immediate) {
		return renderModeImmediate(sceneRenderer);
	}
	return renderModeDisplayLocked(sceneRenderer, mode == FramePacingMode::DisplayLockedFifo);
}

// Dequeue a new frame if available and immediately render it. When no new frame is available
// skips Present and relies on the system to continue showing the previous frame.
// Pros: lowest latency, output framerate matches input framerate
// Cons: only works well on Xbox Series for some reason
bool Pacer::renderModeImmediate(std::shared_ptr<VideoRenderer> &sceneRenderer) {
	ZoneScopedC(tracy::Color::Red);
	AVFrame *newFrame = FrameQueue::instance().dequeue();
	if (!newFrame) {
		return false; // no frame, don't Present()
	}

	// if we're a frame behind, catch up
	int queueDepth = FrameQueue::instance().count();
	if (queueDepth > FRAME_QUEUE_LOW) {
		AVFrame *newFrame2 = FrameQueue::instance().dequeue();
		if (newFrame2) {
			av_frame_free(&newFrame);
			newFrame = newFrame2;
			ImGuiPlots::instance().observeFloat(PLOT_DROPPED_PACER, 1.0);
			Stats::instance().SubmitDroppedFrame(1);
		}
	}

	if (m_CurrentFrame) {
		av_frame_free(&m_CurrentFrame);
	}
	m_CurrentFrame = newFrame;

	int64_t beforeRenderQpc = QpcNow();

	// Render it
	FQLog("> Frame rendered [pts: %.3f] [%.2ffps] [%.2fhz] [queued %d]\n",
	      m_CurrentFrame->pts / 90.0, m_FrameCadence.streamFps(), m_FrameCadence.displayHz(), FrameQueue::instance().count());

	if (!sceneRenderer->Render(m_CurrentFrame)) {
		return false; // something went wrong rendering the frame
	}

	if (m_CurrentFrame->opaque_ref) {
		// Count time spent in FrameQueue
		auto *data = reinterpret_cast<MLFrameData *>(m_CurrentFrame->opaque_ref->data);
		Stats::instance().SubmitPacerTime(beforeRenderQpc - data->decodeEndQpc);
	}

	// Keep m_CurrentFrame alive until next frame, it's used to calculate frametime
	return true; // ok to Present()
}

// Attempt to pace rendering based on observed framerate from host pts data
// Pros: always presents at max refresh rate, using either a new frame or a cached previous frame
//       Prevents most artifacts/tearing on Xbox One.
//       May do a better job with e.g. 24fps needing 3:2 pulldown
// Cons: higher latency
//       more difficult to control queue size, requires additional frame drop logic
bool Pacer::renderModeDisplayLocked(std::shared_ptr<VideoRenderer> &sceneRenderer, bool fifo) {
	ZoneScopedC(tracy::Color::Red);
	// Keep cadence tracking warm for stats and live switching. FIFO takes
	// at most one new frame per refresh. The queue still bounds latency.
	const int cadence = m_FrameCadence.decideAdvanceCount();
	const int queueDepth = FrameQueue::instance().count();
	const int advanceCount = FrameCadence::displayLockedAdvance(cadence, queueDepth > FRAME_QUEUE_LOW, fifo);

	for (int i = 0; i < advanceCount; ++i) {
		AVFrame *newFrame = FrameQueue::instance().dequeue();
		if (!newFrame) {
			break;
		}

		if (m_CurrentFrame) {
			if (i > 0) {
				// advanceCount was > 1, so this is a dropped frame
				ImGuiPlots::instance().observeFloat(PLOT_DROPPED_PACER, 1.0);
				Stats::instance().SubmitDroppedFrame(1);
			}
			av_frame_free(&m_CurrentFrame);
		}
		m_CurrentFrame = newFrame;
	}

	if (!m_CurrentFrame) {
		// No frame available yet
		return false;
	}

	int64_t beforeRenderQpc = QpcNow();

	// Render it
	FQLog("> Frame rendered [pts: %.3f] [%.2ffps] [%.2fhz] [advanceCount %d] [queued %d]\n",
	      m_CurrentFrame->pts / 90.0, m_FrameCadence.streamFps(), m_FrameCadence.displayHz(),
	      advanceCount, queueDepth);

	if (!sceneRenderer->Render(m_CurrentFrame)) {
		return false; // something went wrong rendering the frame
	}

	if (m_CurrentFrame->opaque_ref) {
		// Count time spent in FrameQueue
		auto *data = reinterpret_cast<MLFrameData *>(m_CurrentFrame->opaque_ref->data);
		Stats::instance().SubmitPacerTime(beforeRenderQpc - data->decodeEndQpc);
	}

	// Keep m_CurrentFrame alive in case we need to reuse it on the next present
	return true; // ok to Present()
}

// called by render thread, returns true if we waited, false if we missed the target
bool Pacer::waitBeforePresent(int64_t target) {
	ZoneScopedC(tracy::Color::Blue);
	if (!running()) return false;

	int64_t now = QpcNow();
	if (target <= 0) {
		target = getNextVBlankQpc(&now);
	}

	m_LastSyncTarget.store(target, std::memory_order_release);

	if (target > now) {
		FQLog("waitBeforePresent(): waiting %.3fms\n", QpcToMs(target - now));
		SleepUntilQpc(target);
		return true;
	}

	return false;
}

// called by render thread
int64_t Pacer::getCurrentFramePts() {
	if (m_CurrentFrame) {
		return m_CurrentFrame->pts;
	}
	return 0;
}

// end main thread

// called by decoder thread
void Pacer::submitFrame(AVFrame *frame) {
	ZoneScoped;
	// Update cadence from pts if available
	if (frame->pts) {
		m_FrameCadence.observeFramePts(frame->pts);
	}

	int dropCount = FrameQueue::instance().enqueue(frame);
	if (dropCount) {
		Stats::instance().SubmitDroppedFrame(dropCount);
	}

	ImGuiPlots::instance().observeFloat(PLOT_DROPPED_PACER, (float)dropCount);
	float avgQueueSize = ImGuiPlots::instance().observeFloatReturnAvg(PLOT_QUEUED_FRAMES, (float)FrameQueue::instance().count());
	Stats::instance().SubmitAvgQueueSize(avgQueueSize);
}

void Pacer::recordPresent(UINT presentID, int64_t qpcBeforePresent) {
	std::scoped_lock<std::mutex> lock(m_FrameStatsLock);
	m_PresentTracker.Record(presentID, qpcBeforePresent);
}

// Misc helper functions

/// Return a future presentation deadline and capture the current QPC under the timing lock.
/// Xbox fallback timing uses the same refresh-rate mapping as updateFrameStats().
int64_t Pacer::getNextVBlankQpc(int64_t *now) {
	std::scoped_lock<std::mutex> lock(m_FrameStatsLock);
	int64_t target = 0, interval = 0;
	*now = QpcNow();

	if (m_LastSyncQpc <= 0 || m_VsyncIntervalQpc <= 0) {
		// Fallback until vsyncHardware spins up
		double rr = m_RefreshRate > 0.0 ? m_RefreshRate : 60.0;
		if (IsXbox()) {
			if (rr >= 120.0) {
				rr = 60.0;
			} else if (rr >= 119.0) {
				rr = 59.94;
			} else if (rr >= 60.0) {
				rr = 60.0;
			} else if (rr >= 59.0) {
				rr = 59.94;
			}
		}
		interval = MsToQpc(1000.0 / rr);
		target = *now + interval;
	} else {
		interval = m_VsyncIntervalQpc;
		int64_t next = m_LastSyncQpc + static_cast<int64_t>(m_ewmaVsyncDriftQpc);

		// Advance in constant time, even after a long gap between sessions.
		if (next <= *now) {
			next = *now + interval - ((*now - next) % interval);
		}
		target = next;
	}

	if (IsXbox() && m_StreamFps == 120 && m_RefreshRate > 119.0) {
		// 120hz on Xbox requires us to present each frame at half-vsync intervals
		m_FrameCadence.setDisplayHz(1000.0 / QpcToMs(interval / 2));

		int64_t half = interval / 2;
		if (target - half > *now) {
			// we're currently in the first half of a vblank, sleep till the halfway mark
			target -= half;
		}
	} else {
		// Keep true refresh rate synced with cadence
		m_FrameCadence.setDisplayHz(1000.0 / QpcToMs(interval));
	}

	assert(target > *now);

	return target;
}
