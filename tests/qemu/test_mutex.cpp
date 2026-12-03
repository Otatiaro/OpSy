/**
 ******************************************************************************
 * @file    test_mutex.cpp
 * @brief   On-target tests for @c opsy::mutex — the blocking, owning mutex.
 *
 *          What sets it apart from @ref opsy::isr_lock (covered next door) is
 *          everything these cases check: it blocks rather than declining, it
 *          has an owner, locks may be released in any order, and a holder is
 *          raised while a more important task waits behind it.
 ******************************************************************************
 * @see https://github.com/Otatiaro/OpSy
 ******************************************************************************
 */

#include "eventually.hpp"
#include "qemu_test.hpp"

#include <opsy.hpp>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <span>

namespace
{

using namespace std::chrono_literals;

opsy::task<1024> g_low;
opsy::task<1024> g_middle;
opsy::task<1024> g_high;

/**
 * @brief A task that does nothing but consume CPU, to reveal who outranks whom
 *
 *        Effective priority -- what a task is ordered by once inheritance has
 *        raised it -- is what current_priority() reports, but a value read is
 *        not a schedule kept. So the cases that care about the ordering
 *        observe it: they place this task at a priority between two
 *        candidates and see which one runs.
 */
opsy::task<1024> g_observer;

opsy::mutex g_a;
opsy::mutex g_b;

std::atomic<std::size_t> g_order_index = 0;
std::array<std::atomic<int>, 6> g_order{};
std::atomic<int> g_low_ran     = 0;
std::atomic<int> g_high_ran    = 0;
std::atomic<int> g_middle_ran  = 0;
std::atomic<int> g_inside      = 0;
std::atomic<int> g_max_inside  = 0;
std::atomic<int> g_iterations  = 0;
std::atomic<int> g_observer_ran = 0;
std::atomic<bool> g_stop       = false;

/**
 * @brief The instant at which the tasks competing for the CPU are released
 *
 *        The cases that compare who runs first need their tasks to become
 *        runnable at the same moment. Two tasks sleeping for the same
 *        duration do not: they fall asleep at different instants, so they wake
 *        on different ticks, and whoever wakes first runs first whatever the
 *        priorities are. Sleeping until one shared deadline puts both in the
 *        same tick, where the scheduler has to choose between them -- which is
 *        the choice under test.
 *
 *        Plain, not atomic: the runner writes it before starting any task that
 *        reads it, and nothing writes it afterwards.
 */
// Releases several tasks at the same instant. Each one counts itself and
// waits holding the lock, which holds the scheduler's critical section, so no
// switch can come between the two: a count of N means N tasks are waiting.
// notify_all then makes them runnable together, and which runs first is
// decided by priority alone -- not by which woke first, nor by how much work
// the core got through before a deadline.
opsy::isr_lock g_gate_lock;
opsy::condition_variable g_gate;
std::atomic<int> g_at_gate = 0;

void wait_at_gate()
{
	g_gate_lock.lock();
	++g_at_gate;
	g_gate.wait(g_gate_lock);
	g_gate_lock.unlock();
}

bool open_gate_when(int expected)
{
	qemu_test::eventually([expected] { return g_at_gate >= expected; }, 400ms);
	if (g_at_gate != expected)
		return false;
	g_at_gate = 0;
	g_gate.notify_all();
	return true;
}

void record(int who)
{
	const std::size_t index = g_order_index;
	if (index < 6)
	{
		g_order[index] = who;
		g_order_index = index + 1;
	}
}

/** @brief Where @p who first ran in the recorded order, or g_order_index if it never did. */
std::size_t position_of(int who)
{
	const auto order = std::span{g_order}.first(g_order_index);
	const auto found = std::ranges::find_if(order, [who](const std::atomic<int>& entry) { return entry == who; });
	return static_cast<std::size_t>(found - order.begin());
}

void stop_all()
{
	g_stop = true;
	(void) g_low.kill();
	(void) g_middle.kill();
	(void) g_high.kill();
	(void) g_observer.kill();
	qemu_test::eventually([] { return !g_low.is_started() && !g_middle.is_started() && !g_high.is_started()
	                                  && !g_observer.is_started(); }, 200ms);
	g_stop = false;
}

/** @brief A deliberate delay that does not yield, so priority decides who runs. */
void busy_wait(int rounds)
{
	for (int i = 0; i < rounds; ++i)
		opsy::cortex_m::nop();
}

/**
 * @brief Body shared by the two contending tasks.
 *
 *        A named function: task::start takes its callback by rvalue reference,
 *        so one const lambda object cannot be handed to both tasks.
 */
void contend()
{
	while (!g_stop)
	{
		g_a.lock();

		const int inside = g_inside + 1;
		g_inside = inside;
		if (inside > g_max_inside)
			g_max_inside = inside;

		for (int i = 0; i < 50; ++i)
			opsy::cortex_m::nop();

		g_inside = inside - 1;
		++g_iterations;

		g_a.unlock();
		opsy::sleep_for(1ms);
	}
}

// ───────────────────────────── ownership ───────────────────────────────────

OPSY_QEMU_TEST(a_fresh_mutex_is_unlocked)
{
	const opsy::mutex fresh;
	CHECK(!fresh.is_locked());
}

OPSY_QEMU_TEST(locking_and_unlocking_round_trips)
{
	CHECK(!g_a.is_locked());
	g_a.lock();
	CHECK(g_a.is_locked());
	g_a.unlock();
	CHECK(!g_a.is_locked());
}

OPSY_QEMU_TEST(try_lock_succeeds_on_a_free_mutex_and_fails_on_a_held_one)
{
	CHECK(g_a.try_lock());
	CHECK(g_a.is_locked());

	// A second task must be refused, without blocking.
	g_high_ran = 0;
	CHECK(g_high.start([]
	{
		g_high_ran = g_a.try_lock() ? 1 : 2;   // 2 == correctly refused
	}));
	g_high.base_priority(opsy::task_priority::highest);

	CHECK(g_high_ran == 2);

	g_a.unlock();
	stop_all();
}

OPSY_QEMU_TEST(std_lock_guard_works_with_it)
{
	{
		const std::scoped_lock guard{g_a};
		CHECK(g_a.is_locked());
	}
	CHECK(!g_a.is_locked());
}

// No std::unique_lock case here on purpose: its unlock() builds a
// std::system_error on the failure path, which pulls in string allocation even
// under -fno-exceptions — the image then hits _sbrk and fails. mutex satisfies
// Lockable, so unique_lock does work; it is simply not linkable in a no-heap
// image. std::lock_guard has no such path and is the one to use here.

// ────────────────────────────── blocking ───────────────────────────────────
// The property isr_lock cannot have: a task that cannot take the mutex is
// suspended and resumes owning it, rather than being told no.

OPSY_QEMU_TEST(a_waiting_task_blocks_and_resumes_owning_the_mutex)
{
	g_high_ran = 0;
	g_a.lock();

	CHECK(g_high.start([]
	{
		g_a.lock();          // blocks: the runner holds it
		g_high_ran = 1;
		CHECK(g_a.is_locked());
		g_a.unlock();
	}));
	g_high.base_priority(opsy::task_priority::highest);

	// It outranks the runner and still has not run past the lock.
	CHECK(g_high_ran == 0);
	CHECK(g_a.is_locked());

	g_a.unlock();
	opsy::sleep_for(5ms);
	CHECK(g_high_ran == 1);
	CHECK(!g_a.is_locked());

	stop_all();
}

OPSY_QEMU_TEST(waiters_are_served_in_priority_order)
{
	g_order_index = 0;
	g_a.lock();

	// Started low-to-high; they must be served high-to-low.
	CHECK(g_low.start([] { g_a.lock(); record(1); g_a.unlock(); }));
	g_low.base_priority(opsy::task_priority::low);

	CHECK(g_middle.start([] { g_a.lock(); record(2); g_a.unlock(); }));
	g_middle.base_priority(opsy::task_priority::normal);

	CHECK(g_high.start([] { g_a.lock(); record(3); g_a.unlock(); }));
	g_high.base_priority(opsy::task_priority::high);

	CHECK(g_order_index == 0);   // all three parked on the mutex

	g_a.unlock();
	opsy::sleep_for(30ms);

	CHECK(g_order_index == 3);
	CHECK(g_order[0] == 3);
	CHECK(g_order[1] == 2);
	CHECK(g_order[2] == 1);

	stop_all();
}

OPSY_QEMU_TEST(a_mutex_actually_excludes_two_contending_tasks)
{
	g_inside = 0;
	g_max_inside = 0;
	g_iterations = 0;
	g_stop = false;

	CHECK(g_low.start([] { contend(); }));
	CHECK(g_middle.start([] { contend(); }));
	g_low.base_priority(opsy::task_priority::normal);
	g_middle.base_priority(opsy::task_priority::normal);

	opsy::sleep_for(40ms);
	g_stop = true;
	opsy::sleep_for(10ms);

	CHECK(g_iterations > 2);
	CHECK(g_max_inside == 1);
	CHECK(g_inside == 0);

	stop_all();
}

// ─────────────────────── release order is free ─────────────────────────────
// isr_lock requires strictly LIFO release across locks; a real mutex does not,
// and std::mutex never did.

OPSY_QEMU_TEST(two_mutexes_can_be_released_in_any_order)
{
	g_a.lock();
	g_b.lock();

	g_a.unlock();            // out of order on purpose
	CHECK(!g_a.is_locked());
	CHECK(g_b.is_locked());  // b must still be held, and still exclusive

	// Prove b really still excludes: a higher-priority task must block on it.
	g_high_ran = 0;
	CHECK(g_high.start([] { g_b.lock(); g_high_ran = 1; g_b.unlock(); }));
	g_high.base_priority(opsy::task_priority::highest);
	CHECK(g_high_ran == 0);

	g_b.unlock();
	opsy::sleep_for(5ms);
	CHECK(g_high_ran == 1);

	stop_all();
}

// ─────────────────────── priority inheritance ──────────────────────────────
// The classic inversion: a low-priority task holds the mutex, a high-priority
// one wants it, and a middle-priority task would otherwise run ahead of the
// holder and starve it — leaving the high one waiting on the middle one.

OPSY_QEMU_TEST(a_holder_is_raised_while_a_more_important_task_waits)
{
	g_low_ran = 0;
	g_high_ran = 0;
	g_stop = false;

	// Low takes the mutex and keeps running.
	CHECK(g_low.start([]
	{
		g_a.lock();
		g_low_ran = 1;
		while (!g_stop)
			opsy::sleep_for(qemu_test::poll_period);   // may be raised above the runner: see eventually.hpp
		g_a.unlock();
		g_low_ran = 2;
	}));
	g_low.base_priority(opsy::task_priority::low);

	opsy::sleep_for(5ms);
	CHECK(g_low_ran == 1);
	CHECK(g_a.is_locked());
	CHECK(g_low.base_priority() == opsy::task_priority::low);   // requested one, unchanged

	// High blocks on the mutex, which must raise the holder.
	CHECK(g_high.start([] { g_a.lock(); g_high_ran = 1; g_a.unlock(); }));
	g_high.base_priority(opsy::task_priority::high);

	opsy::sleep_for(5ms);
	CHECK(g_high_ran == 0);   // still blocked

	// The base priority stays what was asked; the current one carries the
	// donation.
	CHECK(g_low.base_priority() == opsy::task_priority::low);
	CHECK(g_low.current_priority() == opsy::task_priority::high);

	g_stop = true;
	opsy::sleep_for(20ms);

	CHECK(g_low_ran == 2);
	CHECK(g_high_ran == 1);
	CHECK(g_low.current_priority() == opsy::task_priority::low);
	CHECK(g_low.base_priority() == opsy::task_priority::low);   // restored

	stop_all();
}

OPSY_QEMU_TEST(a_middle_priority_task_cannot_starve_a_raised_holder)
{
	g_low_ran = 0;
	g_middle_ran = 0;
	g_high_ran = 0;
	g_order_index = 0;
	g_stop = false;

	// Low holds the mutex and yields once, giving middle a chance to take over.
	CHECK(g_low.start([]
	{
		g_a.lock();
		g_low_ran = 1;
		opsy::sleep_for(10ms);
		record(1);
		g_a.unlock();
	}));
	g_low.base_priority(opsy::task_priority::low);

	qemu_test::eventually([] { return g_low_ran != 0; }, 50ms);
	CHECK(g_low_ran == 1);

	// High blocks on the mutex: the holder inherits its priority.
	CHECK(g_high.start([] { g_a.lock(); record(3); g_a.unlock(); g_high_ran = 1; }));
	g_high.base_priority(opsy::task_priority::high);

	// Middle wants nothing but CPU. Without inheritance it would outrank the
	// holder and delay it — and therefore delay high, which outranks middle.
	CHECK(g_middle.start([]
	{
		while (!g_stop)
		{
			record(2);
			opsy::sleep_for(2ms);
		}
	}));
	g_middle.base_priority(opsy::task_priority::normal);

	opsy::sleep_for(40ms);
	g_stop = true;
	opsy::sleep_for(10ms);

	CHECK(g_high_ran == 1);

	// The holder released before high ran, which is the point.
	const std::size_t holder_at = position_of(1);
	const std::size_t high_at = position_of(3);
	CHECK(high_at < g_order_index);
	CHECK(high_at > holder_at);

	stop_all();
}

// ─────────────────────── termination releases what it held ─────────────────

OPSY_QEMU_TEST(killing_a_holder_releases_its_mutexes_and_wakes_the_waiters)
{
	g_high_ran = 0;
	g_stop = false;

	CHECK(g_low.start([]
	{
		g_a.lock();
		g_b.lock();
		while (!g_stop)
			opsy::sleep_for(qemu_test::poll_period);   // may be raised above the runner: see eventually.hpp
	}));
	g_low.base_priority(opsy::task_priority::low);

	opsy::sleep_for(5ms);
	CHECK(g_a.is_locked());
	CHECK(g_b.is_locked());

	CHECK(g_high.start([] { g_a.lock(); g_high_ran = 1; g_a.unlock(); }));
	g_high.base_priority(opsy::task_priority::high);
	CHECK(g_high_ran == 0);

	// kill() never unwinds, so without an explicit release both mutexes would
	// stay locked for good and the waiter would never run again.
	CHECK(g_low.kill());
	opsy::sleep_for(20ms);

	CHECK(g_high_ran == 1);
	CHECK(!g_b.is_locked());   // released too, even with nobody waiting on it

	stop_all();
}


// ──────────────── priority inheritance: five corrected defects ─────────────
// Five defects that the cases above do not reach. Each needs a priority
// change while a mutex holder is running at an inherited priority, or a task
// killed at a particular moment, so nothing simpler exposes them.
//
// A test for a fixed defect is only worth what it catches, so each of the
// five was run against the code as it stood before the correction, at commit
// 3e7ee7b. Two of them fail there, and so genuinely pin their defect:
//
//   a_priority_change_is_not_lost_while_the_task_is_boosted
//   killing_a_holder_runs_the_woken_waiter_immediately
//
// The other three pass on both versions. They state the intended behaviour
// and will catch a future change that breaks it outright, but they do not
// reproduce the defect they were written for: that one shows up as a
// difference in scheduling order, and only when the holder is running on the
// CPU at the exact instant its priority changes -- a moment neither busy
// waiting nor sleeping reaches reliably under emulation. So a green run on
// those three is not evidence that the behaviour underneath is correct.
// What that rests on is the reasoning in docs/architecture.md.

// priority() used to compare the requested value against the *effective* one,
// so a genuine change was silently dropped while the task was boosted.
OPSY_QEMU_TEST(a_priority_change_is_not_lost_while_the_task_is_boosted)
{
	g_low_ran = 0;
	g_stop = false;

	CHECK(g_low.start([]
	{
		g_a.lock();
		g_low_ran = 1;
		while (!g_stop)
			opsy::sleep_for(qemu_test::poll_period);   // may be raised above the runner: see eventually.hpp
		g_a.unlock();
	}));
	g_low.base_priority(opsy::task_priority::low);

	opsy::sleep_for(5ms);
	CHECK(g_low_ran == 1);

	// Boost it: a highest-priority task blocks on the mutex it holds.
	CHECK(g_high.start([] { g_a.lock(); g_a.unlock(); }));
	g_high.base_priority(opsy::task_priority::highest);
	opsy::sleep_for(5ms);

	// Now request exactly the priority it is *effectively* running at. The
	// early-out used to see "no change" and drop it on the floor.
	g_low.base_priority(opsy::task_priority::highest);
	CHECK(g_low.base_priority() == opsy::task_priority::highest);

	g_stop = true;
	opsy::sleep_for(20ms);

	// And it survives the release, which resets to the base priority.
	CHECK(g_low.base_priority() == opsy::task_priority::highest);

	stop_all();
}

// update_priority used to assign the requested priority straight onto the
// effective one, throwing away an inheritance and re-opening the inversion.
OPSY_QEMU_TEST(lowering_a_boosted_holder_does_not_drop_its_inherited_priority)
{
	g_low_ran = 0;
	g_middle_ran = 0;
	g_high_ran = 0;
	g_observer_ran = 0;
	g_order_index = 0;
	g_stop = false;

	// The holder takes the mutex and then waits at the gate, which is what
	// keeps it holding while the arrangement below is made. What it does once
	// released is deliberately busy: a task that yields hands the
	// CPU over whatever its priority is, and the case would then pass with or
	// without the donation. It has to be the scheduler that decides.
	CHECK(g_low.start([]
	{
		g_a.lock();
		g_low_ran = 1;
		wait_at_gate();
		busy_wait(2000);
		record(1);
		g_a.unlock();
		g_low_ran = 2;
	}));
	g_low.base_priority(opsy::task_priority::low);

	qemu_test::eventually([] { return g_low_ran != 0; }, 50ms);
	CHECK(g_low_ran == 1);
	CHECK(g_a.is_locked());

	// A more important task blocks on the mutex, raising the holder to its
	// priority for as long as it waits.
	CHECK(g_high.start([] { g_a.lock(); record(3); g_a.unlock(); g_high_ran = 1; }));
	g_high.base_priority(opsy::task_priority::highest);

	opsy::sleep_for(5ms);
	CHECK(g_high_ran == 0);   // blocked behind the holder

	// A third party lowers the holder's own priority. It must not cancel the
	// donation the holder is currently owed. Lowered rather than set to the
	// same value: priority() returns early on an unchanged value, and the
	// case would then never reach update_priority, which is where the
	// donation used to be overwritten.
	g_low.base_priority(opsy::task_priority::lowest);

	// The observer sits above the holder's own priority and below the
	// waiter's, and starts competing at the same instant the holder does. If
	// lowering it cancelled the donation, the holder would be at `lowest`, the
	// observer would outrank it and record first.
	CHECK(g_observer.start([]
	{
		wait_at_gate();
		record(2);
		g_observer_ran = 1;
		while (!g_stop)
			busy_wait(50);
	}));
	g_observer.base_priority(opsy::task_priority::normal);

	opsy::sleep_for(5ms);
	CHECK(g_observer_ran == 0);   // nothing released yet

	CHECK(open_gate_when(2));     // holder and observer, released together

	qemu_test::eventually([] { return g_order_index != 0; }, 400ms);

	// The verdict: the holder ran before the observer, so it still had the
	// waiter's priority when the gate released them both.
	CHECK(g_order_index >= 1);
	CHECK(g_order[0] == 1);

	// Ordering has been decided; let the observer stop so the holder, back at
	// its own priority once it released the mutex, gets a turn to finish.
	g_stop = true;

	qemu_test::eventually([] { return g_low_ran == 2 && g_high_ran == 1; }, 400ms);

	CHECK(g_low_ran == 2);
	CHECK(g_high_ran == 1);

	// And the waiter got the mutex after the holder released it, not before.
	const std::size_t holder_at = position_of(1);
	const std::size_t high_at = position_of(3);
	CHECK(high_at < g_order_index);
	CHECK(high_at > holder_at);

	stop_all();
}

OPSY_QEMU_TEST(changing_the_priority_of_a_blocked_task_leaves_it_blocked)
{
	g_high_ran = 0;
	g_a.lock();

	CHECK(g_high.start([] { g_a.lock(); g_high_ran = 1; g_a.unlock(); }));
	g_high.base_priority(opsy::task_priority::normal);
	CHECK(g_high_ran == 0);

	// Re-prioritising it must not schedule it: it does not own the mutex.
	g_high.base_priority(opsy::task_priority::highest);
	opsy::sleep_for(10ms);
	CHECK(g_high_ran == 0);
	CHECK(g_a.is_locked());

	g_a.unlock();
	opsy::sleep_for(10ms);
	CHECK(g_high_ran == 1);

	stop_all();
}

// Killing a holder woke the waiters but never asked for a switch, so a
// higher-priority waiter sat until some unrelated switch point came along.
OPSY_QEMU_TEST(killing_a_holder_runs_the_woken_waiter_immediately)
{
	g_high_ran = 0;
	g_stop = false;

	CHECK(g_low.start([]
	{
		g_a.lock();
		while (!g_stop)
			opsy::sleep_for(qemu_test::poll_period);   // may be raised above the runner: see eventually.hpp
	}));
	g_low.base_priority(opsy::task_priority::low);
	opsy::sleep_for(5ms);

	CHECK(g_high.start([] { g_a.lock(); g_high_ran = 1; g_a.unlock(); }));
	g_high.base_priority(opsy::task_priority::highest);
	CHECK(g_high_ran == 0);

	// No sleep after this: the waiter outranks us, so it must run before
	// kill() returns control here.
	CHECK(g_low.kill());
	CHECK(g_high_ran == 1);

	stop_all();
}

// Killing a *waiter* left its donation on the holder, which kept running
// raised for the rest of its hold.
OPSY_QEMU_TEST(killing_a_waiter_returns_the_holder_to_its_own_priority)
{
	g_low_ran = 0;
	g_middle_ran = 0;
	g_stop = false;

	// The three priorities here are chosen relative to the task running this
	// case, which the harness puts at task_priority::high. The holder is
	// raised to the waiter's priority for as long as the waiter is blocked,
	// and it never yields, so a waiter above the runner would leave the
	// raised holder above the runner too -- and the runner would never get
	// another turn to kill anything. The waiter therefore sits at normal,
	// below the runner, and the holder and the observer below that.
	CHECK(g_low.start([]
	{
		g_a.lock();
		g_low_ran = 1;
		// Busy rather than asleep: only then does the effective priority
		// decide who runs, which is the whole point of the check below.
		while (!g_stop)
			busy_wait(200);
		g_a.unlock();
	}));
	g_low.base_priority(opsy::task_priority::lowest);
	opsy::sleep_for(5ms);
	CHECK(g_low_ran == 1);

	// Boost the holder, then kill the task doing the boosting.
	CHECK(g_high.start([] { g_a.lock(); g_a.unlock(); }));
	g_high.base_priority(opsy::task_priority::normal);
	opsy::sleep_for(5ms);
	CHECK(g_high.kill());

	// With the donation gone, a task above the holder's own priority must be
	// able to preempt it again — it is back to `lowest`, so `low` outranks it.
	// While the donation was in effect it did not, the holder being at
	// `normal`, which is what makes this a check of the donation ending.
	CHECK(g_middle.start([]
	{
		while (!g_stop)
		{
			g_middle_ran = 1;
			opsy::sleep_for(1ms);
		}
	}));
	g_middle.base_priority(opsy::task_priority::low);

	opsy::sleep_for(20ms);
	CHECK(g_middle_ran == 1);

	g_stop = true;
	stop_all();
}


// ──────────────── priority inheritance along a chain of mutexes ────────────
// The cases above raise one holder for one waiter. Inheritance also has to
// travel: when the task that would be raised is itself blocked on a second
// mutex, the raise has to carry on to whoever holds that one, and so on down
// the chain. Otherwise the task at the far end -- the one actually holding
// everything up -- keeps running at its own low priority and the inversion is
// only moved, not removed.
//
// The chain built here is three deep:
//
//   bottom  holds A                          priority lowest
//   middle  holds B, blocked on A            priority low
//   top     blocked on B                     priority highest
//
// top's priority has to reach bottom, two links away. What tells whether it
// did is g_observer, placed at normal -- above middle's own priority, below
// top's. If the raise stopped at middle, bottom would be running at low, the
// observer would outrank it and go first. If the raise travelled, bottom runs
// at highest and finishes before the observer gets a turn.
//
// The order the four tasks record is the verdict; the first entry is enough
// to tell the two apart.

OPSY_QEMU_TEST(priority_inheritance_travels_along_a_chain_of_mutexes)
{
	g_order_index = 0;
	g_low_ran = 0;
	g_middle_ran = 0;
	g_high_ran = 0;
	g_observer_ran = 0;
	g_stop = false;

	// bottom: takes A, then waits at the gate before doing the work that the
	// observer is competing with. It is off the CPU while it waits, so the
	// other tasks get to start and take their positions in the chain.
	CHECK(g_low.start([]
	{
		g_a.lock();
		g_low_ran = 1;
		wait_at_gate();
		busy_wait(2000);
		record(1);
		g_a.unlock();
		g_low_ran = 2;
	}));
	g_low.base_priority(opsy::task_priority::lowest);

	qemu_test::eventually([] { return g_low_ran != 0; }, 50ms);
	CHECK(g_low_ran == 1);
	CHECK(g_a.is_locked());

	// middle: takes B, then blocks on A. This raises bottom to middle's own
	// priority -- one link of the chain.
	CHECK(g_middle.start([]
	{
		g_b.lock();
		g_middle_ran = 1;
		g_a.lock();
		record(3);
		g_a.unlock();
		g_b.unlock();
		g_middle_ran = 2;
	}));
	g_middle.base_priority(opsy::task_priority::low);

	qemu_test::eventually([] { return g_middle_ran != 0; }, 50ms);
	CHECK(g_middle_ran == 1);   // took B, and is now blocked on A
	CHECK(g_b.is_locked());

	// top: blocks on B. This raises middle, and has to carry on to bottom.
	CHECK(g_high.start([]
	{
		g_b.lock();
		record(4);
		g_b.unlock();
		g_high_ran = 1;
	}));
	g_high.base_priority(opsy::task_priority::highest);

	opsy::sleep_for(5ms);
	CHECK(g_high_ran == 0);      // still blocked behind the chain

	// The observer sits between middle's priority and top's, and starts
	// competing at the same moment bottom does.
	CHECK(g_observer.start([]
	{
		wait_at_gate();
		record(2);
		g_observer_ran = 1;
		while (!g_stop)
			busy_wait(50);
	}));
	g_observer.base_priority(opsy::task_priority::normal);

	opsy::sleep_for(5ms);
	CHECK(g_observer_ran == 0);  // nothing has been released yet

	CHECK(open_gate_when(2));    // bottom and observer, released together

	// Wait for the first step to be recorded, which is what decides the case.
	qemu_test::eventually([] { return g_order_index != 0; }, 400ms);

	// The verdict: bottom ran before the observer, so it was ordered at top's
	// priority -- two links up the chain -- and not at middle's.
	CHECK(g_order_index >= 1);
	CHECK(g_order[0] == 1);

	// Ordering has been decided, so let the observer stop. It never yields,
	// and each task drops back to its own priority the moment it releases its
	// last mutex, so without this the two lower-priority ones would never get
	// another turn and could not report that they finished.
	g_stop = true;

	qemu_test::eventually([] { return g_low_ran == 2 && g_middle_ran == 2 && g_high_ran == 1; }, 400ms);

	CHECK(g_low_ran == 2);       // bottom released A
	CHECK(g_middle_ran == 2);    // middle took A, then released both
	CHECK(g_high_ran == 1);      // top finally got B

	// The whole chain unwound in order: bottom, then middle, then top.
	CHECK(g_order_index == 4);
	CHECK(g_order[1] == 3 || g_order[2] == 3);
	CHECK(g_order[2] == 4 || g_order[3] == 4);

	stop_all();
	CHECK(!g_a.is_locked());
	CHECK(!g_b.is_locked());
}

// A task can hold several mutexes, each with its own waiters. Releasing one
// of them must recompute what the holder is owed from the mutexes it still
// holds -- not drop it straight back to its own priority. Otherwise a holder
// released the first of two mutexes falls back below the task waiting for the
// second, and the inversion returns for as long as it keeps that one.

OPSY_QEMU_TEST(releasing_one_of_two_held_mutexes_keeps_the_boost_the_other_owes)
{
	g_order_index = 0;
	g_low_ran = 0;
	g_high_ran = 0;
	g_observer_ran = 0;
	g_stop = false;

	// The holder takes both, releases A once the gate opens, then keeps
	// working with B still held.
	CHECK(g_low.start([]
	{
		g_a.lock();
		g_b.lock();
		g_low_ran = 1;
		wait_at_gate();
		g_a.unlock();            // nobody wants A; B is still held
		busy_wait(2000);
		record(1);
		g_b.unlock();
		g_low_ran = 2;
	}));
	g_low.base_priority(opsy::task_priority::lowest);

	qemu_test::eventually([] { return g_low_ran != 0; }, 50ms);
	CHECK(g_low_ran == 1);
	CHECK(g_a.is_locked());
	CHECK(g_b.is_locked());

	// One waiter, on B, at the top priority: the holder is owed that priority
	// for as long as it holds B, whatever happens to A.
	CHECK(g_high.start([]
	{
		g_b.lock();
		record(3);
		g_b.unlock();
		g_high_ran = 1;
	}));
	g_high.base_priority(opsy::task_priority::highest);

	opsy::sleep_for(5ms);
	CHECK(g_high_ran == 0);

	CHECK(g_observer.start([]
	{
		wait_at_gate();
		record(2);
		g_observer_ran = 1;
		while (!g_stop)
			busy_wait(50);
	}));
	g_observer.base_priority(opsy::task_priority::normal);

	opsy::sleep_for(5ms);
	CHECK(g_observer_ran == 0);

	CHECK(open_gate_when(2));    // holder and observer, released together

	qemu_test::eventually([] { return g_order_index != 0; }, 400ms);

	// The holder ran to the end of its work before the observer got a turn,
	// so releasing A did not cost it the priority B owed it.
	CHECK(g_order_index >= 1);
	CHECK(g_order[0] == 1);

	// Ordering has been decided; let the observer stop so the holder, back at
	// its own priority once it released B, can report that it finished.
	g_stop = true;

	qemu_test::eventually([] { return g_low_ran == 2 && g_high_ran == 1; }, 400ms);

	CHECK(g_low_ran == 2);
	CHECK(g_high_ran == 1);

	stop_all();
	CHECK(!g_a.is_locked());
	CHECK(!g_b.is_locked());
}

// Why there is no case here for std::lock or std::scoped_lock
//
// Both take several mutexes at once, in an order of their own choosing, so
// that two tasks locking the same pair cannot deadlock by taking them in
// opposite orders. opsy::mutex provides what they need -- lock(), try_lock()
// and unlock() -- and that it does is asserted where it belongs, in the
// compile-only build (tests/sanity.cpp), as a concept check.
//
// Neither can be checked by running it here. std::lock's implementation pulls
// in the ARM unwinder even under -fno-exceptions, and the linker scripts for
// these images discard the exception index tables, so an image containing a
// call to it does not link. Discarding them is the right default for an RTOS
// built without exceptions -- the tables are dead weight in flash -- so the
// test gives way, not the linker script.
//
// Availability is the other half of it: what a freestanding standard library
// provides varies by toolchain. The GNU bare-metal ARM toolchain has
// std::lock but not std::scoped_lock; the LLVM Embedded Toolchain for Arm has
// neither. std::lock_guard is in both, which is why the case above uses it.

// A condition variable keeps its waiters ordered by priority, so notify_one
// wakes the most important. A task holding a mutex can be waiting on one
// when a more important task blocks on that mutex and raises it: from then
// on it is the most important waiter, and has to be the one woken.

opsy::condition_variable g_waiters;

OPSY_QEMU_TEST(a_waiter_raised_by_inheritance_is_the_one_notify_one_wakes)
{
	g_order_index = 0;
	g_low_ran = 0;
	g_middle_ran = 0;
	g_high_ran = 0;

	// The holder takes A, then waits on the condition variable still holding
	// it -- a plain wait releases nothing.
	CHECK(g_low.start([]
	{
		g_a.lock();
		g_low_ran = 1;
		g_waiters.wait();
		record(1);
		g_a.unlock();
		g_low_ran = 2;
	}));
	g_low.base_priority(opsy::task_priority::low);

	qemu_test::eventually([] { return g_low_ran != 0; }, 50ms);
	CHECK(g_low_ran == 1);
	CHECK(g_a.is_locked());

	// A second waiter, above the holder's own priority: queued ahead of it.
	CHECK(g_middle.start([]
	{
		g_middle_ran = 1;
		g_waiters.wait();
		record(2);
		g_middle_ran = 2;
	}));
	g_middle.base_priority(opsy::task_priority::normal);

	qemu_test::eventually([] { return g_middle_ran != 0; }, 50ms);
	CHECK(g_middle_ran == 1);

	// The most important task blocks on A, raising the holder above the other
	// waiter.
	CHECK(g_high.start([] { g_a.lock(); record(3); g_a.unlock(); g_high_ran = 1; }));
	g_high.base_priority(opsy::task_priority::highest);

	opsy::sleep_for(5ms);
	CHECK(g_high_ran == 0);

	// One notification: it goes to the holder, now the most important waiter.
	g_waiters.notify_one();

	qemu_test::eventually([] { return g_order_index != 0; }, 200ms);
	CHECK(g_order_index >= 1);
	CHECK(g_order[0] == 1);

	// Release whoever is still waiting, and let everything finish.
	g_waiters.notify_all();
	qemu_test::eventually([] { return g_low_ran == 2 && g_middle_ran == 2 && g_high_ran == 1; }, 200ms);
	CHECK(g_low_ran == 2);
	CHECK(g_middle_ran == 2);
	CHECK(g_high_ran == 1);

	stop_all();
	CHECK(!g_a.is_locked());
}

// The other way round: the waiter that raised the holder dies, and the
// holder drops back to its own priority. Wherever it is queued, it has to be
// queued at that priority again -- and if it is the one running, it has to
// give the CPU up to whatever now outranks it.

OPSY_QEMU_TEST(a_waiter_dropped_by_a_kill_is_no_longer_the_one_notify_one_wakes)
{
	g_order_index = 0;
	g_low_ran = 0;
	g_middle_ran = 0;
	g_high_ran = 0;

	CHECK(g_low.start([]
	{
		g_a.lock();
		g_low_ran = 1;
		g_waiters.wait();
		record(1);
		g_a.unlock();
		g_low_ran = 2;
	}));
	g_low.base_priority(opsy::task_priority::low);

	qemu_test::eventually([] { return g_low_ran != 0; }, 50ms);
	CHECK(g_low_ran == 1);

	CHECK(g_middle.start([]
	{
		g_middle_ran = 1;
		g_waiters.wait();
		record(2);
		g_middle_ran = 2;
	}));
	g_middle.base_priority(opsy::task_priority::normal);

	qemu_test::eventually([] { return g_middle_ran != 0; }, 50ms);
	CHECK(g_middle_ran == 1);

	// Raised by the task blocked on A, then dropped again when it is killed.
	CHECK(g_high.start([] { g_a.lock(); g_high_ran = 1; g_a.unlock(); }));
	g_high.base_priority(opsy::task_priority::highest);
	opsy::sleep_for(5ms);
	CHECK(g_high_ran == 0);
	CHECK(g_high.kill());
	CHECK(!g_high.is_started());

	// One notification: the holder is back below the other waiter.
	g_waiters.notify_one();

	qemu_test::eventually([] { return g_order_index != 0; }, 200ms);
	CHECK(g_order_index >= 1);
	CHECK(g_order[0] == 2);

	g_waiters.notify_all();
	qemu_test::eventually([] { return g_low_ran == 2 && g_middle_ran == 2; }, 200ms);
	CHECK(g_low_ran == 2);
	CHECK(g_middle_ran == 2);

	stop_all();
	CHECK(!g_a.is_locked());
}

/**
 * @brief The runner lets the holder go on
 * @remark A semaphore, not a flag polled with sleeps: the holder waits for it
 *         raised to the waiter's priority, above the runner, and a raised
 *         task that polls takes the core from the one task that can let it go.
 */
opsy::binary_semaphore g_go{0};

OPSY_QEMU_TEST(a_holder_that_kills_its_waiter_gives_way_to_what_now_outranks_it)
{
	g_order_index = 0;
	g_low_ran = 0;
	g_high_ran = 0;
	g_observer_ran = 0;
	(void) g_go.try_acquire();   // drained, should a failed run have left it released
	g_stop = false;

	// The holder, raised by the waiter, starts a task between its own priority
	// and the waiter's, then kills the waiter. Dropped back to its own
	// priority, it is outranked from the moment the kill returns.
	CHECK(g_low.start([]
	{
		g_a.lock();
		g_low_ran = 1;
		g_go.acquire();

		(void) g_observer.start([]
		{
			record(2);
			g_observer_ran = 1;
			while (!g_stop)
				busy_wait(50);
		});
		g_observer.base_priority(opsy::task_priority::normal);  // below the raised holder

		(void) g_high.kill();
		record(1);

		g_a.unlock();
		g_low_ran = 2;
	}));
	g_low.base_priority(opsy::task_priority::low);

	qemu_test::eventually([] { return g_low_ran != 0; }, 50ms);
	CHECK(g_low_ran == 1);

	CHECK(g_high.start([] { g_a.lock(); g_high_ran = 1; g_a.unlock(); }));
	g_high.base_priority(opsy::task_priority::highest);
	opsy::sleep_for(5ms);
	CHECK(g_high_ran == 0);

	g_go.release();
	qemu_test::eventually([] { return g_order_index != 0; }, 200ms);

	// The observer ran before the holder got past the kill.
	CHECK(g_order_index >= 1);
	CHECK(g_order[0] == 2);

	g_stop = true;
	qemu_test::eventually([] { return g_low_ran == 2; }, 200ms);
	CHECK(g_low_ran == 2);
	CHECK(g_high_ran == 0);   // killed while blocked, never got A

	stop_all();
	CHECK(!g_a.is_locked());
}

// Raising a task blocked on a mutex raises the holder through inheritance. A
// holder that is ready, not running, can come to outrank the running task
// that way, and must take the core from it there and then -- not at the next
// election, which nothing in the raise itself asked for.

OPSY_QEMU_TEST(raising_a_blocked_waiter_lets_its_raised_holder_preempt_at_once)
{
	g_low_ran = 0;
	g_high_ran = 0;
	(void) g_go.try_acquire();

	CHECK(g_low.start([]
	{
		g_a.lock();
		g_low_ran = 1;
		g_go.acquire();          // ready again from here, below the runner
		g_a.unlock();            // hands A to the raised waiter, which runs first
		g_low_ran = 2;
	}));
	g_low.base_priority(opsy::task_priority::low);
	qemu_test::eventually([] { return g_low_ran != 0; }, 50ms);
	CHECK(g_low_ran == 1);

	// The waiter blocks on A at normal, which the holder inherits.
	CHECK(g_high.start([] { g_a.lock(); g_high_ran = 1; g_a.unlock(); }));
	g_high.base_priority(opsy::task_priority::normal);
	opsy::sleep_for(5ms);
	CHECK(g_high_ran == 0);

	// The holder ready at normal, below the runner: nobody switches.
	g_go.release();
	CHECK(g_low_ran == 1);

	// Raised to highest, the waiter lends it to the holder, which preempts the
	// runner and unlocks; the waiter runs, all before the raise returns. The
	// holder, back at low, finishes once the runner waits.
	g_high.base_priority(opsy::task_priority::highest);
	CHECK(g_high_ran == 1);
	CHECK(g_low_ran == 1);
	qemu_test::eventually([] { return g_low_ran == 2; }, 50ms);
	CHECK(g_low_ran == 2);

	stop_all();
	CHECK(!g_a.is_locked());
}

} // namespace
