/**
 * @file        kernel/physical_heap_observer.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

namespace rex::kernel {

/** Called by a physical heap between the change to its parent heap and the change to itself. */
using PhysicalHeapObserver = void (*)();

/**
 * Replaces the observer that PhysicalHeap Release, Decommit and Protect call after they change the
 * parent heap and before they change the view, with the heap locks of the call held.
 *
 * @param observer The observer, or nullptr for none.
 */
void SetPhysicalHeapObserverForTest(PhysicalHeapObserver observer);

}  // namespace rex::kernel
