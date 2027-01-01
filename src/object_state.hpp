// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

#pragma once
#include <cstdint>
#include <limits>
#include <stdexcept>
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
    ~ObjectState() = default;

private:
    friend class LpcObject;
    explicit ObjectState(const ObjectStateLayout& layout) : variables_(layout.num_values) {}

    lpcvm::svalue_t& variable_at(const ObjectStateLayout& layout, std::size_t index) {
        return variables_[value_index(layout, index)];
    }

    const lpcvm::svalue_t& variable_at(const ObjectStateLayout& layout, std::size_t index) const {
        return variables_[value_index(layout, index)];
    }

    std::size_t status_index(const ObjectStateLayout& layout, std::size_t index) const {
        if (index >= layout.slots.size())
            throw std::out_of_range("Status index out of range");
        const auto slot = layout.slots[index];
        if (!(slot & ObjectStateLayout::status_marker) || slot == ObjectStateLayout::unassigned)
            throw std::runtime_error("Variable is not a status slot");
        return slot & ~ObjectStateLayout::status_marker;
    }

    std::size_t value_index(const ObjectStateLayout& layout, std::size_t index) const {
        if (index >= layout.slots.size())
            throw std::out_of_range("Variable index out of range");
        if (!layout.num_statuses)
            return index;
        const auto slot = layout.slots[index];
        if (slot & ObjectStateLayout::status_marker)
            throw std::runtime_error("Status is not a variable slot");
        return slot;
    }

    std::vector<lpcvm::svalue_t> variables_;
};
