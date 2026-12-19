# Display-locked pacing replay

Replays an interval trace and two synthetic controls through the production `FrameCadence` implementation and the display-locked advance decision. Run from the repository root. The test include directory provides an empty stand-in for the UWP precompiled header. No media, network or console is needed.

### MSVC developer prompt

```bat
cl /nologo /EHsc /std:c++17 /O2 /Itests\pacing tests\pacing\replay.cpp Streaming\FrameCadence.cpp /Fe:replay.exe
.\replay.exe tests\pacing\intervals.txt
```

### C++17

```sh
c++ -std=c++17 -O2 -Itests/pacing tests/pacing/replay.cpp Streaming/FrameCadence.cpp -o replay
./replay tests/pacing/intervals.txt
```

## Method

- `intervals.txt` contains 3,326 successive host desktop present intervals in hundredths of a millisecond, totalling 39.01061 s. Only relative durations are included. The source is variable-rate desktop output, not a capture of decoded Xbox arrivals.
- Treat each interval as one new frame at constant transport and decode delay. Derive 90 kHz timestamps from elapsed time. Start cadence at 120 fps, tick at 119.989 Hz, and sweep 32 evenly spaced initial phases across one display period. Feed identical inputs to both policies. Drain the queue at the end.
- Model the three-frame high-water mark and alternating newest/oldest drops for non-IDR frames in `FrameQueue::unsafeEnqueue`. Stock follows cadence and takes an extra frame above one queued frame. FIFO takes at most one. Both reuse the last frame on an empty tick.
- The steady control delivers 1,200 frames, one per refresh. The stress control clusters four arrivals 0.1 ms apart every four refreshes. The test checks frame accounting, the advance rule, more unique frames shown and fewer long holds on the measured trace for every phase.

## Reading the output

Counts pool 32 replays of each input. Each trace mode processes 106,432 arrivals. These phases are repeated observations of the same sequence. `shown` counts distinct frames, `skipped` counts intermediate frames discarded within a refresh and `overflow` counts frames lost on enqueue. `dropped_pct` includes both. A long hold is a gap of at least three ticks between first displays of consecutive shown frames. `mean_queue_ms` measures arrival to first display for shown frames only. It excludes repeats and is not an end-to-end latency measurement.

| Input | Mode | Shown | Skipped | Overflow | Dropped | Mean queue (ms) | Long holds |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Trace | Stock | 85,990 | 20,442 | 0 | 19.207% | 5.182 | 14,399 |
| Trace | FIFO | 106,432 | 0 | 0 | 0.000% | 4.803 | 3,620 |
| Steady | Both, each | 38,400 | 0 | 0 | 0.000% | 4.037 | 0 |
| Bursts | Stock | 19,529 | 9,773 | 9,098 | 49.143% | 9.044 | 7,530 |
| Bursts | FIFO | 29,400 | 0 | 9,000 | 23.438% | 12.527 | 0 |

Results above are from MSVC x64. Floating-point boundary decisions can vary slightly across compilers. The replay excludes network loss, decoding stalls, variable refresh, IDR exceptions, render cost and missed presents. Validate those separately on hardware. FIFO can add queue latency under load and can produce uneven holds for fixed-rate content.
