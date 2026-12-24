# multi [![CI](https://github.com/luckyneko/multi/actions/workflows/ci.yml/badge.svg?branch=master)](https://github.com/luckyneko/multi/actions/workflows/ci.yml)&nbsp; [![Docs](https://github.com/luckyneko/multi/actions/workflows/docs.yml/badge.svg?branch=master)](https://luckyneko.github.io/multi/)&nbsp; ![Release](https://img.shields.io/github/v/release/luckyneko/multi?include_prereleases)
C++17 real-time threading framework

API reference (Doxygen, regenerated from `master` on push): **<https://luckyneko.github.io/multi/>**

## Build / Integrate

multi is a static library only. It is **recommended** to submodule or copy into your repo.

### To build stand-alone:
``` sh
git clone https://github.com/luckyneko/multi.git
cd multi
cmake -B build
cmake --build build
```

### To add to your CMakeLists.txt
``` cmake
add_subdirectory("path/to/multi")
target_link_libraries(${PROJECT_NAME} multi)
```

Added this way, multi leaves your `CMAKE_BUILD_TYPE` alone and skips its tests, benchmarks and examples (turn them on with `MULTI_BUILD_TESTING`, `MULTI_BUILD_BENCHMARK` and `MULTI_BUILD_EXAMPLES`). It builds with its usual warning levels, but a warning is not an error unless you set `-DMULTI_WARNINGS_AS_ERRORS=ON`. Built stand-alone, it treats warnings as errors and, on single-config generators, builds Release when no `CMAKE_BUILD_TYPE` is given.

## Tested Platforms

Continuously built and tested on:
- Linux (GCC 13 & 14, Clang 17 & 18; Debug + Release)
- macOS 15 (AppleClang; Debug + Release)
- Windows (MSVC 2022 & 2025; Debug + Release)
- Linux ThreadSanitizer (Clang 18, `-fsanitize=thread`)

Continuously cross-compiled on (build only — runtime not exercised in CI):
- Android NDK (arm64-v8a, API 21+)
- iOS (arm64, SDK 15+)

## Features
- Simple in-line API
- Will run on local-thread as well as workers
- Single threaded mode
- Only write functions once for single & multi threaded

## Examples

Self-contained example programs live in [examples/](examples/). Each one is
self-validating (prints what it does and exits non-zero on failure), so they
double as a quick smoke test. Build with `-DMULTI_BUILD_EXAMPLES=ON` (default
ON when standalone, OFF when consumed via `add_subdirectory`):

```sh
cmake -B build
cmake --build build
./build/example-hello          # basic start/stop + async
./build/example-parallel_for   # each + range, with and without taskCount
./build/example-fanout         # variadic async + waitAll/waitAny
./build/example-nested         # recursive divide-and-conquer with waitAll
./build/example-recipe         # execution-only DAG with Recipe
```

For deeper API coverage see [test/context.cpp](test/context.cpp).

