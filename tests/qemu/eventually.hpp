/**
 ******************************************************************************
 * @file    eventually.hpp
 * @brief   Waiting from a case for other tasks to make progress.
 *
 *          Apart from qemu_test.hpp, which startup.cpp includes too and which
 *          therefore names nothing of OpSy's.
 ******************************************************************************
 * @see https://github.com/Otatiaro/OpSy
 ******************************************************************************
 */

#pragma once

#include <opsy.hpp>

namespace qemu_test
{

/**
 * @brief How long @ref eventually sleeps between two looks
 *
 *        Long enough that the tasks it waits for get the core for most of it.
 *        A look and the sleep around it cost the runner a share of every tick
 *        it spans, and on the slow core at -O0 a 1 ms sleep cost most of the
 *        two ticks it spans: a lower task woken right after the switch to it
 *        got no instruction at all, period after period, decided by where
 *        the tick fell and so by the size of the code, not by the scheduler.
 *        Five ticks leave it three or more whatever the phase.
 *
 *        The same holds the other way round: a helper that polls while a
 *        waiter's priority, lent through a mutex, raises it above the runner
 *        sleeps this long too, or it starves the one task that can stop it.
 */
inline constexpr opsy::duration poll_period{5};

/**
 * @brief Waits until @p done holds, looking every @ref poll_period , for at
 *        most @p budget
 *
 *        For a case that waits on other tasks' progress, which they publish in
 *        a variable rather than signal. The verdict is the caller's: it
 *        checks the state afterwards, as it would have without waiting.
 *
 * @return Whether @p done held before the budget ran out
 */
template<typename Predicate>
bool eventually(const Predicate& done, opsy::duration budget)
{
	for (opsy::duration waited{0}; !done(); waited += poll_period)
	{
		if (waited >= budget)
			return false;
		opsy::sleep_for(poll_period);
	}
	return true;
}

} // namespace qemu_test
