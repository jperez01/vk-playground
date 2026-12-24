#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "retire_queue.h"

// Chooses slots in the global texture array. The engine writes the descriptors.
class TextureSlotPool {
public:
    explicit TextureSlotPool(int capacity) : capacity(capacity) {}

    enum class Room {
        Now,    // `reserve` will succeed for all of them
        Later,  // enough once the GPU finishes with the released slots
        Never,  // not until more slots are released
    };

    // Whether `count` more slots can be reserved.
    Room room(int count, uint64_t gpuCompleted) {
        collect(gpuCompleted);
        const int now = capacity - used + static_cast<int>(ready.size());
        if (count <= now) return Room::Now;
        return count <= now + static_cast<int>(released.size()) ? Room::Later : Room::Never;
    }

    // Reuses a released slot the GPU has finished with, else takes a new one. Nothing when every slot is in use or
    // still waiting for the GPU.
    std::optional<int> reserve(uint64_t gpuCompleted) {
        collect(gpuCompleted);
        if (!ready.empty()) {
            const int slot = ready.back();
            ready.pop_back();
            return slot;
        }
        if (used == capacity) return std::nullopt;
        return used++;
    }

    // `retireAt` is the timeline value after which no submit samples the slot.
    void release(int slot, uint64_t retireAt) { released.push(retireAt, slot); }

private:
    void collect(uint64_t gpuCompleted) {
        while (const std::optional<int> slot = released.pop(gpuCompleted)) ready.push_back(*slot);
    }

    int capacity;
    int used{0};                // slots handed out at least once
    RetireQueue<int> released;  // the GPU may still read these
    std::vector<int> ready;     // the GPU has finished with these
};
