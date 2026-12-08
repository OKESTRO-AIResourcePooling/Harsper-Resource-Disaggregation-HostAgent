#pragma once

// Explicit per-allocation lifecycle (WBS 6.3, docs/architecture/
// resource-lifecycle-state-machine.md). Replaces the previous
// AllocationInfo.active(bool), which nothing actually read.
//
//   RESERVED --(Node confirms AllocateOnNode)--> ACTIVE
//   RESERVED --(Node rejects / RPC fails)--> [record removed, no FAILED hop --
//                                              nothing was ever really granted]
//   ACTIVE --(FreeResource)--> RELEASING --(Node confirms FreeOnNode)--> [removed]
//   RELEASING --(Node rejects / RPC fails)--> ACTIVE  [revert -- still a valid allocation]
//   ACTIVE --(WBS 7.3 ReportAllocationFailure)--> FAILED --> [removed]
//
// DISCOVERED/AVAILABLE (the target model's pre-allocation pool states) are
// deliberately out of scope -- this codebase tracks pre-allocation capacity
// as pooled counts (NodeInfo.free_memory/gpu_free/...), not as individually
// state-tracked objects, and modeling that is a separate, larger change
// (design doc §2/§4).
enum class AllocationState { RESERVED, ACTIVE, RELEASING, FAILED };

namespace allocation_state {

const char* to_str(AllocationState s);

// True if `from -> to` is one step of the diagram above. Self-transitions
// (from == to) are never valid -- callers that hit this should treat it as
// "nothing to do", not as a transition.
bool is_valid_transition(AllocationState from, AllocationState to);

} // namespace allocation_state
