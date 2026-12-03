/**
 ******************************************************************************
 * @file    scheduler.hpp
 * @author  Thomas Legrand
 * @version V0.1
 * @date    01-March-2019
 * @brief   The OpSy scheduler.
 *
 * 			The scheduler is responsible for task switching, timeouts, and
 * 			globally makes the link between all OpSy elements.
 *
 * 			@c task will not run until the @c scheduler is started.
 * 			When the @c scheduler starts, it does NOT return from @c start.
 * 			Instead it starts running the most important @c task or goes to
 * 			idle if there is no @c task ready to run.
 *
 * 			It also offers the @c now method, which returns the @c time_point
 * 			since the @c scheduler started.
 *
 * 			You can iterate over all the @c task currently handled by the
 * 			@c scheduler with @c all_tasks
 *
 ******************************************************************************
 * @copyright Copyright 2019 Thomas Legrand under the MIT License
 *
 * The MIT License (MIT)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 ******************************************************************************
 * @see https://github.com/Otatiaro/OpSy
 ******************************************************************************
 */

#pragma once

#include <climits>
#include <cstddef>
#include <cstdint>
#include "opsy_assert.hpp"
#include <atomic>
#include <concepts>
#include <optional>
#include <type_traits>

#include "config.hpp"
#include "cortex_m.hpp"
#include "embedded_list.hpp"
#include "isr_priority.hpp"
#include "task.hpp"
#include "critical_section.hpp" // NOLINT(misc-header-include-cycle): it includes this header back, after its class, for its destructor
#include "hooks.hpp"

// Declared, not included: the scheduler names them in signatures and lists
// only, and their headers include this one to define the members that call
// into the scheduler.
namespace opsy
{
class mutex;
class isr_lock;
class condition_variable;
}

extern "C" void SysTick_Handler();
extern "C" void PendSV_Handler();
extern "C" void SVC_Handler();

// Defined inline by the asm body of opsy::scheduler::terminate_task in
// scheduler.cpp. Points exactly at the SVC instruction that finalizes a
// task, so frame->lr can target it directly via &opsy_terminate_task_resume
// without any "+ N bytes past the nop" arithmetic. We never call this
// function — only take its address — so its signature here is purely a
// linker-visible declaration; the [[noreturn]] attribute is documentary.
extern "C" [[noreturn]] void opsy_terminate_task_resume();

namespace opsy
{

/**
 * @brief What OpSy needs of a vector table built at compile time to place its handlers in it
 *
 *        Names the exceptions OpSy runs on through @c Table::exception_type,
 *        and fills a slot with @c with<exception, handler>(), returning the
 *        table with that slot filled. SvdGenerator's @c vector_table is one;
 *        OpSy does not know its type, only this.
 */
template<typename Table>
concept vector_table = requires(const Table table)
{
	{ table.template with<Table::exception_type::svcall, ::SVC_Handler>() } -> std::same_as<Table>;
	{ table.template with<Table::exception_type::pendsv, ::PendSV_Handler>() } -> std::same_as<Table>;
	{ table.template with<Table::exception_type::systick, ::SysTick_Handler>() } -> std::same_as<Table>;
};

namespace detail
{

/**
 * @brief The two words of a 64-bit service call argument, as the AAPCS passes it in a register pair
 */
struct word_pair
{
	uint32_t low;
	uint32_t high;
};

/**
 * @brief Splits a 64-bit value into the register pair it travels in, low word first
 */
constexpr word_pair split_words(uint64_t value)
{
	return {.low = static_cast<uint32_t>(value), .high = static_cast<uint32_t>(value >> (sizeof(uint32_t) * CHAR_BIT))};
}

/**
 * @brief Joins a register pair back into the 64-bit value it carries, low word first
 */
constexpr uint64_t join_words(uint32_t low, uint32_t high)
{
	return low | (uint64_t{high} << (sizeof(low) * CHAR_BIT));
}

/**
 * @brief A flag read through @c std::atomic_ref , so the read is generated in place
 * @remark The scheduler's flags are read on every task switch and wake-up,
 *         from a dozen places. At @c -Os GCC takes an inline function that
 *         many callers share out of line to save the bytes, and
 *         @c std::atomic<bool>::load became a call: six instructions and a
 *         branch pair for a byte read. The same operations through
 *         @c std::atomic_ref on a plain byte are what the standard offers
 *         instead; same single-byte flag a debugger watches by address.
 *         The members are @c always_inline for the same reason: GCC takes
 *         them out of line too, @c store among them.
 */
template<typename T>
class inline_atomic
{
public:
	constexpr explicit inline_atomic(T value) noexcept : value_(value) {}