### Basic Async
``` C++
#include <multi/multi.h>
#include <atomic>
#include <memory>

int main()
{
    // Start the worker pool. Returns true on success; false if the pool is
    // already running (call stop() first to resize it) or a worker thread
    // could not be created. Defaults to hardware_concurrency()-1 workers;
    // pass an explicit count to override.
    multi::start();

    // Fire off a task. async returns a Handle<T> (T is deduced from the
    // functor's return type — void here). Reading a Handle never blocks;
    // you wait on it through the multi::wait* functions.
    std::atomic<int> i(0);
    auto jobHdl = multi::async([&]() { ++i; });

    // Wait for it via multi::waitAll, which participates in work-stealing
    // while it waits, so the calling thread helps drain the pool.
    multi::waitAll(jobHdl);

    // A Handle you don't keep does NOT wait on destruction; the task still
    // runs on the pool and is guaranteed done once stop() returns.
    multi::async([&]() { ++i; });

    // Tasks that return a value: wait for completion, then read the result
    // out with get(&out). get() returns true once the task is complete (and
    // rethrows if the task threw), false if it isn't yet. It never blocks.
    auto answer = multi::async([]() { return 42; });   // Handle<int>
    multi::waitAll(answer);
    int result = 0;
    answer.get(&result);

    // get(&out) copies the result. take(&out) moves it out instead, which is
    // the only way to read a move-only result; the handle is empty afterwards.
    auto owned = multi::async([]() { return std::make_unique<int>(7); });
    multi::waitAll(owned);
    std::unique_ptr<int> ptr;
    owned.take(&ptr);

    // Wait on multiple handles at once. waitAll returns after every handle
    // completes; waitAny returns the index of the first one to complete.
    // Both participate in stealing internally.
    auto h1 = multi::async([]() { return 1; });
    auto h2 = multi::async([]() { return 2.0; });
    multi::waitAll(h1, h2);
    // ... or fanned out from a variadic async:
    auto group = multi::async([]{ return 'a'; }, []{ return 7; });
    multi::waitAll(group);
    std::size_t firstDone = multi::waitAny(group);

    // Generalised primitive for waiting on arbitrary conditions with
    // caller participation in the pool — `waitAll`/`waitAny` are
    // thin wrappers over it.
    std::atomic<int> remaining{N};
    multi::waitUntil([&]{ return remaining.load() == 0; });

    // Wait for all jobs, and close threads. For application shutdown only:
    // never call stop() from within a task, or have a task wait for it.
    multi::stop();
}
```

### Parallel tasks
``` C++
void function()
{
    // Run 2 tasks side by side
    multi::parallel(
        // Task 1
        []()
        {
        },
        // Task 2
        []()
        {
        }
    );
}
```

### Parallel fan-out with per-task results
``` C++
void function()
{
    // Fan out heterogeneous siblings — each functor gets its own
    // Handle<R>, packaged in a tuple. Use when you need per-task
    // results or different return types.
    // Contrast with `parallel(a, b, ...)` which is fire-and-block.
    auto handles = multi::async(
        []() { return 42; },
        []() { return std::string("hello"); },
        []() { return 3.14; });

    // waitAll on the tuple (participates in stealing while waiting), then
    // read each result with get(&out), or take(&out) to move it out. Both
    // return true once complete and rethrow if that task threw.
    multi::waitAll(handles);
    auto& [hInt, hStr, hDbl] = handles;
    int i = 0; std::string s; double d = 0.0;
    hInt.get(&i);
    hStr.get(&s);
    hDbl.get(&d);

    // Sibling exceptions are isolated per-handle (unlike `parallel`
    // which captures only the first across all siblings).
}
```

### Recipe DAG
``` C++
void function()
{
    multi::Recipe recipe;

    auto load = recipe.step([]() {
        // Produce caller-owned data.
    });
    auto left = recipe.step([]() {
        // Runs after load.
    });
    auto right = recipe.step([]() {
        // Also runs after load.
    });
    auto join = recipe.step([]() {
        // Runs after both branches finish successfully.
    });

    recipe.order(load >> left);
    recipe.order(load >> right);
    recipe.order(left >> join);
    recipe.order(right >> join);

    // Launch consumes the recipe and returns a RecipeHandle. The handle
    // observes completion and progress; data movement stays in your own model.
    auto h = multi::async(std::move(recipe));
    multi::waitAll(h);

    // User task exceptions are rethrown here. If a step fails, dependent
    // successors are skipped and progress still reaches completion. Each
    // step's callable, with everything it captured, is destroyed as soon as
    // the step has run or been skipped, even while you keep the handle.
    h.get();
}
```

### Run function on Each item
``` C++
void function()
{
    std::vector<Item> items;

    // Whole container — mirrors `for (auto& item : items)`. With no policy the
    // items are split into a few chunks per thread (multi::Auto); each chunk
    // runs its consecutive items in order on one thread, so items that wait
    // on each other can deadlock and thread_local state is shared within a
    // chunk. Pass multi::PerItem (below) for one task per item.
    multi::each(items, [](Item& item)
    {
        item.setValue();
    });

    // ... or pass an explicit [begin, end) pair
    multi::each(items.begin(), items.end(), [](Item& item)
    {
        item.setValue();
    });

    // The leading argument is a `multi::ChunkPolicy` — how many tasks to split
    // the work into. Four spellings:
    multi::each(32, items, fn);             // exact: 32 tasks (bare int)
    multi::each(multi::Auto, items, fn);    // (workers+1)*CHUNK_FACTOR, clamped (== no policy)
    multi::each(multi::PerItem, items, fn); // one task per item
    multi::each(multi::Serial, items, fn);  // in order, on this thread, no pool
}
```

