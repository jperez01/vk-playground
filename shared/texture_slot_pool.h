#pragma once

#include <cstdint>
#include <optional>

#include "retire_queue.h"

// Chooses slots in the global texture array. The engine writes the descriptors.
class TextureSlotPool {
public:
    explicit TextureSlotPool(int capacity) : capacity(capacity) {}

    // Reuses the oldest released slot the GPU has finished with, else takes a new one. Nothing when every slot is in
    // use or still waiting for the GPU.
    std::optional<int> reserve(uint64_t gpuCompleted) {
        if (const std::optional<int> slot = released.pop(gpuCompleted)) return slot;
        if (used == capacity) return std::nullopt;
        return used++;
    }

    // `retireAt` is the timeline value after which no submit samples the slot.
    void release(int slot, uint64_t retireAt) { released.push(retireAt, slot); }

private:
    int capacity;
    int used{0};  // slots handed out at least once
    RetireQueue<int> released;
};
