#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <utility>

// Items waiting for the GPU's timeline to reach a value. Push with values that never decrease: only the oldest item is
// checked.
template <typename T>
class RetireQueue {
public:
    void push(uint64_t retireAt, T item) { entries.push_back({retireAt, std::move(item)}); }

    // The oldest item, once the GPU has reached its value.
    std::optional<T> pop(uint64_t gpuCompleted) {
        if (entries.empty() || entries.front().retireAt > gpuCompleted) return std::nullopt;
        std::optional<T> item(std::move(entries.front().item));
        entries.pop_front();
        return item;
    }

    size_t size() const { return entries.size(); }
    void clear() { entries.clear(); }

private:
    struct Entry {
        uint64_t retireAt;
        T item;
    };
    std::deque<Entry> entries;
};