	inline_atomic(const inline_atomic&) = delete("an inline_atomic is a flag read by address, by the scheduler and by a debugger: it stays where it is");
	inline_atomic& operator=(const inline_atomic&) = delete("an inline_atomic is a flag read by address, by the scheduler and by a debugger: it stays where it is");
	inline_atomic(inline_atomic&&) = delete("an inline_atomic is a flag read by address, by the scheduler and by a debugger: it stays where it is");
	inline_atomic& operator=(inline_atomic&&) = delete("an inline_atomic is a flag read by address, by the scheduler and by a debugger: it stays where it is");
	~inline_atomic() = default;

	[[gnu::always_inline]] T load(std::memory_order order) const { return std::atomic_ref<T>(value_).load(order); }
	[[gnu::always_inline]] void store(T value, std::memory_order order) { std::atomic_ref<T>(value_).store(value, order); }
	[[gnu::always_inline]] T exchange(T value, std::memory_order order) { return std::atomic_ref<T>(value_).exchange(value, order); }

private:
	// mutable: a load is a const operation, and libc++ 19 has no atomic_ref<const T>::load.
	alignas(std::atomic_ref<T>::required_alignment) mutable T value_;
};

} // namespace detail

/**
 * @brief The @c scheduler is the OpSy manager, it handles @c task switch, timeouts, etc.
 * @remark You can start @c task before the @c scheduler is started, but they will not be executed until the @c scheduler is started
 */
class scheduler
{
	friend class mutex;

	friend void ::SysTick_Handler();
	friend void ::PendSV_Handler();
	friend void ::SVC_Handler();
	friend void sleep_for(duration delay);
	friend class task_control_block;
	friend class critical_section;
	friend class isr_lock;
	friend class condition_variable;
	template<std::ptrdiff_t LeastMaxValue>
	friend class counting_semaphore;
	template<typename T, std::size_t Capacity>
	friend class queue;

public:

	/**
	 * @brief The Service Call @c isr_priority, it is set to system preemption and most important sub-priority
	 */
	static constexpr auto service_call_priority = isr_priority::from_preempt_sub<preemption_bits>(opsy_preemption, 0);

	/**
	 * @brief The Systick @c isr_priority, it is set to system preemption and least important sub-priority
	 * @remark Any interrupt service routine with priority above this one, or @c mutex locks that locks higher priority, will NOT be able to use any of OpSy features
	 */
	static constexpr auto systick_priority = isr_priority::from_preempt_sub<preemption_bits>(opsy_preemption, cortex_m::min_sub());

	/**
	 * @brief The PendSV @c isr_priority, is it set to the minimum preemption and sub-priority possible
	 * @remark But as soon as it starts, it will lock anything up to the Service Call
	 */
	static constexpr auto pend_sv_priority = isr_priority::from_preempt_sub<preemption_bits>(cortex_m::min_preempt(), cortex_m::min_sub());

