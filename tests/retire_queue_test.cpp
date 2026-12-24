#include <doctest.h>

#include <cstdint>
#include <memory>
#include <set>
#include <vector>

#include <retire_queue.h>
#include <texture_slot_pool.h>

TEST_CASE("retire queue: an item comes out at its value and not one submit sooner") {
    RetireQueue<int> queue;
    queue.push(12, 7);
    CHECK_FALSE(queue.pop(11));
    CHECK(queue.pop(12) == 7);
    CHECK_FALSE(queue.pop(12));
}

TEST_CASE("retire queue: finished items come out oldest first, the rest stay") {
    RetireQueue<int> queue;
    queue.push(12, 7);
    queue.push(12, 3);
    queue.push(14, 9);
    CHECK(queue.pop(13) == 7);
    CHECK(queue.pop(13) == 3);
    CHECK_FALSE(queue.pop(13));
    CHECK(queue.pop(20) == 9);
}

TEST_CASE("retire queue: holds items that can only be moved") {
    RetireQueue<std::unique_ptr<int>> queue;
    queue.push(1, std::make_unique<int>(5));
    const auto item = queue.pop(1);
    REQUIRE(item);
    CHECK(**item == 5);
}

TEST_CASE("texture slots: slots in use are all different") {
    TextureSlotPool pool(3);
    std::set<int> slots;
    for (int i = 0; i < 3; i++) {
        const auto slot = pool.reserve(0);
        REQUIRE(slot);
        CHECK(*slot >= 0);
        CHECK(*slot < 3);
        slots.insert(*slot);
    }
    CHECK(slots.size() == 3);
}

TEST_CASE("texture slots: a released slot is not reused while the GPU may read it") {
    TextureSlotPool pool(2);
    const auto released = pool.reserve(0);
    REQUIRE(released);
    pool.release(*released, 5);

    const auto other = pool.reserve(4);
    REQUIRE(other);
    CHECK(*other != *released);
    CHECK(pool.reserve(5) == released);
}

TEST_CASE("texture slots: a full pool gives nothing until the GPU finishes with a released slot") {
    TextureSlotPool pool(1);
    const auto slot = pool.reserve(0);
    REQUIRE(slot);
    CHECK_FALSE(pool.reserve(100));

    pool.release(*slot, 101);
    CHECK_FALSE(pool.reserve(100));
    CHECK(pool.reserve(101) == slot);
}

TEST_CASE("texture slots: room tells a load to start, wait or give up") {
    using Room = TextureSlotPool::Room;
    TextureSlotPool pool(4);
    CHECK(pool.room(4, 0) == Room::Now);
    CHECK(pool.room(5, 0) == Room::Never);

    std::vector<int> slots;
    for (int i = 0; i < 3; i++) {
        const auto slot = pool.reserve(0);
        REQUIRE(slot);
        slots.push_back(*slot);
    }
    CHECK(pool.room(1, 0) == Room::Now);
    CHECK(pool.room(2, 0) == Room::Never);  // nothing released, so waiting would not help

    pool.release(slots[0], 5);
    pool.release(slots[1], 6);
    CHECK(pool.room(3, 4) == Room::Later);
    CHECK(pool.room(4, 4) == Room::Never);
    CHECK(pool.room(3, 5) == Room::Later);  // one of the two is back
    CHECK(pool.room(3, 6) == Room::Now);
}

TEST_CASE("texture slots: after room says now, that many slots can be reserved") {
    TextureSlotPool pool(3);
    const auto first = pool.reserve(0);
    REQUIRE(first);
    pool.release(*first, 5);

    REQUIRE(pool.room(3, 5) == TextureSlotPool::Room::Now);
    std::set<int> slots;
    for (int i = 0; i < 3; i++) {
        const auto slot = pool.reserve(5);
        REQUIRE(slot);
        slots.insert(*slot);
    }
    CHECK(slots.size() == 3);
    CHECK_FALSE(pool.reserve(5));
}

TEST_CASE("texture slots: reloading a model many times does not use up the slots") {
    // The GPU runs two submits behind, so at most three loads' slots are taken at once.
    constexpr int kTextures = 10;
    TextureSlotPool pool(3 * kTextures);
    std::vector<int> model;
    for (uint64_t submit = 2; submit < 1000; submit++) {
        for (const int slot : model) pool.release(slot, submit);
        model.clear();
        for (int i = 0; i < kTextures; i++) {
            const auto slot = pool.reserve(submit - 2);
            REQUIRE(slot);
            model.push_back(*slot);
        }
    }
}
