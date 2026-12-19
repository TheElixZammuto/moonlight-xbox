// Standalone C++17 replay. See README.md. No Xbox SDK or video data required.
#include "../../Streaming/FrameCadence.h"
#include <algorithm>
#include <cmath>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
constexpr int phases = 32;
constexpr double tick = 1000.0 / 119.989;

void check(bool condition) {
	if (!condition) throw std::runtime_error("pacing replay invariant failed");
}

struct Result {
	int shown = 0, skipped = 0, overflow = 0, longHolds = 0;
	double wait = 0.0;
};

// Constant transport and decode delay. Simulate the non-IDR high-water
// behavior of FrameQueue::unsafeEnqueue and drain before counting losses.
Result replay(const std::vector<double> &arrival, int phase, bool fifo) {
	FrameCadence cadence;
	cadence.init(119.989, 120.0);
	std::deque<double> queue;
	Result result;
	size_t next = 0;
	bool droppedLast = false;
	int lastShow = -1;
	for (int t = 0; next < arrival.size() || !queue.empty(); ++t) {
		const double now = (t + double(phase) / phases) * tick;
		check(now < arrival.back() + 1000);
		while (next < arrival.size() && arrival[next] <= now) {
			const double ms = arrival[next++];
			cadence.observeFramePts(std::llround(ms * 90));
			if (queue.size() == 3) {
				++result.overflow;
				if (!droppedLast) {
					droppedLast = true;
					continue;
				}
				queue.pop_front();
			}
			droppedLast = false;
			queue.push_back(ms);
		}

		const int advance = cadence.decideAdvanceCount();
		const bool catchUp = queue.size() > 1;
		const int take = FrameCadence::displayLockedAdvance(advance, catchUp, fifo);
		check(take == (fifo ? 1 : advance + int(catchUp)));
		const int n = std::min(take, int(queue.size()));
		if (!n) continue;
		result.wait += now - queue[n - 1];
		result.skipped += n - 1;
		++result.shown;
		if (lastShow >= 0 && t - lastShow >= 3) ++result.longHolds;
		lastShow = t;
		for (int i = 0; i < n; ++i) queue.pop_front();
	}
	check(result.shown + result.skipped + result.overflow == int(arrival.size()));
	return result;
}

void compare(const char *name, const std::vector<double> &arrival, bool expectImprovement) {
	for (bool fifo : {false, true}) {
		int shown = 0, skipped = 0, overflow = 0, holds = 0;
		double wait = 0;
		for (int i = 0; i < phases; ++i) {
			const auto r = replay(arrival, i, fifo);
			shown += r.shown;
			skipped += r.skipped;
			overflow += r.overflow;
			holds += r.longHolds;
			wait += r.wait;
			if (expectImprovement && fifo) {
				const auto stock = replay(arrival, i, false);
				check(r.shown > stock.shown && r.longHolds < stock.longHolds);
			}
		}
		std::cout << name << (fifo ? " FIFO" : " stock")
		          << " shown=" << shown << " skipped=" << skipped << " overflow=" << overflow
		          << " dropped_pct=" << 100.0 * (skipped + overflow) / (phases * arrival.size())
		          << " mean_queue_ms=" << wait / shown << " holds_3plus_ticks=" << holds << '\n';
	}
}
} // namespace

int main(int argc, char **argv) {
	if (argc != 2) return 2;
	std::ifstream in(argv[1]);
	std::vector<double> trace;
	int elapsed = 0;
	for (int delta; in >> delta;) {
		check(delta > 0);
		elapsed += delta;
		trace.push_back(elapsed / 100.0);
	}
	check(in.eof() && trace.size() == 3326 && elapsed == 3901061);
	std::cout << std::fixed << std::setprecision(3);
	compare("trace", trace, true);
	std::vector<double> steady, burst;
	for (int i = 1; i <= 1200; ++i) {
		steady.push_back(i * tick);
		// Four closely spaced arrivals per four refreshes, above the high-water mark.
		burst.push_back((1 + (i - 1) / 4) * 4 * tick + ((i - 1) % 4) * 0.1);
	}
	compare("steady", steady, false);
	compare("burst", burst, false);
}