### Run function on range of numbers with step
``` C++
void function()
{
    std::atomic<int> out(0);

    // Every index in [0, 100) (step defaults to 1), chunked like multi::Auto
    multi::range(0, 100, [&](int idx)
    {
        out += idx;
    });

    // Every second index
    multi::range(0, 100, 2, [&](int idx)
    {
        out += idx;
    });

    // Any arithmetic index type, so a container's size needs no cast. All the
    // arguments share one type: range(0, items.size(), ...) does not compile.
    multi::range(std::size_t{0}, items.size(), [&](std::size_t idx)
    {
        items[idx].setValue();
    });

    // Explicit policy: the leading multi::ChunkPolicy picks how many tasks
    // (exact count, multi::Auto, multi::PerItem, or multi::Serial).
    multi::range(32, 0, 100, 2, [&](int idx)
    {
        out += idx;
    });
    multi::range(multi::Auto, 0, 100, 2, [&](int idx) { out += idx; });
}
```

## Benchmarks

Headline numbers — AMD Ryzen 9 5950X (16 cores / 32 threads), Windows 11, MSVC Release, 20 samples. The pool runs `hardware_concurrency()-1 = 31` workers plus the calling thread; `chunks`-mode uses `(threadCount+1)*CHUNK_FACTOR = 128` chunks (`CHUNK_FACTOR = 4`), the same as `multi::Auto`, which `each` / `range` use when given no policy; `items`-mode passes `multi::PerItem`, one task per item. Times are mean per iteration.

| Workload                      | serial   | items    | chunks   | speedup   |
|-------------------------------|---------:|---------:|---------:|----------:|
| `tiny_tasks` / 1k             |   387 µs |   114 µs |    74 µs | **5.3×**  |
| `tiny_tasks` / 50k            |  19.4 ms |  2.78 ms |   771 µs | **25×**   |
| `nested` (fork-join tree)     |  10.3 ms |    —     |   491 µs | **21×**   |
| `heavy_capture` / 50k         |    —     |  2.09 ms |   173 µs | 12× †     |
| `each_iter` / 50k vec (RA)    |    —     |  2.07 ms |   753 µs | 2.8× †    |
| `each_iter` / 50k map (bidi)  |    —     |  3.14 ms |  2.05 ms | 1.5× †    |
| `empty_tasks` / 1k            |    —     |   118 µs |    15 µs | 7.9× *    |
| `empty_tasks` / 50k           |    —     |  2.68 ms |    65 µs | 41× *     |
| `imbalanced` / 200 (slow)     |   128 ms |  4.79 ms |  4.96 ms | 26×       |
| `mandelbrot` (slow)           |   597 ms |  24.3 ms |  27.2 ms | 22×       |

Per-dispatch latencies (no serial comparison): `async_latency` ≈ **5.5 µs** per serial `async` + `waitAll` round-trip; `parallel_pair` ≈ **1.5 µs** per `parallel(a, b)` call.

\* `empty_tasks` measures raw dispatch overhead — its speedup is overhead-vs-overhead, not work-throughput.

† No serial baseline (these benches contrast the two parallel paths); the speedup is chunked dispatch vs one-task-per-item.

`tiny_tasks` is the most representative CPU-bound microbench: items-mode pays per-task wrapper + push/steal cost on every element, while chunks-mode amortises that to ~`(N_workers+1)·CHUNK_FACTOR` dispatches and approaches the serial-time / N_cores limit. For the irregular workloads (`imbalanced`, `mandelbrot`) items-mode actually edges out chunks — one task per item gives the finest steal granularity. Numbers shift across hardware (especially core count and memory subsystem) — re-run locally before drawing conclusions for your target.