	/**
	 * @brief The most urgent @c isr_priority an interrupt handler may call OpSy from
	 *
	 *        The first preemption level below OpSy's own. A handler at OpSy's
	 *        level preempts none of OpSy's exceptions, so it cannot take a
	 *        service call -- an @c SVC raised there escalates to HardFault --
	 *        and it shares the level the scheduler masks to while it works.
	 *        Strictly below is where OpSy may be called from.
	 *
	 *        Masking to this level holds off every handler that may call OpSy
	 *        and nothing of OpSy itself: a service call can still be taken.
	 */
	static constexpr auto os_callable_priority = isr_priority::from_preempt_sub<preemption_bits>(opsy_preemption + 1, 0);

	/**
	 * @brief Starts the @c scheduler
	 * @tparam IdleStackSize Stack size of the @c idle_task in @c stack_item increments
	 * @param idle The @c idle_task to use when the system goes idle. Default is @c default_idle<IdleStackSize>
	 * @param entry The function the idle task should run. Default is @c default_idle_loop (a @c WFI / @c NOP spin)
	 * @remark Templated wrapper that calls @c idle.prepare(entry) and dispatches to @c start_impl.
	 *         Going through @c prepare lets @c idle_task<N> stay zero-initialized (and therefore in @c .bss)
	 *         until the scheduler actually launches.
	 *         Never returns: takes control of the CPU and runs the highest-priority @c task or the idle loop.
	 *         Trying to start the scheduler twice trips an assert.
	 */
	template<std::size_t IdleStackSize = default_idle_stack_size>
	[[noreturn]] static void start(idle_task<IdleStackSize>& idle = default_idle<IdleStackSize>,
	                               code_pointer entry = default_idle_loop)
	{
		idle.prepare(entry);
		start_impl(idle);
	}

	/**
	 * @brief Places the scheduler's three handlers in a vector table built at compile time
	 *
	 *        @c SVC_Handler, @c PendSV_Handler and @c SysTick_Handler, in the
	 *        slots of the service call, PendSV and SysTick. Given to the
	 *        table's @c with(install):
	 *
	 * @code
	 * constexpr auto g_vectors = STM32H563::vector_table<Default_Handler, opsy::hooked_isr>(&_estack, Reset_Handler)
	 *     .with(opsy::scheduler::isrs)
	 *     .with<USART3_IRQn, uart::rx_isr>();
	 * @endcode
	 *
	 * @remark Each slot is filled with @c with<>: on a table that refuses an
	 *         occupied slot, as SvdGenerator's does, a handler already there
	 *         does not compile, whoever put it there. @c start checks the three are in the table it runs on, whichever
	 *         way they got there.
	 */
	static constexpr auto isrs = []<vector_table Table>(const Table& table) -> Table
	{
		using exception = Table::exception_type;
		return table.template with<exception::svcall, ::SVC_Handler>()
		            .template with<exception::pendsv, ::PendSV_Handler>()
		            .template with<exception::systick, ::SysTick_Handler>();
	};

private:

	/**
	 * @brief The non-template body of @c start
	 * @remark Defined in @c scheduler.cpp; the template wrapper above is the
	 *         single public entry point so users keep calling
	 *         @c scheduler::start as before.
	 */
	[[noreturn]] static void start_impl(idle_task_control_block& idle);

public:

	/**
	 * @brief Gets a read only reference to the @c embedded_list of @c task currently active
	 * @return A read only reference to the @c embedded_list of @c task currently active
	 */
	static const embedded_list<task_control_block, task_lists::handle>& all_tasks()
	{
		assert(is_started());
		assert(is_os_callable()); // the list can be mid-update under an ISR above OpSy
		return all_tasks_;
	}

