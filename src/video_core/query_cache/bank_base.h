// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <deque>
#include <utility>

#include "common/common_types.h"
#include "video_core/query_cache/stable_slots.h"

namespace VideoCommon {

class BankBase {
protected:
    const size_t base_bank_size{};
    size_t bank_size{};
    std::atomic<size_t> references{};
    size_t current_slot{};

public:
    explicit BankBase(size_t bank_size_) : base_bank_size{bank_size_}, bank_size(bank_size_) {}

    virtual ~BankBase() = default;

    virtual std::pair<bool, size_t> Reserve() {
        if (IsClosed()) {
            return {false, bank_size};
        }
        const size_t result = current_slot++;
        return {true, result};
    }

    virtual void Reset() {
        current_slot = 0;
        references = 0;
        bank_size = base_bank_size;
    }

    size_t Size() const {
        return bank_size;
    }

    void AddReference(size_t how_many = 1) {
        references.fetch_add(how_many, std::memory_order_relaxed);
    }

    /// Release: the results the dropping thread read come before a reuse that sees the
    /// references gone (IsDead). v6.5 has one counter, not Lichii's added/dropped pair.
    void CloseReference(size_t how_many = 1) {
        if (how_many > references.load(std::memory_order_relaxed)) {
            UNREACHABLE();
        }
        references.fetch_sub(how_many, std::memory_order_release);
    }

    /// Only the recording thread writes bank_size. A later close of an already closed
    /// bank (a second report over the same slots) would store the same value while the fencing
    /// thread reads Size(): it only reads the field.
    void Close() {
        if (bank_size != current_slot) {
            bank_size = current_slot;
        }
    }

    bool IsClosed() const {
        return current_slot >= bank_size;
    }

    bool IsDead() const {
        return IsClosed() && references == 0;
    }
};

template <typename BankType>
class BankPool {
private:
    /// Read by index on the fencing thread while ReserveBank appends.
    StableSlots<BankType> bank_pool;
    std::deque<size_t> bank_indices;

public:
    BankPool() = default;
    ~BankPool() = default;

    // Reserve a bank from the pool and return its index
    template <typename Func>
    size_t ReserveBank(Func&& builder) {
        if (!bank_indices.empty() && bank_pool[bank_indices.front()].IsDead()) {
            size_t new_index = bank_indices.front();
            bank_indices.pop_front();
            bank_pool[new_index].Reset();
            bank_indices.push_back(new_index);
            return new_index;
        }
        size_t new_index = bank_pool.size();
        builder(bank_pool, new_index);
        bank_indices.push_back(new_index);
        return new_index;
    }

    // Get a reference to a bank using its index
    BankType& GetBank(size_t index) {
        return bank_pool[index];
    }

    // Get the total number of banks in the pool
    size_t BankCount() const {
        return bank_pool.size();
    }

    /// Calls func(bank, first slot, slots) for each bank a query's slots are in, from its first
    /// bank along next_bank (an index plus one). next_bank is read before func runs: func may
    /// drop the bank's last references and let the recording thread reset it. It is read only
    /// when the query continues, because the recording thread sets the last bank's next_bank
    /// when it reserves the bank after it.
    template <typename Query, typename Func>
    void ForEachBankOf(const Query& query, Func&& func) {
        size_t size_slots = query.size_slots;
        if (size_slots == 0) {
            return;
        }
        size_t bank_id = query.start_bank_id;
        const size_t banks_set = query.size_banks;
        size_t start_slot = query.start_slot;
        for (size_t i = 0; i < banks_set; i++) {
            auto& the_bank = GetBank(bank_id);
            const size_t amount = (std::min)(the_bank.Size() - start_slot, size_slots);
            const size_t next_id = i + 1 < banks_set ? the_bank.next_bank - 1 : 0;
            func(&the_bank, start_slot, amount);
            bank_id = next_id;
            start_slot = 0;
            size_slots -= amount;
        }
    }
};

} // namespace VideoCommon
