/*
 * Copyright 2026-present ScyllaDB
 */

/*
 * SPDX-License-Identifier: LicenseRef-ScyllaDB-Source-Available-1.1
 */

// PROTOTYPE: group commit of strongly consistent writes. While a raft group has
// max_in_flight batches pending in add_entry(), new writes queue here. When a batch
// commits, the first queued coordinator takes the timestamps, freezes the queued
// writes and appends them as one write_batch entry, without suspending.

#pragma once

#include <array>
#include <deque>
#include <exception>
#include <optional>
#include <variant>
#include <seastar/core/abort_source.hh>
#include <seastar/core/future.hh>
#include <seastar/core/shared_ptr.hh>
#include <seastar/util/noncopyable_function.hh>
#include "mutation/mutation.hh"
#include "mutation/timestamp.hh"

namespace service::strong_consistency {

struct write_batch_config {
    bool enabled = false;
    // Petr Gusev's variant from the PR 29005 review: the first queued write yields once,
    // then appends everything queued. No limit on entries in flight, no idle fast path.
    bool yield_mode = false;
    unsigned max_in_flight = 1;
    unsigned max_writes = 256;
    // Below raft_max_command_size (100 KB), leaving room for the entry's own framing.
    size_t max_bytes = 64 * 1024;
};

// Read once from SCYLLA_SC_BATCH, SCYLLA_SC_BATCH_MODE (group or yield),
// SCYLLA_SC_BATCH_IN_FLIGHT, SCYLLA_SC_BATCH_MAX_WRITES and SCYLLA_SC_BATCH_MAX_BYTES.
const write_batch_config& get_write_batch_config();

struct batched_write {
    enum class outcome { committed, retry, flush };
    // Owned by the coordinator; used only while the write is queued and not cancelled.
    seastar::noncopyable_function<mutation(api::timestamp_type)>* gen = nullptr;
    // Encoded into a batch.
    bool taken = false;
    // The coordinator gave up on the write before it was taken; skip it.
    bool cancelled = false;
    // Engaged while the coordinator waits for an outcome. Emplaced, not assigned, so a
    // wait does not move a promise.
    std::optional<seastar::promise<outcome>> done;
    // The coordinator's abort source, subscribed while it waits. Kept here so the callback
    // captures a plain pointer and the wait needs no coroutine frame.
    seastar::optimized_optional<seastar::abort_source::subscription> abort_sub;
    // An outcome that arrived while the coordinator was not waiting.
    std::optional<std::variant<outcome, std::exception_ptr>> stored;

    // Never called from the abort callback, so it may drop the subscription.
    void resolve(outcome o) noexcept {
        abort_sub = {};
        if (done) {
            done->set_value(o);
            done.reset();
        } else if (o != outcome::flush || !stored) {
            stored = o;
        }
    }
    void fail(std::exception_ptr ex) noexcept {
        if (done) {
            done->set_exception(std::move(ex));
            done.reset();
        } else {
            stored = std::move(ex);
        }
    }
};

struct batch_size_stats {
    uint64_t batches = 0;
    uint64_t writes = 0;
    uint64_t max = 0;
    // Batches of 1, 2, 3-4, 5-8, 9-16, 17-32, 33-64, 65+ writes.
    std::array<uint64_t, 8> buckets{};
    void add(size_t n);
};

struct write_batcher {
    std::deque<seastar::lw_shared_ptr<batched_write>> pending;
    unsigned in_flight = 0;
    // yield_mode: a queued write is yielding before it flushes.
    bool flush_scheduled = false;

    // Asks the first live queued write's coordinator to flush, if a batch slot is free.
    void kick() noexcept;
};

// A batch slot taken by a write that found the queue empty and skipped it. The slot makes
// writes arriving meanwhile queue up, so they still form a batch.
class batch_slot {
    seastar::lw_shared_ptr<write_batcher> _b;
public:
    batch_slot() = default;
    explicit batch_slot(seastar::lw_shared_ptr<write_batcher> b) noexcept : _b(std::move(b)) {
        ++_b->in_flight;
    }
    batch_slot(batch_slot&&) = delete;
    ~batch_slot() { release(); }
    void release() noexcept {
        if (_b) {
            --_b->in_flight;
            _b->kick();
            _b = nullptr;
        }
    }
};

} // namespace service::strong_consistency
