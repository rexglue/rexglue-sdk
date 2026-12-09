/**
 * @file        tests/unit/thread_wait_state.h
 * @brief       Reads from the host OS whether a thread sleeps in a wait on a sync object
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/types.h>

namespace rex::test {

/**
 * True when the thread sleeps in a wait on a sync object. On Linux that is a futex wait of a
 * condition variable, which plain mutex waits do not use. On Windows it is a wait on a kernel
 * object, which slim locks do not use. On macOS it is any wait.
 *
 * @param system_thread_id The id GetCallerSystemThreadID returned on the thread.
 * @return True when the OS reports the thread asleep in such a wait.
 */
bool IsThreadWaitingOnObject(u32 system_thread_id);

/**
 * Waits up to 5 seconds until the thread sleeps in a wait on a sync object.
 *
 * @param system_thread_id The id GetCallerSystemThreadID returned on the thread.
 * @return True when it did before the time ran out.
 */
bool WaitUntilThreadWaitsOnObject(u32 system_thread_id);

}  // namespace rex::test
