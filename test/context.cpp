/*
 *  Created by LuckyNeko on 17/05/2020.
 *  Copyright 2020 LuckyNeko
 *
 *  Distributed under the MIT Software License
 *  (See accompanying file LICENSE.md)
 */

#include <algorithm>
#include <atomic>
#include <catch2/catch_all.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <multi/context.h>
#include <multi/details/platform.h>
#include <mutex>
#include <numeric>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "support.h"

namespace
{
	constexpr std::size_t DATA_SET_MAX_SIZE = 32;

	// Long enough to take a waiter well past details::WAIT_SPIN_TIME, into its
	// sleeping phase (see the long-wait cases below).
	constexpr auto LONG_TASK = std::chrono::milliseconds(300);

	// Block, without stealing, until another thread's stop() has closed context.
	// From then on a task runs inline, so a probe that ran on this thread says so.
	// One that came too early stays queued and may outlive this call, and a full
	// deque would run one inline too, so they come ever further apart.
	void awaitClosed(multi::Context& context)
	{
		const auto ranOn = std::make_shared<std::atomic<std::thread::id>>();
		for (int probes = 1;; ++probes)
		{
			context.async([ranOn]()
						  { ranOn->store(std::this_thread::get_id()); });
			if (ranOn->load() == std::this_thread::get_id())
				return;
			std::this_thread::sleep_for(std::chrono::milliseconds(probes));
		}
	}

	// Whether context.stop() returns in time. If it does not, its thread is left
	// behind, keeping owner (which holds context, and whatever the stuck tasks
	// use) alive, so the case fails an assertion instead of hanging the suite.
	bool stopReturns(std::shared_ptr<void> owner, multi::Context& context)
	{
		const auto stopped = std::make_shared<std::atomic<bool>>(false);
		std::thread stopper([owner = std::move(owner), stopped, &context]()
							{
			context.stop();
			stopped->store(true); });
		const bool inTime = support::waitFor([&stopped]()
											 { return stopped->load(); },
											 std::chrono::seconds(10));
		if (inTime)
			stopper.join();
		else
			stopper.detach();
		return inTime;
	}
} // namespace

// ---------------------------------------------------------------------------
// Context API behaviour — one TEST_CASE per dispatch shape. Thread counts are
// parameterised via GENERATE so each row is independently runnable from the
// test explorer and counts == 0 (single-threaded inline mode) is exercised
// alongside multi-worker counts.
// ---------------------------------------------------------------------------

TEST_CASE("Context: async wait observes side effects")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	std::atomic<int> a(0);
	auto hdl = context.async([&]()
							 {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
		++a; });
	if (context.threadCount() > 0)
		CHECK(a == 0);
	context.waitAll(hdl);
	CHECK(a == 1);

	// A completed handle still holds its (now-ready) state.
	CHECK(hdl.valid() == true);
	CHECK(hdl.complete() == true);

	context.stop();
}

TEST_CASE("Context: waitAll avoids self-deadlock with 1 worker")
{
	// With threadCount==1 the sole worker is the one running the outer task.
	// The inner async submits a task that only the sole worker could run —
	// but that worker is itself the one waiting on the inner Handle. waitAll
	// lets the waiting thread drain pending work first instead of deadlocking.
	multi::Context context;
	context.start(1);

	std::atomic<int> counter(0);
	auto outer = context.async([&]()
							   {
		auto inner = context.async([&]() { counter++; });
		context.waitAll(inner);  // explicit participation
		counter++; });
	// Main thread isn't a worker; waitAll lets it participate in stealing so
	// the sole worker isn't the only thread that can make progress.
	context.waitAll(outer);

	CHECK(counter == 2);
	context.stop();
}

TEST_CASE("Context: async rethrows task exception and pool survives")
{
	multi::Context context;
	context.start(2);

	auto thrower = context.async([]() -> int
								 { throw std::runtime_error("boom"); });
	context.waitAll(thrower);
	int v = 0;
	CHECK_THROWS_AS(thrower.get(&v), std::runtime_error);

	// Pool still accepts new work after a throwing task.
	std::atomic<int> x(0);
	context.waitAll(context.async([&]()
								  { x = 42; }));
	CHECK(x == 42);

	context.stop();
}

TEST_CASE("Context: parallel runs siblings")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	// Each sibling contributes a distinct addend so the result is independent
	// of the order in which the two tasks run. Don't reintroduce an
	// order-dependent read-modify-write (e.g. a = a * 2) gated on a sleep --
	// that races the sibling's increment and fails intermittently under CI load.
	std::atomic<int> a(2);
	context.parallel([&]()
					 { a += 1; },
					 [&]()
					 {
						 std::this_thread::sleep_for(std::chrono::milliseconds(1));
						 a += 3;
					 });
	CHECK(a == 6);

	context.stop();
}

TEST_CASE("Context: parallel accepts lvalue functors without extra top-level copies")
{
	multi::Context context;
	context.start(2);

	// Counts copies at the parallel() entry boundary. Before the forwarding
	// fix, by-value TASKS... parameters forced an eager copy of each lvalue
	// task; now arguments bind to forwarding references, so lvalues flow
	// through as references until std::function ingests them.
	struct CopyCounter
	{
		static std::atomic<int>& copies()
		{
			static std::atomic<int> n{0};
			return n;
		}
		std::atomic<int>* counter;
		CopyCounter(std::atomic<int>* c)
			: counter(c)
		{
		}
		CopyCounter(const CopyCounter& o)
			: counter(o.counter)
		{
			copies()++;
		}
		CopyCounter(CopyCounter&&) = default;
		CopyCounter& operator=(const CopyCounter&) = default;
		CopyCounter& operator=(CopyCounter&&) = default;
		void operator()() const { (*counter)++; }
	};

	std::atomic<int> counter(0);
	CopyCounter a(&counter), b(&counter);
	int before = CopyCounter::copies().load();
	context.parallel(a, b);
	int after = CopyCounter::copies().load();

	CHECK(counter == 2);
	// std::function's type-erased storage copies once per task; anything
	// more means parallel() itself re-copied the functor at its boundary.
	CHECK((after - before) <= 2);

	context.stop();
}

