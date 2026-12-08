/* RX_VK_COMPUTE_WAIT's reading (no GPU, no renderer): desk-tested. */
#pragma once

#include <cstdlib>

namespace agvk::computewait {

// (RX_VK_COMPUTE_WAIT: unset, empty or "0" off; any other number on, as the other knobs. Off is the default: a compute
// program's pipeline build stalls the frame while a dispatch waits for it)
inline bool on(const char* value) {
    return value && std::atoi(value) != 0;
}

} // namespace agvk::computewait