	/**
	 * @brief Gets the current @c time_point
	 * @return The current @c time_point
	 */
	static time_point now()
	{
		assert(is_started()
			&& cortex_m::current_priority().value_or(cortex_m::lowest_priority).value() >= systick_priority.value());

		// ticks_ is 64 bits, which is two ldr on Cortex-M, and SysTick — the only
		// writer — can land between them: when the low word wraps (every ~49.7
		// days at 1 ms) the two halves come from different values and the result
		// is torn. std::atomic<time_point> is not an option: atomic<uint64_t> is
		// not lock-free on any target in the matrix (checked on m3/m4/m7/m33), so
		// it would call into libatomic from an ISR.
		//
		// Masking SysTick for the duration of the read is the whole fix, and it
		// can only ever raise the mask: the assert above already requires the
		// caller to be running no higher than systick_priority. set_basepri
		// carries a "memory" clobber, which also stops the compiler from caching
		// ticks_ in a register across the read — the reason a spin such as
		// while (now() < deadline) {} could never terminate at -O2. The same
		// spin is why the mask is lowered with the barrier: the architecture
		// guarantees a tick in only after one, and this must count it.
		const auto previous = cortex_m::set_basepri(systick_priority);
		const auto value = ticks_;
		cortex_m::set_basepri(previous);
		return value;
	}

	/**
	 * @brief The task whose context is on the core, or @c nullptr when idle or before the start
	 * @remark A task that blocks stays the current one until PendSV switches
	 *         away from it. Exposed for @c mutex , which needs to know who is acquiring.
	 *         @c always_inline : one load, smaller than the call GCC emits at
	 *         @c -Os once enough callers use it.
	 */
	[[nodiscard, gnu::always_inline]] static task_control_block* current_task()
	{
		return state_.current_task_.load(std::memory_order_relaxed);
	}

	/**
	 * @brief The task elected by @c do_switch but not yet switched to
	 * @remark @c nullptr with PendSV pended means the switch goes to idle. The
	 *         elected task stays in @c ready_ , as the running one does. It may
	 *         be the running task itself, when an election kept it: a PendSV
	 *         already entered then restores the context it saves.
	 */
	[[nodiscard]] static task_control_block* next_task()
	{
		return state_.next_task_.load(std::memory_order_relaxed);
	}

	/**
	 * @brief Whether the caller is running at a level where OpSy may be entered
	 *
	 *        OpSy deliberately leaves the priority levels above its own free
	 *        for latency-critical interrupt handlers — they preempt the
	 *        scheduler itself, which is the point. The price is that such a
	 *        handler can interrupt OpSy at an arbitrary instruction, with its
	 *        lists half-stitched and its globals mid-update, so it must not
	 *        call into OpSy at all.
	 *
	 *        The service calls are protected by the hardware: an @c SVC issued
	 *        from a handler at or above OpSy's preemption level escalates
	 *        straight to HardFault. Everything that does not go through an
	 *        @c SVC — this function, @ref now , the accessors — has no such
	 *        protection, and asserts on this instead.
	 *
	 * @return @c true from a task, or from a handler at or below
	 *         @c os_callable_priority -- strictly below OpSy's preemption
	 *         level
	 *
	 * @remark Thread mode reports no priority at all, which is the lowest
	 *         there is, so a task always passes.
	 */
	[[nodiscard]] static bool is_os_callable()
	{
		return cortex_m::current_priority()
			.value_or(cortex_m::lowest_priority)
			.masked_value<preemption_bits>()
			>= os_callable_priority.masked_value<preemption_bits>();
	}

	/**
	 * @brief Whether @c scheduler::start has handed the core to its tasks
	 * @return @c true once the first context switch is pended, @c false before
	 * @remark What may be done to a task before that -- start it, set its
	 *         priority or its name -- is in the README, under starting up.
	 *         The rest of the API asserts on this: before start there is no
	 *         task to switch from, and the service call a @c kill or a sleep
	 *         issues has no handler of OpSy's to land in.
	 */
	[[nodiscard]] static bool is_started()
	{
		return state_.is_started_.load(std::memory_order_relaxed);
	}