TEST_CASE("Context: parallel rethrows first exception and runs siblings")
{
	multi::Context context;
	context.start(2);

	std::atomic<int> otherRan(0);
	CHECK_THROWS_AS(
		context.parallel(
			multi::details::Task([]()
								 { throw std::runtime_error("boom"); }),
			multi::details::Task([&]()
								 { otherRan++; })),
		std::runtime_error);
	CHECK(otherRan == 1);

	context.stop();
}

// ---------------------------------------------------------------------------
// Long waits. A waiter with nothing to steal spins for a bounded phase and then
// backs off to sleeping between steal attempts (details::WAIT_SPIN_TIME). These
// waits run well past that phase; they check results and stealing, not timing.
// ---------------------------------------------------------------------------

TEST_CASE("Context: waitAll and waitUntil return the result of a long task")
{
	multi::Context context;
	context.start(2);

	std::atomic<bool> valueStarted(false);
	auto value = context.async([&]()
							   {
		valueStarted.store(true, std::memory_order_release);
		std::this_thread::sleep_for(LONG_TASK);
		return 42; });
	support::awaitFlag(valueStarted);
	context.waitAll(value);
	int v = 0;
	REQUIRE(value.get(&v));
	CHECK(v == 42);

	int payload = 0;
	std::atomic<bool> setterStarted(false), ready(false);
	auto setter = context.async([&]()
								{
		setterStarted.store(true, std::memory_order_release);
		std::this_thread::sleep_for(LONG_TASK);
		payload = 7;
		ready.store(true, std::memory_order_release); });
	support::awaitFlag(setterStarted);
	context.waitUntil([&]()
					  { return ready.load(std::memory_order_acquire); });
	CHECK(payload == 7);
	context.waitAll(setter);

	context.stop();
}

TEST_CASE("Context: parallel returns once a long sibling finishes")
{
	multi::Context context;
	context.start(2);

	std::atomic<int> ran(0);
	std::atomic<bool> slowStarted(false);
	const auto slow = [&]()
	{
		slowStarted.store(true, std::memory_order_release);
		std::this_thread::sleep_for(LONG_TASK);
		ran += 1;
	};

	// Two tasks take runQueueJob's count == 2 path: task 0 goes to a worker and
	// task 1 runs on the caller, which here holds on until a worker has task 0,
	// so the caller is left waiting on it.
	context.parallel(slow, [&]()
					 {
		support::awaitFlag(slowStarted);
		ran += 10; });
	CHECK(ran == 11);

	// More than two take the batch path.
	ran = 0;
	const auto fast = [&]()
	{ ran += 10; };
	context.parallel(slow, fast, fast, fast);
	CHECK(ran == 31);

	context.stop();
}

TEST_CASE("Context: a long wait still steals work that turns up late")
{
	// The sole worker stays busy past the spin phase, so by the time it queues the
	// inner task the caller has backed off to sleeping. Only the caller can run
	// it: the worker just polls inner.complete(), which never steals.
	multi::Context context;
	context.start(1);

	const std::thread::id caller = std::this_thread::get_id();
	std::atomic<bool> outerStarted(false);
	auto outer = context.async([&]()
							   {
		outerStarted.store(true, std::memory_order_release);
		std::this_thread::sleep_for(LONG_TASK);
		auto inner = context.async([]()
								   { return std::this_thread::get_id(); });
		// Bounded, so a waiter that stopped stealing fails the check below
		// instead of hanging the suite.
		support::waitFor([&inner]()
						 { return inner.complete(); },
						 std::chrono::seconds(10));
		std::thread::id ranOn;
		return inner.get(&ranOn) ? ranOn : std::thread::id(); });
	support::awaitFlag(outerStarted);
	context.waitAll(outer);

	std::thread::id innerRanOn;
	REQUIRE(outer.get(&innerRanOn));
	CHECK(innerRanOn == caller);

	context.stop();
}

TEST_CASE("Context: a long wait stops spinning")
{
	if (multi::details::threadCpuTime().count() < 0)
		SKIP("no per-thread CPU clock on this platform");

	multi::Context context;
	context.start(2);

	std::atomic<bool> started(false);
	auto hdl = context.async([&]()
							 {
		started.store(true, std::memory_order_release);
		std::this_thread::sleep_for(LONG_TASK); });
	support::awaitFlag(started);
	const auto wallStart = std::chrono::steady_clock::now();
	const auto cpuStart = multi::details::threadCpuTime();
	context.waitAll(hdl);
	const auto cpu = multi::details::threadCpuTime() - cpuStart;
	const auto wall = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - wallStart);

	// Spinning through the whole wait costs about as much CPU as wall time; backing
	// off costs about the spin phase. Half is far from both, so load and
	// sanitizers do not move the result across it.
	CAPTURE(cpu.count(), wall.count());
	CHECK(cpu < wall / 2);

	context.stop();
}

