/**
 ******************************************************************************
 * @file    test_condition_variable.cpp
 * @brief   On-target tests for @c opsy::condition_variable .
 ******************************************************************************
 * @see https://github.com/Otatiaro/OpSy
 ******************************************************************************
 */

#include "eventually.hpp"
#include "qemu_test.hpp"

#include <opsy.hpp>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <utility>

namespace
{

using namespace std::chrono_literals;

opsy::task<1024> g_waiter_a;
opsy::task<1024> g_waiter_b;
opsy::task<1024> g_notifier;

opsy::condition_variable g_condition;
opsy::isr_lock g_isr_lock;
opsy::mutex    g_task_mutex;

std::atomic<int> g_woken_a = 0;
std::atomic<int> g_woken_b = 0;
std::atomic<int> g_woken   = 0;
std::atomic<int> g_ready   = 0;

void stop_all()
{
	(void) g_waiter_a.kill();
	(void) g_waiter_b.kill();
	(void) g_notifier.kill();
	qemu_test::eventually([] { return !g_waiter_a.is_started() && !g_waiter_b.is_started() && !g_notifier.is_started(); }, 200ms);
}

OPSY_QEMU_TEST(notify_one_wakes_exactly_one_of_two_waiters)
{
	g_woken_a = 0;
	g_woken_b = 0;
	g_ready   = 0;

	CHECK(g_waiter_a.start([] { ++g_ready; g_condition.wait(); g_woken_a = 1; }));
	CHECK(g_waiter_b.start([] { ++g_ready; g_condition.wait(); g_woken_b = 1; }));
	g_waiter_a.base_priority(opsy::task_priority::highest);
	g_waiter_b.base_priority(opsy::task_priority::highest);

	// Both raised above the runner, so both are already parked on the wait.
	CHECK(g_ready == 2);
	CHECK(g_woken_a == 0);
	CHECK(g_woken_b == 0);

	g_condition.notify_one();
	opsy::sleep_for(5ms);
	CHECK((g_woken_a + g_woken_b) == 1);   // exactly one

	g_condition.notify_one();
	opsy::sleep_for(5ms);
	CHECK((g_woken_a + g_woken_b) == 2);   // then the other

	stop_all();
}

OPSY_QEMU_TEST(notify_all_wakes_every_waiter)
{
	g_woken_a = 0;
	g_woken_b = 0;
	g_ready   = 0;

	CHECK(g_waiter_a.start([] { ++g_ready; g_condition.wait(); g_woken_a = 1; }));
	CHECK(g_waiter_b.start([] { ++g_ready; g_condition.wait(); g_woken_b = 1; }));
	g_waiter_a.base_priority(opsy::task_priority::highest);
	g_waiter_b.base_priority(opsy::task_priority::highest);
	CHECK(g_ready == 2);

	g_condition.notify_all();
	opsy::sleep_for(5ms);

	CHECK(g_woken_a == 1);
	CHECK(g_woken_b == 1);

	stop_all();
}

OPSY_QEMU_TEST(notify_on_an_empty_condition_variable_is_harmless)
{
	g_condition.notify_one();
	g_condition.notify_all();

	// And the scheduler is still fine afterwards.
	const auto before = opsy::scheduler::now();
	opsy::sleep_for(5ms);
	CHECK(opsy::scheduler::now() > before);
}

OPSY_QEMU_TEST(wait_for_returns_no_timeout_when_notified_in_time)
{
	g_woken = 0;

	CHECK(g_notifier.start([]
	{
		opsy::sleep_for(5ms);
		g_condition.notify_one();
	}));
	g_notifier.base_priority(opsy::task_priority::highest);

	const auto before = opsy::scheduler::now();
	const auto status = g_condition.wait_for(500ms);
	const auto elapsed = opsy::scheduler::now() - before;

	CHECK(status == opsy::cv_status::no_timeout);
	CHECK(elapsed < 100ms);   // woken by the notify, not by the timeout

	stop_all();
}

OPSY_QEMU_TEST(wait_for_times_out_with_no_notification)
{
	const auto before = opsy::scheduler::now();
	const auto status = g_condition.wait_for(15ms);
	const auto elapsed = opsy::scheduler::now() - before;

	CHECK(status == opsy::cv_status::timeout);
	CHECK(elapsed >= 15ms);
}

OPSY_QEMU_TEST(a_timed_out_waiter_can_wait_again)
{
	// The timeout path unlinks the task from the condition variable and clears
	// waiting_; getting that wrong leaves the second wait corrupting the list.
	for (int round = 0; round < 3; ++round)
	{
		const auto status = g_condition.wait_for(5ms);
		CHECK(status == opsy::cv_status::timeout);
	}

	// And the variable still works for a real notification afterwards.
	g_woken = 0;
	CHECK(g_notifier.start([] { opsy::sleep_for(3ms); g_condition.notify_one(); }));
	g_notifier.base_priority(opsy::task_priority::highest);

	CHECK(g_condition.wait_for(500ms) == opsy::cv_status::no_timeout);

	stop_all();
}

OPSY_QEMU_TEST(waiting_with_a_mutex_releases_it_and_takes_it_back)
{
	g_woken = 0;
	g_ready = 0;

	// The waiter holds the mutex, then waits: OpSy must release it atomically
	// with the sleep, or the notifier below could never take it.
	CHECK(g_waiter_a.start([]
	{
		g_isr_lock.lock();
		g_ready = 1;
		(void) g_condition.wait_for(g_isr_lock, 500ms);
		g_woken = 1;
		g_isr_lock.unlock();
	}));
	g_waiter_a.base_priority(opsy::task_priority::highest);

	CHECK(g_ready == 1);
	CHECK(g_woken == 0);

	// If the mutex were still held by the parked waiter, this would block.
	g_isr_lock.lock();
	g_isr_lock.unlock();

	g_condition.notify_one();
	opsy::sleep_for(10ms);
	CHECK(g_woken == 1);

	// And the waiter released it on its way out.
	g_isr_lock.lock();
	g_isr_lock.unlock();

	stop_all();
}

OPSY_QEMU_TEST(wait_until_a_future_deadline_times_out_at_that_deadline)
{
	const auto deadline = opsy::scheduler::now() + 15ms;
	const auto status = g_condition.wait_until(deadline);

	CHECK(status == opsy::cv_status::timeout);
	CHECK(opsy::scheduler::now() >= deadline);
}

OPSY_QEMU_TEST(several_waiters_with_different_timeouts_expire_in_order)
{
	g_woken_a = 0;
	g_woken_b = 0;
	g_woken   = 0;

	// Two timeouts on the same condition variable, inserted out of order into
	// the scheduler's timeout list: the later one is started first. Each
	// records when it woke, as a rank: the verdict is the order, not how much
	// time went by, which on the slow core is mostly starting the tasks.
	CHECK(g_waiter_a.start([] { (void) g_condition.wait_for(40ms); g_woken_a = ++g_woken; }));
	g_waiter_a.base_priority(opsy::task_priority::highest);

	CHECK(g_waiter_b.start([] { (void) g_condition.wait_for(10ms); g_woken_b = ++g_woken; }));
	g_waiter_b.base_priority(opsy::task_priority::highest);

	qemu_test::eventually([] { return g_woken == 2; }, 200ms);
	CHECK(g_woken_b == 1);   // the shorter timeout fired first
	CHECK(g_woken_a == 2);   // the longer one after it

	stop_all();
}


// ─────────────── waiting with each of the two lock types ───────────────────
// cv.wait must accept both an isr_lock and a mutex: the first is released by
// dropping BASEPRI, the second by handing ownership to a waiter. The task
// records which kind it holds before the service call, so the handler reads a
// typed variant rather than guessing from a pointer.

OPSY_QEMU_TEST(waiting_with_a_task_mutex_releases_it_and_takes_it_back)
{
	g_woken = 0;
	g_ready = 0;

	CHECK(g_waiter_a.start([]
	{
		g_task_mutex.lock();
		g_ready = 1;
		(void) g_condition.wait_for(g_task_mutex, 500ms);
		g_woken = 1;
		CHECK(g_task_mutex.is_locked());   // owned again on wake
		g_task_mutex.unlock();
	}));
	g_waiter_a.base_priority(opsy::task_priority::highest);

	CHECK(g_ready == 1);
	CHECK(g_woken == 0);

	// Released while it sleeps, so this must not block.
	CHECK(g_task_mutex.try_lock());
	g_task_mutex.unlock();

	g_condition.notify_one();
	opsy::sleep_for(10ms);
	CHECK(g_woken == 1);
	CHECK(!g_task_mutex.is_locked());   // and released on the way out

	stop_all();
}

OPSY_QEMU_TEST(a_waiter_that_wakes_to_a_taken_mutex_blocks_on_it)
{
	g_woken = 0;
	g_ready = 0;

	CHECK(g_waiter_a.start([]
	{
		g_task_mutex.lock();
		g_ready = 1;
		(void) g_condition.wait_for(g_task_mutex, 500ms);
		g_woken = 1;                       // only once it owns it again
		g_task_mutex.unlock();
	}));
	g_waiter_a.base_priority(opsy::task_priority::highest);
	CHECK(g_ready == 1);

	// Take the mutex ourselves, then notify: waking cannot mean running, the
	// task has to block on the mutex until we release it.
	g_task_mutex.lock();
	g_condition.notify_one();
	opsy::sleep_for(10ms);
	CHECK(g_woken == 0);                   // woken, but blocked on the mutex

	g_task_mutex.unlock();
	opsy::sleep_for(10ms);
	CHECK(g_woken == 1);

	stop_all();
}

OPSY_QEMU_TEST(a_task_mutex_wait_that_times_out_still_takes_the_mutex_back)
{
	g_ready = 0;
	g_woken = 0;

	CHECK(g_waiter_a.start([]
	{
		g_task_mutex.lock();
		g_ready = 1;
		const auto status = g_condition.wait_for(g_task_mutex, 10ms);
		CHECK(status == opsy::cv_status::timeout);
		CHECK(g_task_mutex.is_locked());
		g_woken = 1;
		g_task_mutex.unlock();
	}));
	g_waiter_a.base_priority(opsy::task_priority::highest);
	CHECK(g_ready == 1);

	opsy::sleep_for(30ms);
	CHECK(g_woken == 1);
	CHECK(!g_task_mutex.is_locked());

	stop_all();
}

// A task killed while waiting with an isr_lock never takes the lock back --
// but its record of having released one must not survive the kill. Restarted,
// the same task would otherwise have the lock, and the scheduler's critical
// section, taken back for it the first time it is switched in, by code that
// never asked for either.

OPSY_QEMU_TEST(a_task_killed_while_waiting_with_a_lock_restarts_without_it)
{
	g_ready = 0;
	g_woken = 0;

	CHECK(g_waiter_a.start([]
	{
		g_isr_lock.lock();
		g_ready = 1;
		g_condition.wait(g_isr_lock);
		g_isr_lock.unlock();
	}));
	g_waiter_a.base_priority(opsy::task_priority::highest);
	CHECK(g_ready == 1);

	CHECK(g_waiter_a.kill());
	CHECK(!g_waiter_a.is_started());

	// The same task, now running code that holds nothing. Sleeping is what a
	// held critical section forbids, so it is what shows one is held.
	CHECK(g_waiter_a.start([]
	{
		g_woken = 1;
		opsy::sleep_for(1ms);
		g_woken = 2;
	}));
	g_waiter_a.base_priority(opsy::task_priority::highest);

	qemu_test::eventually([] { return g_woken == 2; }, 50ms);
	CHECK(g_woken == 2);

	// And the lock is free for whoever takes it next.
	g_isr_lock.lock();
	g_isr_lock.unlock();

	stop_all();
}

// The README's "an interrupt handler waking a task": a word of event bits
// under an isr_lock, both the lock and the condition variable at
// os_callable_priority, set by a real handler and taken by a task.

opsy::isr_lock           g_event_lock{ opsy::scheduler::os_callable_priority };
opsy::condition_variable g_events_changed{ opsy::scheduler::os_callable_priority };
uint32_t                 g_events = 0;          // guarded by g_event_lock
std::atomic<uint32_t>    g_events_got = 0;
std::atomic<int>         g_rounds = 0;
uint32_t                 g_event_to_raise = 0;
unsigned                 g_event_irq = qemu_test::no_irq;

void event_irq_handler()
{
	{
		const std::scoped_lock guard{g_event_lock};
		g_events |= g_event_to_raise;
	}
	g_events_changed.notify_one();
}

bool install_event_irq()
{
	if (g_event_irq == qemu_test::no_irq)
		g_event_irq = qemu_test::find_usable_irq();
	if (g_event_irq == qemu_test::no_irq)
		return false;
	opsy::cortex_m::set_priority(g_event_irq, opsy::scheduler::os_callable_priority);
	opsy::cortex_m::set_isr_handler(g_event_irq, &event_irq_handler);
	opsy::cortex_m::enable_interrupt(g_event_irq);
	return true;
}

void raise_event(uint32_t bits)
{
	g_event_to_raise = bits;
	qemu_test::raise(g_event_irq);
	opsy::sleep_for(1ms);
}

void event_consumer()
{
	while (true)
	{
		uint32_t got = 0;
		{
			const std::scoped_lock guard{g_event_lock};
			while ((g_events & 0x3U) == 0)
				g_events_changed.wait(g_event_lock);
			got = std::exchange(g_events, 0U);
		}
		g_events_got.fetch_or(got);
		++g_rounds;
	}
}

OPSY_QEMU_TEST(an_interrupt_handler_wakes_a_task_through_event_bits)
{
	g_events = 0;
	g_events_got = 0;
	g_rounds = 0;
	CHECK(install_event_irq());

	CHECK(g_waiter_a.start(&event_consumer));
	g_waiter_a.base_priority(opsy::task_priority::highest);
	opsy::sleep_for(2ms);
	CHECK(g_rounds == 0);            // nothing raised: waiting

	raise_event(0x1U);
	CHECK(g_rounds == 1);
	CHECK(g_events_got == 0x1U);

	raise_event(0x2U);
	CHECK(g_rounds == 2);
	CHECK(g_events_got == 0x3U);

	stop_all();
}

// The lock masks the handler, so the handler may take it and notify: a handler
// less urgent than the lock as much as one at its level.
OPSY_QEMU_TEST(an_interrupt_handler_less_urgent_than_the_lock_wakes_a_task)
{
	g_events = 0;
	g_events_got = 0;
	g_rounds = 0;
	CHECK(install_event_irq());
	constexpr auto less_urgent = opsy::isr_priority::from_preempt_sub<opsy::preemption_bits>(opsy::opsy_preemption + 2, 0);
	static_assert(less_urgent.masked_value<opsy::preemption_bits>() > opsy::scheduler::os_callable_priority.masked_value<opsy::preemption_bits>());
	opsy::cortex_m::set_priority(g_event_irq, less_urgent);

	CHECK(g_waiter_a.start(&event_consumer));
	g_waiter_a.base_priority(opsy::task_priority::highest);
	opsy::sleep_for(2ms);

	raise_event(0x1U);
	CHECK(g_rounds == 1);
	CHECK(g_events_got == 0x1U);

	opsy::cortex_m::set_priority(g_event_irq, opsy::scheduler::os_callable_priority);
	stop_all();
}

OPSY_QEMU_TEST(an_event_raised_before_the_task_waits_is_not_lost)
{
	g_events = 0;
	g_events_got = 0;
	g_rounds = 0;
	CHECK(install_event_irq());

	raise_event(0x2U);               // before any task waits for it

	CHECK(g_waiter_a.start(&event_consumer));
	g_waiter_a.base_priority(opsy::task_priority::highest);
	opsy::sleep_for(2ms);
	CHECK(g_rounds == 1);            // found it under the lock, did not wait
	CHECK(g_events_got == 0x2U);

	stop_all();
}

} // namespace