	/**
	 * @brief Try to get a valid @c critical_section from the @c scheduler
	 * @return A @c critical_section with state @c true if possible, @c false otherwise (already in critical section)
	 * @remark Use this only for @c task to @c task synchronization, prefer @c mutex for a more generic synchronization (uses @c isr_priority to sychronize with interrupt service routines)
	 */
	[[nodiscard]] static opsy::critical_section try_critical_section()
	{
		return opsy::critical_section(critical_section_begin());
	}

	/**
	 * @brief Opens the critical section, unless it is open already
	 * @return @c true if this call opened it, and its caller has to close it with @ref critical_section_end
	 * @remark The pair behind @ref try_critical_section , for a holder that keeps
	 *         the state itself: @c isr_lock . Prefer the object.
	 */
	[[nodiscard]] static bool critical_section_begin()
	{
		assert(is_os_callable()); // an ISR above OpSy must not touch the scheduler

		// A single read-modify-write, not a load followed by a store: SysTick can
		// land between the two and switch to a task that takes the section for
		// itself, after which both tasks believe they hold it and the first
		// release clears the flag for both.
		if (state_.critical_section_.exchange(true, std::memory_order_relaxed)) // was already in critical section, iterative is OK but the new object is invalid, meaning the critical section is ended only when the first (the only valid) object is released
			return false;

		hook::enter_critical_section();
		return true;
	}

	/**
	 * @brief Closes the critical section @ref critical_section_begin opened
	 * @remark Switches to the task that became ready meanwhile, if any.
	 */
	static void critical_section_end()
	{
		assert(state_.critical_section_.load(std::memory_order_relaxed) == true); // should be in critical section
		state_.critical_section_.store(false, std::memory_order_relaxed);
		hook::exit_critical_section();
		if (state_.may_need_switch_.load(std::memory_order_relaxed))
			trigger_soft_switch();
	}

private:

	enum class service_call_number
		: uint8_t
		{
			// No mutex entry here: lock/unlock mask BASEPRI and call do_switch
			// directly. A service call is only needed when the operation has
			// to touch the caller's stack frame — see docs/architecture.md.
			terminate, sleep, context_switch, wait,
	};

	// All flags / pointers below are read or written from both task and ISR
	// context (PendSV, SysTick, SVC). We keep them as std::atomic<...> with
	// memory_order_relaxed, matching the rest of OpSy (see task::active_):
	// single-core Cortex-M makes the underlying word load/store atomic for
	// free, the only thing relaxed atomics buy us — and the only thing we
	// need — is preventing the compiler from caching them in registers across
	// SVC / PendSV / function calls. Stronger orders would just add DMBs that
	// are unnecessary on a uniprocessor.
	static time_point ticks_;
	static embedded_list<task_control_block, task_lists::handle> all_tasks_;
	static embedded_list<task_control_block, task_lists::timeout> timeouts_;
	static embedded_list<task_control_block, task_lists::waiting> ready_;

	// Every mutex currently held, by anyone. Mutexes have no global
	// enumeration of their own the way tasks have all_tasks_, and both
	// releasing a dead task's mutexes and recomputing an inherited priority
	// need to walk what a task holds. Membership here is exactly
	// `owner_ != nullptr`.
	static embedded_list<mutex, mutex> locked_mutexes_;
	/**
	 * @brief What a switch reads and writes, one object so that PendSV and
	 *        do_switch address all of it from one base register
	 * @remark Layout the GDB scenarios read by address (tests/gdb):
	 *         current_task_ +0, next_task_ +4, idle_ +8,
	 *         is_started_ +12, idling_ +13, may_need_switch_ +14,
	 *         critical_section_ +15.
	 */
	struct state
	{
		std::atomic<task_control_block*> current_task_{nullptr};
		std::atomic<task_control_block*> next_task_{nullptr};
		std::atomic<idle_task_control_block*> idle_{nullptr};
		detail::inline_atomic<bool> is_started_{false};
		detail::inline_atomic<bool> idling_{false};
		detail::inline_atomic<bool> may_need_switch_{false};
		detail::inline_atomic<bool> critical_section_{false};
	};
	static state state_;

