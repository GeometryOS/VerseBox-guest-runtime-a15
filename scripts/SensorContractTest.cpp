// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 VerseBox contributors

#include "SensorSample.h"
#include "Broker.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <limits>

namespace a10binder {

// A callback can still be in the process queue when its sender drops the last handle.
class BrokerDispatchTest {
public:
    static void queuedCallback() {
        Broker b;
        b.processes.emplace(1, Process{1, 10, 101, 1000});
        b.processes.emplace(2, Process{2, 20, 102, 1000});
        b.connections.emplace(10, Connection{-1, {}, 1});
        b.connections.emplace(20, Connection{-1, {}, 2});
        b.nextId = 100;
        auto& owner = b.connections.at(20);
        b.nodes.emplace(3, Node{3, 2, 20, 0x1000, 0x2000, 0});
        auto& node = b.nodes.at(3);
        auto handle = b.importHandle(1, 3);
        b.processes.at(1).handles.at(handle).strong = 1;
        b.adjust(3, true, 1);
        assert(node.heldStrong && node.heldWeak);
        for (auto code : {BC_INCREFS_DONE, BC_ACQUIRE_DONE}) {
            Packet ack;
            ack.header.command = code;
            ack.append(binder_ptr_cookie{node.ptr, node.cookie});
            assert(b.command(20, std::move(ack)) == 0);
        }
        owner.queue.clear();
        for (int i = 0; i < 2; ++i) {
            Packet call;
            call.header.command = BC_TRANSACTION;
            binder_transaction_data tx{};
            tx.target.handle = handle;
            tx.code = 1;
            tx.flags = TF_ONE_WAY | TF_ACCEPT_FDS;
            call.append(tx);
            assert(b.transact(10, std::move(call)) == 0);
        }
        Packet drop;
        drop.header.command = BC_RELEASE;
        drop.append(handle);
        assert(b.command(10, std::move(drop)) == 0);
        b.collectDeadNodes();
        assert(node.strong == 2 && node.asyncQueue.size() == 1);
        auto& queue = b.processes.at(2).queue;
        for (int left = 2; left > 0; --left) {
            assert(owner.queue.empty() && node.heldStrong);
            assert(queue.size() == 1 && queue.front().header.command == BR_TRANSACTION);
            auto id = queue.front().header.token;
            queue.pop_front();
            assert(b.freeBuffer(1, id) == EINVAL && node.strong == left);
            assert(b.freeBuffer(2, id) == 0 && node.strong == left - 1);
            assert(b.freeBuffer(2, id) == EINVAL);
        }
        assert(!node.heldStrong && !node.asyncBusy && b.buffers.empty());
        assert(owner.queue.size() == 2 && owner.queue.front().header.command == BR_RELEASE);
        assert(owner.queue.back().header.command == BR_DECREFS);
        b.collectDeadNodes();
        assert(b.nodes.empty());
    }
};
}  // namespace a10binder

struct WireSample {
    int length, fields = 0, floats = 0;
    bool get64(int64_t* value) { *value = 12345; return true; }
    bool get(int32_t* value) {
        const int header[] = {5, 4, 3, length};
        *value = header[fields++];
        return true;
    }
    bool getFloat(float* value) { *value = 1.5f; return ++floats <= 3; }
};

int main() {
    using namespace a15sensors;
    a10binder::BrokerDispatchTest::queuedCallback();
    Sample sample{};
    WireSample good{3}, truncated{4}, tooMany{17};
    assert(sample.read(good) && sample.valid() && sample.timestamp == 12345);
    assert(!sample.read(truncated) && !sample.read(tooMany));
    for (auto type : {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 19, 20, 27, 35}) {
        sample.type = type;
        sample.values[0] = 1;
        sample.count = format(type) == Format::Uncalibrated ? 6 :
                       format(type) == Format::Rotation ? 5 :
                       format(type) == Format::Vec4 ? 4 :
                       format(type) == Format::Vec3 ? 3 : 1;
        assert(sample.valid());
        sample.count--;
        assert(!sample.valid());
    }
    sample.type = 0;
    sample.count = 0;
    assert(sample.valid());
    sample.type = 33171005;
    sample.count = 1;
    assert(!sample.valid());
    sample.type = 19;
    for (float invalid : {-1.f, 1.5f, 0x1p63f, std::numeric_limits<float>::infinity()}) {
        sample.values[0] = invalid;
        assert(!sample.valid());
    }
    std::puts("sensor_contract_ok=1");
}