Build and run:
```sh
cmake -B build -DMULTI_BUILD_BENCHMARK=ON
cmake --build build
./build/bench-multi          # all workloads
./build/bench-multi "[fast]" # quick subset: everything except mandelbrot / imbalanced
./build/bench-multi "[slow]" # longer subset: mandelbrot, imbalanced
```

Common options:
```sh
# Fewer samples for a quick pass (default is 100)
./build/bench-multi --benchmark-samples=20

# Save results as XML or JSON for diffing between runs
./build/bench-multi --reporter xml --out before.xml
./build/bench-multi --reporter json --out before.json

# Adjust warmup window (default 200ms)
./build/bench-multi --benchmark-warmup-time=500

# List available test cases
./build/bench-multi --list-tests
```

Workloads:
| Test case | Tag | Measures |
|---|---|---|
| `empty_tasks` | fast | Raw dispatch overhead (≈no work per task); 1k vs 50k tasks |
| `tiny_tasks` | fast | Overhead relative to task duration; 1k vs 50k tasks |
| `heavy_capture` | fast | Chunked-dispatch cost when the user functor's capture exceeds `std::function` SBO |
| `each_iter` | fast | `each` over vector (random-access) vs map (bidirectional); 1k vs 50k items |
| `parallel_pair` | fast | `parallel(a, b)` two-task dispatch on the hot path |
| `nested` | fast | Fork-join tree via `parallel`; includes serial baseline |
| `async_latency` | fast | Serial `async` + `waitAll` round-trip cost |
| `async_fanout` | fast | N concurrent `async` tasks, collected then waited |
| `steal_contention` | fast | Multiple external driver threads issuing parallel work at once |
| `mandelbrot` | slow | Uniform CPU-bound; the "well-behaved" case |
| `imbalanced` | slow | O(i) work per task; measures steal quality |

### Exception handling
Tasks that throw propagate the exception to the caller:
- `multi::async`: the exception is stored on the returned `Handle<T>`. Wait for completion (`multi::waitAll(h)`), then `h.get(&out)` or `h.take(&out)` rethrows it; for a void task (`Handle<void>`), `h.get()` does. A call that rethrows leaves the handle as it was, so a later call rethrows again.
- `multi::parallel` / `each` / `range`: the first exception thrown by any task is rethrown once all tasks have finished. Siblings are not cancelled. For `each` / `range` a task is a chunk of consecutive items, so a throw ends the rest of its chunk: the items after it in that chunk are skipped, while every other chunk still runs. Under the default `multi::Auto` that only matters once there are more items than `(workers+1)*CHUNK_FACTOR`; pass `multi::PerItem` to run each item as its own task, so a throw skips nothing else. Under `multi::Serial` there are no siblings: a throw ends the walk at that item, and later items do not run.

A `Handle` never blocks on destruction and does not throw — dropping one cannot call `std::terminate`. To wait: `Handle::wait()` blocks plainly (no work-stealing), while `multi::waitAll` / `waitAny` / `waitUntil` block *and* help drain the pool. Observe results or exceptions with `Handle::get(&out)` (copies the result; repeatable), `Handle::take(&out)` (moves the result out, required for a move-only type, and leaves the handle empty), or `get()` on a `Handle<void>`. None of them blocks: each returns false if the task has not completed, or if the handle is empty (default-constructed, moved-from or already taken). `get(&out)` on a result type that cannot be copied does not compile, and the error points at `take(&out)`.

Inside a task, wait on work it launched with `multi::waitAll(h)`, not `h.wait()`: the waiting thread can then run that work itself. A plain `wait()` there needs another thread to pick the work up, and deadlocks if none does — as can happen with a single worker, or when every worker is blocked the same way.

While there is nothing to steal, `waitAll` / `waitAny` / `waitUntil` and the waits inside `parallel` / `each` / `range` spin for the first 20 ms and then sleep between checks, 50 µs doubling to 1 ms. A long wait therefore uses little CPU, but may notice completion up to about 1 ms late (about 1.5 ms on Windows, or a whole ~15.6 ms timer tick on Windows before 10 1803). Shorter waits never sleep.