// ---------------------------------------------------------------------------
// Stopping under a wait: stop() closes the pool to new work and then joins, while
// a task on a worker may still be waiting for work it dispatched before that.
// ---------------------------------------------------------------------------

TEST_CASE("Context: stop lets a running task finish the work it dispatched")
{
	const auto [shape, items] = GENERATE(table<std::string, int>({{"range", 4}, {"parallel", 2}, {"waitAll", 3}}));
	CAPTURE(shape);

	// Shared with the threads rather than on this frame: if stop() never returns,
	// they outlive the case, which then fails and leaves them behind.
	struct State
	{
		multi::Context context;
		std::atomic<bool> dispatched{false};
		std::atomic<int> ran{0};
		std::atomic<bool> stopped{false};
	};
	const auto state = std::make_shared<State>();
	state->context.start(1);

	// Whichever item the only worker runs first holds it until stop() has closed
	// the pool, when async() runs inline and so is complete at once. The other
	// items are queued by then, and only the waiting worker can run them. Each
	// probe that comes too early stays queued, and a full deque would run one
	// inline as well, so they come ever further apart.
	const auto item = [s = state.get()]()
	{
		if (!s->dispatched.exchange(true))
		{
			for (int probes = 1; !s->context.async([]() {}).complete(); ++probes)
				std::this_thread::sleep_for(std::chrono::milliseconds(probes));
		}
		s->ran.fetch_add(1);
	};
	state->context.async([s = state.get(), item, shape = shape]()
						 {
		if (shape == "range")
			s->context.range(multi::PerItem, 0, 4, 1, [&item](int)
							 { item(); });
		else if (shape == "parallel") // two tasks: one queued, one run at once
			s->context.parallel(item, item);
		else
		{
			const auto handles = s->context.async(item, item, item);
			s->context.waitAll(handles);
		} });

	support::awaitFlag(state->dispatched);
	std::thread stopper([state]()
						{
		state->context.stop();
		state->stopped = true; });
	const bool stopped = support::waitFor([&state]()
										  { return state->stopped.load(); },
										  std::chrono::seconds(10));
	if (stopped)
		stopper.join();
	else
		stopper.detach();

	REQUIRE(stopped);
	CHECK(state->ran.load() == items);
}

// In the next three the work that stop() depends on is left to a thread that
// stop() does not itself wait for.

TEST_CASE("Context: stop returns when a task blocks on an outside thread inside range")
{
	struct State
	{
		multi::Context context;
		std::atomic<bool> dispatched{false};
		std::atomic<int> ran{0};
	};
	const auto state = std::make_shared<State>();
	state->context.start(1);

	// The only worker sits in join, so the outside thread runs every item. The
	// first holds it until the pool has closed, with the other three queued.
	state->context.async([s = state.get()]()
						 {
		std::thread outside([s]()
							{ s->context.range(multi::PerItem, 0, 4, 1, [s](int)
											   {
				if (!s->dispatched.exchange(true))
					awaitClosed(s->context);
				s->ran.fetch_add(1); }); });
		outside.join(); });

	support::awaitFlag(state->dispatched);
	REQUIRE(stopReturns(state, state->context));
	CHECK(state->ran.load() == 4);
}

TEST_CASE("Context: stop returns when a task waits on another pool's task inside range")
{
	struct State
	{
		multi::Context context;
		multi::Context other;
		std::atomic<bool> otherRunning{false};
		std::atomic<bool> dispatched{false};
		std::atomic<int> ran{0};
	};
	const auto state = std::make_shared<State>();
	state->context.start(1);
	state->other.start(1);

	// context's worker waits in other, so other's worker runs every item of the
	// range in context. The first holds it until context has closed.
	state->context.async([s = state.get()]()
						 {
		const auto handle = s->other.async([s]()
										   {
			s->otherRunning = true;
			s->context.range(multi::PerItem, 0, 4, 1, [s](int)
							 {
				if (!s->dispatched.exchange(true))
					awaitClosed(s->context);
				s->ran.fetch_add(1); }); });
		// Not before other's worker has it: this one could steal it.
		support::awaitFlag(s->otherRunning);
		s->other.waitAll(handle); });

	support::awaitFlag(state->dispatched);
	REQUIRE(stopReturns(state, state->context));
	CHECK(state->ran.load() == 4);
	REQUIRE(stopReturns(state, state->other));
}

TEST_CASE("Context: stop returns when a plain wait counts on an outside thread to steal")
{
	struct State
	{
		multi::Context context;
		std::atomic<bool> outerRunning{false};
		std::atomic<bool> outsideHeld{false};
		std::atomic<bool> dispatched{false};
		std::atomic<bool> nestedRan{false};
		std::atomic<bool> outerDone{false};
	};
	const auto state = std::make_shared<State>();
	state->context.start(1);

	// The outside thread takes the first task, as the only worker never looks for
	// one, and is held in it until the pool has closed. By then the nested task is
	// queued, and the outside thread's next steal is all that can run it.
	state->context.async([s = state.get()]()
						 {
		s->outerRunning = true;
		s->context.async([s]()
						 {
			s->outsideHeld = true;
			awaitClosed(s->context); });
		support::awaitFlag(s->outsideHeld);
		const auto nested = s->context.async([s]()
											 { s->nestedRan = true; });
		s->dispatched = true;
		nested.wait();
		s->outerDone = true; });

	support::awaitFlag(state->outerRunning); // on the worker, not stolen
	std::thread outside([state]()
						{ state->context.waitUntil([&state]()
												   { return state->outerDone.load(); }); });
	support::awaitFlag(state->dispatched);
	const bool stopped = stopReturns(state, state->context);
	if (stopped)
		outside.join();
	else
		outside.detach();
	REQUIRE(stopped);
	CHECK(state->nestedRan.load());
}

