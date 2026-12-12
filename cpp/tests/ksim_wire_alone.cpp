// Compile check: ksim/net/wire.hpp stands alone with <cstdint> only (kenshi-k16.15.2). Nothing may be included before it.
#include "ksim/net/wire.hpp"

static_assert(ksim::simlink::kProtocol >= 1, "wire.hpp is self-contained");
