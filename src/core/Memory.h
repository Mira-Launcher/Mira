#pragma once

#include <malloc.h>

namespace mira::core {

// Hands what glibc's heap has freed back to the system. Skipped under ASan and TSan: they replace
// malloc, so glibc's heap holds nothing of Mira's, and walking its stale arenas there crashed.
inline void TrimHeap() {
#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
  malloc_trim(0);
#endif
}

}  // namespace mira::core