	static void add_task(task_control_block& task)
	{
		hook::task_added(task);

		{
			// Called straight from task context by task_control_block::start_impl,
			// so SysTick can land in the middle of these two list mutations and run
			// its own ready_.insert_when on a half-stitched list -- losing a task or
			// closing the links into a cycle. The mask is released before
			// trigger_soft_switch, which asserts BASEPRI is clear (and is therefore
			// why the caller cannot simply hold the lock across the whole thing).
			const auto previous = cortex_m::exchange_basepri(service_call_priority);
			all_tasks_.push_front(task);
			ready_.insert_when(task_control_block::priority_is_lower{}, task);
			cortex_m::exchange_basepri(previous);
		}

		if(is_started())
			trigger_soft_switch();
	}

	static void terminate_task(task_control_block* task);

	static void trigger_soft_switch()
	{
		const auto previous = cortex_m::exchange_basepri(service_call_priority);
		state_.may_need_switch_.store(false, std::memory_order_relaxed);
		assert(previous.value() == 0); // there is no reason to call this being in a mutex
		do_switch(); // do the actual switch
		cortex_m::exchange_basepri(previous); // PendSV, if pended, is taken within a few instructions
	}

	static __attribute__((always_inline)) void trigger_hard_switch()
	{
		// "memory" clobber: the SVC enters the scheduler which may modify the
		// task's frame on the PSP and any global it touches (state_.current_task_,
		// state_.next_task_, ready_, ...). Without this clobber the compiler would be
		// free to keep stale globals/locals in registers across the call —
		// invisible at -Og but a real bug at -O2/-O3/LTO.
		asm volatile("svc %[immediate]" : : [immediate] "I" (service_call_number::context_switch) : "memory");
	}

	/** @brief Orders the timeout list; a type for the reason @c task_control_block::priority_is_lower is one */
	struct wakeup_after
	{
		constexpr bool operator()(const task_control_block& left, const task_control_block& right) const
		{
			assert(left.wait_until_.has_value() && right.wait_until_.has_value());
			return left.wait_until_.value_or(startup) < right.wait_until_.value_or(startup);
		}
	};

	static bool do_switch();

	/** @brief The running context keeps the core: cancels a switch still pending, returns @c false */
	static bool stay();

	/**
	 * @brief Whether the last election still holds for @c ready_ as it is
	 * @remark What an operation that skips @c do_switch relies on, and
	 *         asserts in debug: the front of @c ready_ is running, or is
	 *         elected with PendSV pending, or the election waits for the
	 *         scheduler's critical section to end. Every change to @c ready_
	 *         is followed by an election, so an operation that changed
	 *         nothing in it finds it standing. An equal right behind the
	 *         running task does not unsettle it: its turn comes at the next
	 *         election, not at every operation.
	 */
	[[nodiscard]] static bool election_stands()
	{
		if (!is_started() || ready_.empty() || state_.may_need_switch_.load(std::memory_order_relaxed))
			return true;
		const auto* front = &ready_.front();
		return front == state_.current_task_.load(std::memory_order_relaxed)
			|| front == state_.next_task_.load(std::memory_order_relaxed);
	}

	/** @remark Defined in scheduler.cpp, the only caller: it needs condition_variable complete. */
	static void __attribute__((always_inline)) systick_handler();

	static uint64_t pend_sv_handler(uint32_t* psp);
	static void service_call_handler(detail::stack_frame* frame, service_call_number parameter, bool is_thread);

	// The service calls that take arguments, one each, decoded from the
	// registers by service_call_handler. Each returns whether it pended a switch.
	// Inline: service_call_handler is their only caller, which takes them in
	// rather than call them on the way to a switch.
	static inline bool terminate_call(task_control_block& task);
	static inline bool sleep_call(duration delay);
	static inline bool wait_call(condition_variable& condition, duration timeout);