TEST_CASE("Context: stop waits for a task an outside thread has stolen")
{
	struct State
	{
		multi::Context context;
		std::atomic<bool> workerHeld{false};
		std::atomic<bool> stolen{false};
		std::atomic<bool> release{false};
		std::atomic<bool> finished{false};
		std::atomic<bool> stopped{false};
		std::atomic<bool> finishedFirst{false};
	};
	const auto state = std::make_shared<State>();
	state->context.start(1);

	// Hold the only worker until the outside thread has the task, and no longer,
	// so that the thief is all there is for stop() to wait for.
	state->context.async([s = state.get()]()
						 {
		s->workerHeld = true;
		support::awaitFlag(s->stolen); });
	support::awaitFlag(state->workerHeld);
	state->context.async([s = state.get()]()
						 {
		s->stolen = true;
		support::awaitFlag(s->release);
		s->finished = true; });
	std::thread outside([state]()
						{ state->context.waitUntil([&state]()
												   { return state->finished.load(); }); });
	support::awaitFlag(state->stolen);

	std::thread stopper([state]()
						{
		state->context.stop();
		state->finishedFirst = state->finished.load();
		state->stopped = true; });
	awaitClosed(state->context);
	const auto stopped = [&state]()
	{ return state->stopped.load(); };
	const bool outlasted = support::waitFor(stopped, std::chrono::milliseconds(200));
	state->release = true;
	const bool returned = support::waitFor(stopped, std::chrono::seconds(10));
	outside.join();
	if (returned)
		stopper.join();
	else
		stopper.detach();

	CHECK_FALSE(outlasted);
	REQUIRE(returned);
	CHECK(state->finishedFirst.load());
}

TEST_CASE("Context: each over vector")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	std::vector<int> inVec;
	int inVecSum = 0;
	for (std::size_t i = 0; i < DATA_SET_MAX_SIZE; ++i)
	{
		std::vector<int> tmpVec = inVec;
		context.each(tmpVec.begin(), tmpVec.end(), [](int& v)
					 { v += 1; });

		std::atomic<int> a(0);
		context.each(tmpVec.begin(), tmpVec.end(), [&](int v)
					 { a += v; });
		CHECK(a == inVecSum + static_cast<int>(i));

		inVec.push_back(static_cast<int>(i));
		inVecSum += static_cast<int>(i);
	}

	context.stop();
}

TEST_CASE("Context: each over map")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	std::map<int, int> inMap;
	int inMapSum = 0;
	for (std::size_t i = 0; i < DATA_SET_MAX_SIZE; ++i)
	{
		std::map<int, int> tmpMap = inMap;
		context.each(tmpMap.begin(), tmpMap.end(),
					 [](std::pair<const int, int>& p)
					 { p.second += 1; });

		std::atomic<int> a(0);
		context.each(tmpMap.begin(), tmpMap.end(),
					 [&](const std::pair<const int, int>& p)
					 { a += p.second; });
		CHECK(a == inMapSum + static_cast<int>(i));

		inMap[static_cast<int>(i)] = static_cast<int>(i);
		inMapSum += static_cast<int>(i);
	}

	context.stop();
}

TEST_CASE("Context: each with taskCount over vector")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	auto taskCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	std::vector<int> inVec;
	int inVecSum = 0;
	for (std::size_t i = 0; i < DATA_SET_MAX_SIZE; ++i)
	{
		std::vector<int> tmpVec = inVec;
		context.each(taskCount, tmpVec.begin(), tmpVec.end(), [](int& v)
					 { v += 1; });

		std::atomic<int> a(0);
		context.each(taskCount, tmpVec.begin(), tmpVec.end(), [&](int v)
					 { a += v; });
		CHECK(a == inVecSum + static_cast<int>(i));

		inVec.push_back(static_cast<int>(i));
		inVecSum += static_cast<int>(i);
	}

	context.stop();
}

TEST_CASE("Context: each with taskCount over map")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	auto taskCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	std::map<int, int> inMap;
	int inMapSum = 0;
	for (std::size_t i = 0; i < DATA_SET_MAX_SIZE; ++i)
	{
		std::map<int, int> tmpMap = inMap;
		context.each(taskCount, tmpMap.begin(), tmpMap.end(),
					 [](std::pair<const int, int>& p)
					 { p.second += 1; });

		std::atomic<int> a(0);
		context.each(taskCount, tmpMap.begin(), tmpMap.end(),
					 [&](const std::pair<const int, int>& p)
					 { a += p.second; });
		CHECK(a == inMapSum + static_cast<int>(i));

		inMap[static_cast<int>(i)] = static_cast<int>(i);
		inMapSum += static_cast<int>(i);
	}

	context.stop();
}

TEST_CASE("Context: each/range ChunkPolicy policies on a local pool")
{
	// Auto resolves against THIS context's worker count, not the global one.
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	auto policy = GENERATE(multi::Auto, multi::PerItem);
	multi::Context context;
	context.start(threadCount);

	std::vector<int> v(50);
	int expected = 0;
	for (int i = 0; i < 50; ++i)
	{
		v[static_cast<std::size_t>(i)] = i;
		expected += i;
	}

	std::atomic<int> eachSum(0);
	context.each(policy, v, [&](int x)
				 { eachSum += x; });
	CHECK(eachSum == expected);

	std::atomic<int> rangeSum(0);
	context.range(policy, 0, 50, 1, [&](int i)
				  { rangeSum += i; });
	CHECK(rangeSum == expected);

	context.stop();
}

