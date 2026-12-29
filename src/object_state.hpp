// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

#pragma once
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>
#include "vm_object.hpp"
#include "vm_svalue.hpp"

struct ObjectStateLayout {
    // Logical slots encode either an SValue index or a marked status bit index.
    static constexpr uint32_t status_marker = uint32_t{1} << 31;
    static constexpr uint32_t unassigned = std::numeric_limits<uint32_t>::max();
    std::vector<uint32_t> slots;
    std::size_t num_values = 0;
    std::size_t num_statuses = 0;
};

class ObjectState {
public:
    explicit ObjectState(std::size_t num_vars) : logical_size_(num_vars), variables_(num_vars) {}
    explicit ObjectState(std::shared_ptr<const ObjectStateLayout> layout)
        : logical_size_(layout ? layout->slots.size() : throw std::invalid_argument("State layout is null")),
          layout_(layout->num_statuses ? std::move(layout) : nullptr),
          variables_(layout_ ? layout_->num_values : logical_size_),
          statuses_(layout_ ? words_for(layout_->num_statuses) : 0) {}
    ~ObjectState() = default;

    SValue& operator[](std::size_t index) {
        return variables_[value_index(index)];
    }

    const SValue& operator[](std::size_t index) const {
        return variables_[value_index(index)];
    }

    bool status(std::size_t index) const {
        const auto bit = status_index(index);
        return !statuses_.empty() && (statuses_[bit / 64] & (uint64_t{1} << (bit % 64))) != 0;
    }

    void set_status(std::size_t index, bool value) {
        const auto bit = status_index(index);
        if (statuses_.empty())
            statuses_.resize(words_for(logical_size_));
        const auto mask = uint64_t{1} << (bit % 64);
        if (value)
            statuses_[bit / 64] |= mask;
        else
            statuses_[bit / 64] &= ~mask;
    }

private:
    static std::size_t words_for(std::size_t count) noexcept {
        return count / 64 + (count % 64 != 0);
    }

    std::size_t value_index(std::size_t index) const {
        if (index >= logical_size_)
            throw std::out_of_range("Variable index out of range");
        if (!layout_)
            return index;
        const auto slot = layout_->slots[index];
        if (slot & ObjectStateLayout::status_marker)
            throw std::runtime_error("Status is not a variable slot");
        return slot;
    }

    std::size_t status_index(std::size_t index) const {
        if (index >= logical_size_)
            throw std::out_of_range("Status index out of range");
        if (!layout_)
            return index;
        const auto slot = layout_->slots[index];
        if (!(slot & ObjectStateLayout::status_marker) || slot == ObjectStateLayout::unassigned)
            throw std::runtime_error("Variable is not a status slot");
        return slot & ~ObjectStateLayout::status_marker;
    }

    std::size_t logical_size_;
    std::shared_ptr<const ObjectStateLayout> layout_;
    std::vector<SValue> variables_;
    std::vector<uint64_t> statuses_;
};