	/**
	 * @brief Records @p task as waiting, from now until @p deadline if there is one, and fires the hooks
	 * @remark The first half of a wait, shared by @ref wait_call and @ref wait_masked .
	 */
	static inline void start_waiting(task_control_block& task, condition_variable& condition, std::optional<time_point> deadline);

	/**
	 * @brief Queues the running @p task on @p condition and switches away from it
	 * @return Whether a switch was pended
	 * @remark The second half of a wait, once the lock it released, if any, is released.
	 */
	static inline bool suspend_waiting(task_control_block& task, condition_variable& condition);

	/**
	 * @brief Suspends the calling task on @p condition , until a notification
	 *
	 *         A wait without a service call, as @c mutex::lock blocks: called
	 *         from a task masked to @c service_call_priority , with nothing
	 *         recorded to release. The task leaves @c ready_ here and keeps
	 *         running until its caller lowers the mask, which is where PendSV
	 *         switches away from it; it resumes there once woken, and reads
	 *         how the wait ended from @c task_control_block::wait_timed_out .
	 */
	static void wait_masked(condition_variable& condition);

	/**
	 * @brief Suspends the calling task on @p condition , until a notification or @p deadline
	 * @return @c false , without waiting, if @p deadline has already passed
	 * @remark As the overload without a deadline otherwise.
	 */
	static bool wait_masked(condition_variable& condition, time_point deadline);

	/**
	 * @brief Either overload, by whether there is a deadline
	 * @return @c false , without waiting, if @p deadline has already passed
	 * @remark Inline, so that the optional never crosses a call: passed by
	 *         value, an empty one is cleared in memory and copied, about
	 *         thirty instructions on every wait without a deadline.
	 */
	static bool wait_masked(condition_variable& condition, std::optional<time_point> deadline)
	{
		if (deadline.has_value())
			return wait_masked(condition, *deadline);
		wait_masked(condition);
		return true;
	}

	/**
	 * @brief The running task, checked fit to wait by masking
	 */
	static inline task_control_block& masked_waiter();
	/**
	 * @brief Records @p task as the owner of @p target
	 * @remark The two sides of taking a mutex, in one place so they cannot
	 *         drift: the owner pointer, and membership of locked_mutexes_.
	 *         Must be called with the critical section held.
	 */
	static void take_mutex(mutex& target, task_control_block& task);

	/**
	 * @brief Records @p task as blocked on @p target and pays the priority donation
	 * @remark One place for the three steps, so the two callers — a contended
	 *         lock, and waking to a mutex someone else took — cannot drift on
	 *         the order they fire the hook and the inheritance in.
	 */
	static void block_on(mutex& target, task_control_block& task);

	/**
	 * @brief Takes the running @p task out of @c ready_ as it blocks
	 * @remark Before it joins the list it blocks on: a condition variable's or
	 *         a mutex's waiters share the node @c ready_ uses.
	 */
	static void leave_ready(task_control_block& task)
	{
		ready_.erase(task);
	}

	/**
	 * @brief Releases @p target , handing it straight to its highest-priority waiter
	 * @remark Shared by the unlock service call and by a condition variable
	 *         wait, which has to release the mutex it was given so another
	 *         task can take it while this one sleeps. The waiter is made the
	 *         owner here rather than left to race for it, so a task woken from
	 *         a mutex owns it the moment it runs.
	 * @return Whether an election is due: a waiter was made ready, or the
	 *         owner's priority dropped and moved it. When none is, @c ready_
	 *         is as it was and the last election stands; @c do_switch would
	 *         only hand the core to an equal behind the owner, a turn this
	 *         release does not give.
	 */
	[[nodiscard]] static bool release_mutex(mutex& target, task_control_block& owner);

	/**
	 * @brief Puts a task woken from a condition variable back where it belongs,
	 *        re-acquiring the mutex it waited with, or blocking on it
	 * @param reason What woke it, for the hook
	 */
	static void resume_waiter(task_control_block& task, wake_reason reason);