// ---------------------------------------------------------------------------
// The policy-less each() / range() overloads chunk like multi::Auto.
// ---------------------------------------------------------------------------

TEST_CASE("Context: policy-less each and range chunk like Auto")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	// A throw ends the rest of its chunk, so a throw at item 0 skips exactly the
	// rest of chunk 0, and how many that is follows from the chunk count. One
	// task per item would skip nothing.
	constexpr int total = 1000;
	const std::size_t chunks = multi::Auto.resolve(total, context.threadCount());
	const int firstChunk = static_cast<int>(total / chunks + (total % chunks != 0 ? 1 : 0));
	REQUIRE(firstChunk > 1);

	std::vector<int> expected{0};
	for (int i = firstChunk; i < total; ++i)
		expected.push_back(i);

	const auto visitedWhenItemZeroThrows = [](const auto& dispatch)
	{
		std::mutex mutex;
		std::vector<int> seen;
		CHECK_THROWS_AS(dispatch([&](int i)
								 {
				{
					const std::lock_guard<std::mutex> lock(mutex);
					seen.push_back(i);
				}
				if (i == 0)
					throw std::runtime_error("item 0"); }),
						std::runtime_error);
		std::sort(seen.begin(), seen.end());
		return seen;
	};

	std::vector<int> items(total);
	std::iota(items.begin(), items.end(), 0);
	const std::list<int> listed(items.begin(), items.end());

	CHECK(visitedWhenItemZeroThrows([&](const auto& f)
									{ context.range(0, total, f); }) == expected);
	CHECK(visitedWhenItemZeroThrows([&](const auto& f)
									{ context.range(0, total, 1, f); }) == expected);
	CHECK(visitedWhenItemZeroThrows([&](const auto& f)
									{ context.each(items.begin(), items.end(), f); }) == expected);
	CHECK(visitedWhenItemZeroThrows([&](const auto& f)
									{ context.each(items, f); }) == expected);
	CHECK(visitedWhenItemZeroThrows([&](const auto& f)
									{ context.each(listed, f); }) == expected);

	context.stop();
}

TEST_CASE("Context: policy-less each and range visit every item exactly once")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	constexpr int total = 10000;
	std::vector<std::atomic<int>> hits(total);
	const auto countOnce = [&](const auto& dispatch)
	{
		for (auto& h : hits)
			h.store(0);
		dispatch([&](int i)
				 { hits[static_cast<std::size_t>(i)].fetch_add(1); });
		return std::all_of(hits.begin(), hits.end(), [](const std::atomic<int>& h)
						   { return h.load() == 1; });
	};

	std::vector<int> items(total);
	std::iota(items.begin(), items.end(), 0);
	const std::list<int> listed(items.begin(), items.end());

	CHECK(countOnce([&](const auto& f)
					{ context.range(0, total, f); }));
	CHECK(countOnce([&](const auto& f)
					{ context.range(0, total, 1, f); }));
	CHECK(countOnce([&](const auto& f)
					{ context.each(items.begin(), items.end(), f); }));
	CHECK(countOnce([&](const auto& f)
					{ context.each(items, f); }));
	CHECK(countOnce([&](const auto& f)
					{ context.each(listed, f); }));

	// A stepped range visits every step-th index once and nothing in between.
	for (auto& h : hits)
		h.store(0);
	context.range(0, total, 3, [&](int i)
				  { hits[static_cast<std::size_t>(i)].fetch_add(1); });
	bool steppedOnce = true;
	for (int i = 0; i < total; ++i)
		steppedOnce = steppedOnce && hits[static_cast<std::size_t>(i)].load() == (i % 3 == 0 ? 1 : 0);
	CHECK(steppedOnce);

	context.stop();
}

TEST_CASE("Context: policy-less each and range on an inactive context run in order on the caller")
{
	// Never started: Auto still splits into chunks, and every one runs inline in
	// turn. The recording is a plain vector, so TSAN would see a stray thread.
	multi::Context context;

	const std::thread::id caller = std::this_thread::get_id();
	std::vector<int> seen;
	bool onCaller = true;
	const auto record = [&](int i)
	{
		seen.push_back(i);
		onCaller = onCaller && std::this_thread::get_id() == caller;
	};

	std::vector<int> items(1000);
	std::iota(items.begin(), items.end(), 0);

	context.range(0, 1000, record);
	CHECK(seen == items);
	seen.clear();
	context.each(items.begin(), items.end(), record);
	CHECK(seen == items);
	seen.clear();
	context.each(std::list<int>(items.begin(), items.end()), record);
	CHECK(seen == items);
	seen.clear();

	context.range(0, 1000, 3, record);
	std::vector<int> stepped;
	for (int i = 0; i < 1000; i += 3)
		stepped.push_back(i);
	CHECK(seen == stepped);
	CHECK(onCaller);
}

