# Probes

Programs that hold a **runtime state open** long enough to measure it. No suite runs them:
the layered runner scans `tests/layered/corpus/layer*`, e2e scans `tests/e2e`, stress scans
`tests/stress/programs`, and none of them looks here.

A corpus program answers "is the result right" and is written to finish fast — the layer2
process programs run in 6-16 ms. That is too short to observe anything about the scheduler.
A probe answers "does this state occur, and for how long", so it is allowed to burn CPU.

Run one by hand:

```
build/bin/typec -c tests/probes/<name> -o /tmp/p.tvbc && build/bin/typev /tmp/p.tvbc
```

| Probe | Holds open |
|---|---|
| `spin_main_worker` | Global queue non-empty while the main worker has nothing of its own |
| `io_park_wake` | A worker blocked in the I/O backend while work is handed to it — busy backend |
| `io_park_sleep` | The same, but a quiet backend, where a dropped wake costs the full timeout |
| `workers_zero_wake` | `TV_WORKERS=0`: the main worker parked while an I/O-pool completion lands in the global queue — must exit 7, not hang |
| `affinity_flush` | The batch flush with the preempted root in the young half — instrumented dispatches of the root's pid must all be on the main worker |
| `runnext_cap` | `TV_WORKERS=1`: a ping-pong pair and a yielding third process on the one real worker — the exit code is the longest run of pair rounds between two turns of the third process, 2 with the runnext cap and 32 without it (the driver is spawned without a channel argument so it leaves main's deque, and main busy-loops so the worker takes it before main waits) |
| `bufring_cross_worker` | `TV_WORKERS=4`: four loopback TCP pairs; each server releases its ring buffer on a worker other than the one whose ring lent it, after a `uint` token round trip with a pacer process (the array itself never crosses a channel). Exit 0 with every count full; a return to the wrong ring starves the lender and a receive comes back empty |
| `runnext_park` | 200 rounds of a parent that spawns 50 kids and returns without awaiting them; each kid sleeps 1-3 ms and sends on the driver's channel. A drain that runs the last kid inline hands the driver to that worker's hand-off slot with nothing else queued; the probe exits 0 with `kids_done=10000`, and hangs if a worker can sleep with a process in its own slot (6 runs in 20 did before the sleep test checked the slot). Loop it: `for i in $(seq 50); do timeout 10 typev p.tvbc || echo hang; done` |

Server workloads do not belong here — they are benchmarks, and they live in the benchmarks
tree with the rest of them.

**One run per cell settles nothing.** Measured spread on an HTTP workload at c=1 is 7%
between rounds on a quiet box and 19-31% on a busy one, so a single sample cannot resolve
differences of the size these changes produce. Tail percentiles are worse — a few dozen
interleaved runs per arm per concurrency would be needed to make a claim about p99. Budget
for that before concluding anything, or state the result as "nothing measured contradicts
flat" rather than "neutral".
