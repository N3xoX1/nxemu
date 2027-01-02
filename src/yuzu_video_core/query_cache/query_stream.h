// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <deque>
#include <optional>
#include <vector>

#include "common/asserts.h"
#include "common/spin_lock.h"
#include "yuzu_video_core/lock_order.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/query_cache/bank_base.h"
#include "yuzu_video_core/query_cache/query_base.h"

namespace VideoCommon {

class StreamerInterface {
public:
    explicit StreamerInterface(size_t id_) : id{id_}, dependence_mask{}, dependent_mask{} {}
    virtual ~StreamerInterface() = default;

    virtual QueryBase* GetQuery(size_t id) = 0;

    virtual void StartCounter() {
        /* Do Nothing */
    }

    virtual void PauseCounter() {
        /* Do Nothing */
    }

    virtual void ResetCounter() {
        /* Do Nothing */
    }

    virtual void CloseCounter() {
        /* Do Nothing */
    }

    // Occlusion counters can accumulate one host query per render pass.
    virtual void NotifyRenderPass(bool /*begin*/) {
        /* Do Nothing */
    }

    virtual bool HasPendingSync() const {
        return false;
    }

    virtual void PresyncWrites() {
        /* Do Nothing */
    }

    virtual void SyncWrites() {
        /* Do Nothing */
    }

    virtual size_t WriteCounter(DAddr address, bool has_timestamp, uint32_t value,
                                std::optional<uint32_t> subreport = std::nullopt) = 0;

    virtual bool HasUnsyncedQueries() const {
        return false;
    }

    virtual void PushUnsyncedQueries() {
        /* Do Nothing */
    }

    virtual void PopUnsyncedQueries() {
        /* Do Nothing */
    }

    virtual void Free(size_t query_id) = 0;

    size_t GetId() const {
        return id;
    }

    uint64_t GetDependenceMask() const {
        return dependence_mask;
    }

    uint64_t GetDependentMask() const {
        return dependence_mask;
    }

    uint64_t GetAmendValue() const {
        return amend_value;
    }

    void SetAccumulationValue(uint64_t new_value) {
        accumulation_value = new_value;
    }

protected:
    void MakeDependent(StreamerInterface* depend_on) {
        dependence_mask |= 1ULL << depend_on->id;
        depend_on->dependent_mask |= 1ULL << id;
    }

    const size_t id;
    uint64_t dependence_mask;
    uint64_t dependent_mask;
    uint64_t amend_value{};
    uint64_t accumulation_value{};
};

template <typename QueryType>
class SimpleStreamer : public StreamerInterface {
public:
    explicit SimpleStreamer(size_t id_) : StreamerInterface{id_} {}
    virtual ~SimpleStreamer() = default;

protected:
    /// Any thread: a query stays where it is, but the table that finds it grows with BuildQuery
    virtual QueryType* GetQuery(size_t query_id) override {
        std::scoped_lock lk(guard);
        return FindQuery(query_id);
    }

    virtual void Free(size_t query_id) override {
        std::scoped_lock lk(guard);
        ReleaseQuery(query_id);
    }

    template <typename... Args, typename = decltype(QueryType(std::declval<Args>()...))>
    size_t BuildQuery(Args&&... args) {
        std::scoped_lock lk(guard);
        if (!old_queries.empty()) {
            size_t new_id = old_queries.front();
            old_queries.pop_front();
            new (&slot_queries[new_id]) QueryType(std::forward<Args>(args)...);
            return new_id;
        }
        size_t new_id = slot_queries.size();
        slot_queries.emplace_back(std::forward<Args>(args)...);
        return new_id;
    }

    /// Requires guard
    QueryType* FindQuery(size_t query_id) {
        return query_id < slot_queries.size() ? &slot_queries[query_id] : nullptr;
    }

    /// Requires guard
    void ReleaseQuery(size_t query_id) {
        if (query_id < slot_queries.size()) {
            old_queries.push_back(query_id);
            return;
        }
        UNREACHABLE();
    }

    // Held for a few instructions, several times per report
    Common::NamedLock<Common::SpinLock> guard{"query stream"};
    std::deque<QueryType> slot_queries;
    std::deque<size_t> old_queries;
};

} // namespace VideoCommon