TEST_CASE("Context: range int")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	for (int begin = 0; begin < static_cast<int>(DATA_SET_MAX_SIZE); ++begin)
	{
		for (int end = 0; end < static_cast<int>(DATA_SET_MAX_SIZE); ++end)
		{
			for (int step = 1; step < static_cast<int>(DATA_SET_MAX_SIZE); ++step)
			{
				std::atomic<int> a(0);
				context.range(begin, end, step, [&](int /*i*/)
							  { a += 1; });

				const int totalRange = std::max(0, (end - begin));
				const int expected = (totalRange / step) + ((totalRange % step > 0) ? 1 : 0);
				CHECK(a == expected);
			}
		}
	}

	context.stop();
}

TEST_CASE("Context: range float")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	const float scale = 0.1f;
	for (float begin = 0; begin < scale * DATA_SET_MAX_SIZE; begin += scale)
	{
		for (float end = 0; end < scale * DATA_SET_MAX_SIZE; end += scale)
		{
			for (float step = scale; step < scale * DATA_SET_MAX_SIZE; step += scale)
			{
				std::atomic<int> a(0);
				context.range(begin, end, step, [&](float /*i*/)
							  { a += 1; });

				int expected = 0;
				for (float i = begin; i < end; i += step)
					++expected;

				CHECK(a == expected);
			}
		}
	}

	context.stop();
}

TEST_CASE("Context: range with taskCount")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	auto taskCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	for (int begin = 0; begin < static_cast<int>(DATA_SET_MAX_SIZE); ++begin)
	{
		for (int end = 0; end < static_cast<int>(DATA_SET_MAX_SIZE); ++end)
		{
			for (int step = 1; step < static_cast<int>(DATA_SET_MAX_SIZE); ++step)
			{
				std::atomic<int> a(0);
				context.range(taskCount, begin, end, step, [&](int /*i*/)
							  { a += 1; });

				const int totalRange = std::max(0, (end - begin));
				const int expected = (totalRange / step) + ((totalRange % step > 0) ? 1 : 0);
				CHECK(a == expected);
			}
		}
	}

	context.stop();
}

TEST_CASE("Context: range step-less overload defaults step to 1")
{
	multi::Context context;
	context.start(2);

	std::atomic<int> sum(0);
	context.range(0, 10, [&](int i)
				  { sum += i; });
	CHECK(sum == 45);

	context.stop();
}

TEST_CASE("Context: range over one float chunk visits exactly its count")
{
	// One chunk is where stepping by addition drifts furthest from the
	// multiplied bound: 0 to 24*0.1f by 0.1f is 25 indices, not 26.
	multi::Context context;
	context.start(2);

	const float step = 0.1f;
	for (int n = 1; n < 256; ++n)
	{
		const float end = static_cast<float>(n) * step;

		int expected = 0;
		for (float i = 0.f; i < end; i += step)
			++expected;

		int visited = 0;
		context.range(std::size_t(1), 0.f, end, step, [&](float /*i*/)
					  { ++visited; });
		CHECK(visited == expected);
	}

	context.stop();
}

TEST_CASE("Context: chunked float range hands out the same values as per-item")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	const auto valuesOf = [&](multi::ChunkPolicy policy)
	{
		std::mutex mutex;
		std::vector<float> values;
		context.range(policy, 0.f, 25.6f, 0.1f, [&](float v)
					  {
			const std::lock_guard<std::mutex> lock(mutex);
			values.push_back(v); });
		std::sort(values.begin(), values.end());
		return values;
	};

	const std::vector<float> perItem = valuesOf(multi::PerItem);
	CHECK(valuesOf(1) == perItem);
	CHECK(valuesOf(7) == perItem);
	CHECK(valuesOf(multi::Auto) == perItem);

	context.stop();
}

TEST_CASE("Context: range near the top of a signed type stays in bounds")
{
	// Stepping past the last index would overflow here, which is undefined.
	multi::Context context;
	context.start(2);

	const int top = std::numeric_limits<int>::max();
	std::vector<int> seen;
	context.range(std::size_t(1), top - 5, top, 3, [&](int i)
				  { seen.push_back(i); });
	CHECK(seen == std::vector<int>{top - 5, top - 2});

	context.stop();
}

// ---------------------------------------------------------------------------
// Unsigned indices. The narrow types are the interesting ones: they promote
// through the index arithmetic, and their top is reachable in a test.
// ---------------------------------------------------------------------------

TEMPLATE_TEST_CASE("Context: range unsigned", "", std::uint8_t, std::uint16_t, unsigned, std::size_t)
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	for (TestType begin = 0; begin < static_cast<TestType>(DATA_SET_MAX_SIZE); ++begin)
	{
		for (TestType end = 0; end < static_cast<TestType>(DATA_SET_MAX_SIZE); ++end)
		{
			for (TestType step = 1; step < static_cast<TestType>(DATA_SET_MAX_SIZE); ++step)
			{
				std::atomic<int> a(0);
				context.range(begin, end, step, [&](TestType /*i*/)
							  { a += 1; });

				const int totalRange = std::max(0, static_cast<int>(end) - static_cast<int>(begin));
				const int s = static_cast<int>(step);
				const int expected = (totalRange / s) + ((totalRange % s > 0) ? 1 : 0);
				CHECK(a == expected);
			}
		}
	}

	context.stop();
}

