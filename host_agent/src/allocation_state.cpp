#include "allocation_state.h"

namespace allocation_state {

const char* to_str(AllocationState s) {
    switch (s) {
        case AllocationState::RESERVED:  return "RESERVED";
        case AllocationState::ACTIVE:    return "ACTIVE";
        case AllocationState::RELEASING: return "RELEASING";
        case AllocationState::FAILED:    return "FAILED";
        default:                         return "UNKNOWN";
    }
}

bool is_valid_transition(AllocationState from, AllocationState to) {
    if (from == to) return false;
    switch (from) {
        case AllocationState::RESERVED:
            return to == AllocationState::ACTIVE;
        case AllocationState::ACTIVE:
            return to == AllocationState::RELEASING || to == AllocationState::FAILED;
        case AllocationState::RELEASING:
            return to == AllocationState::ACTIVE; // revert on Node-side free failure
        case AllocationState::FAILED:
            return false; // terminal
        default:
            return false;
    }
}

} // namespace allocation_state
