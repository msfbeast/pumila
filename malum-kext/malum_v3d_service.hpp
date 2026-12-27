#pragma once
/* MalumV3DAccelerator (IOService) + IOAccelV3DUserClient (IOUserClient). */

#include <stdint.h>

namespace malum::v3d_svc {

bool can_access_scanout() noexcept;
bool register_service() noexcept;
// Without a V3D: the Metal device for a plug-in that draws with the CPU. Its user client refuses every GPU request.
bool register_cpu_service() noexcept;
void update_perf_stats() noexcept;
// The GPU worked `busy_us` for the client `owner`.
void charge_client(uintptr_t owner, uint64_t busy_us) noexcept;

} // namespace malum::v3d_svc