TEMPLATE_TEST_CASE("Context: range unsigned with a ChunkPolicy", "", std::uint8_t, std::uint16_t, unsigned, std::size_t)
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	auto policy = GENERATE(multi::ChunkPolicy(0), multi::ChunkPolicy(1), multi::ChunkPolicy(2), multi::ChunkPolicy(4),
						   multi::Auto, multi::PerItem, multi::Serial);
	multi::Context context;
	context.start(threadCount);

	for (TestType begin = 0; begin < static_cast<TestType>(DATA_SET_MAX_SIZE); ++begin)
	{
		for (TestType end = 0; end < static_cast<TestType>(DATA_SET_MAX_SIZE); ++end)
		{
			for (TestType step = 1; step < static_cast<TestType>(DATA_SET_MAX_SIZE); ++step)
			{
				std::atomic<int> a(0);
				context.range(policy, begin, end, step, [&](TestType /*i*/)
							  { a += 1; });

				const int totalRange = std::max(0, static_cast<int>(end) - static_cast<int>(begin));
				const int s = static_cast<int>(step);
				const int expected = (totalRange / s) + ((totalRange % s > 0) ? 1 : 0);
				CHECK(a == expected);
			}
		}
	}

	context.stop();
}

TEST_CASE("Context: range stays in bounds at the top of an unsigned type")
{
	// One chunk over the lot is where stepping by addition would wrap: the index
	// after the last one does not fit, and a wrapped end visits nothing at all.
	auto policy = GENERATE(multi::ChunkPolicy(1), multi::ChunkPolicy(2), multi::Auto, multi::PerItem, multi::Serial);
	multi::Context context;
	context.start(2);

	const auto visited = [&](auto begin, auto end, auto step)
	{
		using IDX = decltype(begin);
		std::mutex mutex;
		std::vector<IDX> seen;
		context.range(policy, begin, end, step, [&](IDX i)
					  {
			const std::lock_guard<std::mutex> lock(mutex);
			seen.push_back(i); });
		std::sort(seen.begin(), seen.end());
		return seen;
	};

	using U8 = std::uint8_t;
	CHECK(visited(U8{250}, U8{255}, U8{3}) == std::vector<U8>{250, 253});
	CHECK(visited(U8{0}, U8{255}, U8{254}) == std::vector<U8>{0, 254});
	CHECK(visited(U8{250}, U8{255}, U8{200}) == std::vector<U8>{250});
	CHECK(visited(U8{0}, U8{255}, U8{1}).size() == 255);

	// span + step - 1 wraps on the first of these; a round-up written that way counts 0.
	const std::size_t top = std::numeric_limits<std::size_t>::max();
	CHECK(visited(std::size_t{0}, top, top - 1) == std::vector<std::size_t>{0, top - 1});
	CHECK(visited(top - 4, top, std::size_t{3}) == std::vector<std::size_t>{top - 4, top - 1});

	context.stop();
}

TEMPLATE_TEST_CASE("Context: range wider than a signed type's maximum", "", std::int8_t, std::int16_t, int, long long)
{
	// From the type's min to its max: end - begin does not fit the type, and nor
	// does k * step for the upper half. A step of 2^(bits-4) keeps it to 16
	// indices. int8_t and int16_t promote to int, so only int and long long
	// overflowed before; under UBSan that is a report, elsewhere a wrong count.
	auto policy = GENERATE(multi::ChunkPolicy(1), multi::ChunkPolicy(4), multi::Auto, multi::PerItem, multi::Serial);
	multi::Context context;
	context.start(2);

	using Limits = std::numeric_limits<TestType>;
	const TestType step = static_cast<TestType>(TestType(1) << (Limits::digits - 3));

	std::vector<TestType> expected{Limits::min()};
	while (expected.size() < 16)
		expected.push_back(static_cast<TestType>(expected.back() + step));
	REQUIRE(expected.back() > Limits::max() - step); // the 17th would pass the end

	std::mutex mutex;
	std::vector<TestType> seen;
	context.range(policy, Limits::min(), Limits::max(), step, [&](TestType i)
				  {
		const std::lock_guard<std::mutex> lock(mutex);
		seen.push_back(i); });
	std::sort(seen.begin(), seen.end());
	CHECK(seen == expected);

	context.stop();
}

// ---------------------------------------------------------------------------
// multi::Serial — every item in order, on the calling thread. These run on a
// started pool, where order is a claim and not a given. The recordings are
// plain vectors on purpose: a stray worker would race on them, and TSAN reports
// that even if the order happens to come out right.
// ---------------------------------------------------------------------------

TEST_CASE("Context: range Serial visits every index in order on the caller")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	auto step = GENERATE(1, 2, 3);
	multi::Context context;
	context.start(threadCount);

	const std::thread::id caller = std::this_thread::get_id();
	std::vector<int> seen;
	bool onCaller = true;
	context.range(multi::Serial, 0, 1000, step, [&](int i)
				  {
		seen.push_back(i);
		onCaller = onCaller && std::this_thread::get_id() == caller; });

	std::vector<int> expected;
	for (int i = 0; i < 1000; i += step)
		expected.push_back(i);
	CHECK(seen == expected);
	CHECK(onCaller);

	context.stop();
}

TEST_CASE("Context: each Serial visits every item in order on the caller")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	const auto visitOrder = [&](const auto& items)
	{
		const std::thread::id caller = std::this_thread::get_id();
		std::vector<int> seen;
		bool onCaller = true;
		context.each(multi::Serial, items, [&](int x)
					 {
			seen.push_back(x);
			onCaller = onCaller && std::this_thread::get_id() == caller; });
		CHECK(onCaller);
		return seen;
	};

	std::vector<int> expected(1000);
	std::iota(expected.begin(), expected.end(), 0);
	// EachJob stores these two differently: a random-access iterator, and a
	// pointer table built by walking the list.
	CHECK(visitOrder(expected) == expected);
	CHECK(visitOrder(std::list<int>(expected.begin(), expected.end())) == expected);

	context.stop();
}

