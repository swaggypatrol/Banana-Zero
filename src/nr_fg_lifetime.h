#pragma once

#include <cstdint>

// CPU restoration, completion of the scene producer and completion of
// the last FG consumer are three independent conditions. The same test
// gates both reuse and final disposal. A missing marker is never a pass.
struct NrFGUse
{
    uint64_t writer{};
    unsigned stamp{};
    bool prepared{}, busy{};

    template<class Landed>
    bool Returned(const void* mapped, Landed landed) const
    {
        if (busy || (prepared && !landed(writer))) return false;
        return !stamp || (mapped && *static_cast<volatile const uint32_t*>(mapped) == stamp);
    }
};
