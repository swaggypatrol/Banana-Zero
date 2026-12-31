#pragma once

#include <atomic>
#include <cstdint>

// A negative filter for optional SL callbacks. They must not take the render lock just to
// discover that their recording is unrelated. An address is an opaque identity only.
// Concurrent publication can lose a probe. A positive result still requires every normal
// list epoch, source, frame, resource and state check under the render lock.
class NrObserverGate
{
    std::atomic<uintptr_t> command{}, scene{};
    std::atomic<uint64_t> key{};
    std::atomic<unsigned> thread{};

    static uint64_t Key(unsigned frame, unsigned viewport) { return (uint64_t(frame) << 32) | viewport; }

public:
    std::atomic<uint64_t> rejectedTags{}, unpairedFG{};

    void Begin(uintptr_t list, unsigned frame, unsigned viewport, unsigned ownerThread)
    {
        scene.store(0, std::memory_order_release);
        thread.store(ownerThread, std::memory_order_relaxed);
        key.store(Key(frame, viewport), std::memory_order_relaxed);
        command.store(list, std::memory_order_release);
    }
    void Clear() { Begin(0, 0, 0, 0); }
    bool Tag(uintptr_t list, unsigned frame, unsigned viewport, bool numbered = true)
    {
        if (list && command.load(std::memory_order_acquire) == list)
        {
            const uint64_t k = key.load(std::memory_order_relaxed);
            if (numbered ? k == Key(frame, viewport) : unsigned(k) == viewport)
                return true;
        }
        rejectedTags.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // The paired-surface path allows a different list but only on the SR recording thread.
    bool Direct(unsigned tid) const { return tid && tid == thread.load(std::memory_order_relaxed); }
    void PublishScene(uintptr_t id) { scene.store(id, std::memory_order_release); }
    uintptr_t Scene() const { return scene.load(std::memory_order_acquire); }
};