TEST_CASE("Context: Serial ends the walk at a throw and rethrows it")
{
	auto threadCount = GENERATE(std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(4));
	multi::Context context;
	context.start(threadCount);

	const std::vector<int> stoppedAtSeven{0, 1, 2, 3, 4, 5, 6, 7};
	const auto visit = [](std::vector<int>& seen, int i)
	{
		seen.push_back(i);
		if (i == 7)
			throw std::runtime_error("stop");
	};

	std::vector<int> seenRange;
	CHECK_THROWS_AS(context.range(multi::Serial, 0, 100, 1, [&](int i)
								  { visit(seenRange, i); }),
					std::runtime_error);
	CHECK(seenRange == stoppedAtSeven);

	std::vector<int> items(100);
	std::iota(items.begin(), items.end(), 0);
	std::vector<int> seenEach;
	CHECK_THROWS_AS(context.each(multi::Serial, items, [&](int i)
								 { visit(seenEach, i); }),
					std::runtime_error);
	CHECK(seenEach == stoppedAtSeven);

	context.stop();
}

TEST_CASE("Context: Serial runs no other pool work on the caller")
{
	// One worker held busy, and a task queued behind it that only stealing can reach.
	multi::Context context;
	context.start(1);

	std::atomic<bool> started(false), release(false), queuedRan(false);
	auto hold = context.async([&]()
							  {
		started = true;
		while (!release)
			std::this_thread::yield(); });
	while (!started)
		std::this_thread::yield();
	auto queued = context.async([&]()
								{ queuedRan = true; });

	int visited = 0;
	context.range(multi::Serial, 0, 1000, 1, [&](int)
				  { ++visited; });
	CHECK(visited == 1000);
	CHECK_FALSE(queuedRan);

	// The setup can tell the difference: a dispatch that waits by stealing takes it.
	context.range(multi::PerItem, 0, 8, 1, [](int) {});
	CHECK(queuedRan);

	release = true;
	hold.wait();
	queued.wait();
	context.stop();
}

TEST_CASE("Context: Serial called from a pool task stays on that thread")
{
	multi::Context context;
	context.start(2);

	auto hdl = context.async([&]()
							 {
		const std::thread::id self = std::this_thread::get_id();
		std::vector<int> seen;
		bool onSelf = true;
		context.range(multi::Serial, 0, 100, 1, [&](int i)
					  {
			seen.push_back(i);
			onSelf = onSelf && std::this_thread::get_id() == self; });
		return onSelf && seen.size() == 100 && std::is_sorted(seen.begin(), seen.end()); });
	hdl.wait();

	bool inOrderOnSelf = false;
	REQUIRE(hdl.get(&inOrderOnSelf));
	CHECK(inOrderOnSelf);

	context.stop();
}

// ---------------------------------------------------------------------------
// Edge cases — empty inputs and degenerate parameters must be no-ops, not
// crashes. These exercise the count==0 fast paths inside each Job subclass.
// ---------------------------------------------------------------------------

TEST_CASE("Context: each over empty vector is a no-op")
{
	multi::Context context;
	context.start(2);

	std::vector<int> empty;
	std::atomic<int> calls(0);
	context.each(empty.begin(), empty.end(), [&](int)
				 { calls++; });
	CHECK(calls == 0);

	// taskCount overload too.
	context.each(std::size_t(4), empty.begin(), empty.end(), [&](int)
				 { calls++; });
	context.each(multi::Serial, empty, [&](int)
				 { calls++; });
	CHECK(calls == 0);

	context.stop();
}

TEST_CASE("Context: parallel with zero args is a no-op")
{
	multi::Context context;
	context.start(2);

	CHECK_NOTHROW(context.parallel());

	context.stop();
}

TEST_CASE("Context: range with begin >= end is a no-op")
{
	multi::Context context;
	context.start(2);

	std::atomic<int> calls(0);
	context.range(5, 5, 1, [&](int)
				  { calls++; });
	context.range(5, 3, 1, [&](int)
				  { calls++; });
	context.range(std::size_t(4), 5, 5, 1, [&](int)
				  { calls++; });
	context.range(std::size_t(4), 5, 3, 1, [&](int)
				  { calls++; });
	context.range(multi::Serial, 5, 5, 1, [&](int)
				  { calls++; });
	context.range(multi::Serial, 5, 3, 1, [&](int)
				  { calls++; });
	// Unsigned: end < begin must be empty, not a span that underflowed to huge.
	context.range(5u, 3u, [&](unsigned)
				  { calls++; });
	context.range(std::size_t(4), 5u, 3u, 1u, [&](unsigned)
				  { calls++; });
	context.range(std::size_t{5}, std::size_t{0}, [&](std::size_t)
				  { calls++; });
	context.range(0u, 10u, 0u, [&](unsigned)
				  { calls++; });
	CHECK(calls == 0);

	context.stop();
}

TEST_CASE("Context: range with a non-positive step is a no-op")
{
	multi::Context context;
	context.start(2);

	std::atomic<int> calls(0);
	context.range(0, 10, 0, [&](int)
				  { calls++; });
	context.range(0, 10, -1, [&](int)
				  { calls++; });
	context.range(std::size_t(4), 0, 10, -1, [&](int)
				  { calls++; });
	context.range(0.f, 1.f, 0.f, [&](float)
				  { calls++; });
	context.range(0.f, 1.f, -0.5f, [&](float)
				  { calls++; });
	CHECK(calls == 0);

	context.stop();
}