	/**
	 * @brief Wakes the first task waiting on @p condition , if any, and asks
	 *        for a switch when it outranks what runs
	 * @remark Choosing the task and taking it off the waiting list happen
	 *         under OpSy's own level, masked here: the caller holds the
	 *         condition's lock, which masks the handlers that may call OpSy
	 *         but not SysTick, where a wait's deadline expires. A tick landing
	 *         between the two would see a task whose deadline passed and make
	 *         it ready, then this would make it ready a second time: a node
	 *         linked into a list twice points at itself, and the next
	 *         insertion walks it forever. tests/gdb/timeout_notify_race.gdb
	 *         puts the tick there.
	 */
	static void wake_one(condition_variable& condition);

	/**
	 * @brief Wakes every task waiting on @p condition , under the same mask as @ref wake_one
	 */
	static void wake_all(condition_variable& condition);

	/**
	 * @brief Ends @p task 's wait on @p condition with @c no_timeout : clears
	 *        the wait and its deadline, and puts the task back where it
	 *        belongs
	 * @remark Under OpSy's own level, the task already off the waiting list.
	 *         Does not ask for the switch: the callers do, once.
	 */
	static void wake(task_control_block& task, condition_variable& condition);

	/**
	 * @brief Highest-priority task currently blocked on @p target , or @c nullptr
	 * @remark Derived by walking all_tasks_ rather than kept in a per-mutex
	 *         list, so the relation lives in exactly one place
	 *         (@c task::blocked_on_ ). all_tasks_ is a handful of entries on
	 *         any real system, and this only runs on unlock with contention.
	 */
	static const task_control_block* highest_waiter(const mutex& target);

	/**
	 * @brief Moves @p task to where its current priority belongs in whichever
	 *        list it is queued in -- @c ready_ or a condition variable's waiters
	 * @remark For a priority that changed while the task was queued. A task in
	 *         neither list -- running, elected, blocked on a mutex, or asleep --
	 *         is left alone: nothing orders those by priority.
	 */
	static void requeue(task_control_block& task);

	/**
	 * @brief Recomputes @p task 's effective priority from its base one and
	 *        every task waiting on a mutex it holds
	 *
	 * @warning Does not move the task in the list it is queued in. Callers
	 *          either know it is not queued (it is the one running), or call
	 *          @ref requeue — @c update_priority and a kill do.
	 * @remark This is the other half of priority inheritance: raising happens
	 *         when a waiter arrives, this restores the right level when a
	 *         mutex is released — which may still be an inherited one, if the
	 *         task holds another contended mutex.
	 */
	static void recompute_priority(task_control_block& task);

	/**
	 * @brief Raises @p owner to at least @p priority, following the chain of
	 *        blocked_on_ so a transitive holder is raised too
	 */
	static void inherit_priority(task_control_block& owner, task_priority priority);

	/**
	 * @brief Sets the effective priority of @p task , and reports it through
	 *        @c hook::task_priority_changed when it moves
	 * @warning Does not move the task in the list it is queued in, as
	 *          @ref recompute_priority .
	 */
	static void set_effective_priority(task_control_block& task, task_priority priority);

	/**
	 * @brief Releases every mutex held by @p task, waking the waiters
	 * @return @c true if at least one task was made runnable
	 */
	static bool release_all_mutexes(task_control_block& task);

	/**
	 * @brief Gives a just-released mutex to its highest-priority waiter
	 * @return @c true if a task was made runnable
	 */
	static bool hand_over(mutex& released);
	static void update_priority(task_control_block& task, task_priority new_priority);
};

/**
 * @brief Releases the critical section lock if this handle is the valid owner
 * @remark Defined here rather than in critical_section.hpp: it calls into the
 *         scheduler, which holds critical sections by value.
 */
inline critical_section::~critical_section()
{
	if (valid_)
		scheduler::critical_section_end();
}

}
