// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "virtual_table.hpp"
#include <algorithm>

const VirtualTable::Binding* VirtualTable::find(std::string_view name) const {
    auto it = std::lower_bound(
        bindings_.begin(),
        bindings_.end(),
        name,
        [](const auto& lhs, const auto& rhs) { return lhs.first < rhs; }
    );
    return it != bindings_.end() && it->first == name ? &static_bindings_.at(it->second) : nullptr;
}

bool VirtualTable::lookup (const std::string_view name, Binding& out_binding, bool include_private) const {
    const auto* binding = find(name);
    if (!binding || !binding->signature.b.is_function ||
        (!include_private && !binding->signature.b.is_public))
        return false;
    out_binding = *binding;
    return true;
}

bool VirtualTable::lookup_status(std::string_view name, Binding& out_binding) const {
    const auto* binding = find(name);
    if (!binding || binding->signature.b.is_function || binding->signature.b.data_type != T_STATUS)
        return false;
    out_binding = *binding;
    return true;
}

bool VirtualTable::bind (std::size_t index, const Binding& binding) {
    if (index >= static_bindings_.size()) {
        SPDLOG_ERROR("VirtualTable: static binding index out of range: {}", index);
        return false;
    }
    static_bindings_[index] = binding;
    return true;
}

void VirtualTable::emplace (ConstPool::IndexType name_index, std::size_t index) {
    emplace_name(name_pool_->fetch_string(name_index)->view(), index);
}

void VirtualTable::emplace_name(std::string_view name, std::size_t index) {
    auto it = std::lower_bound(
        bindings_.begin(),
        bindings_.end(),
        name,
        [](const auto& lhs, const auto& rhs) { return lhs.first < rhs; }
    );
    if (it == bindings_.end() || it->first != name) {
        bindings_.insert(it, {name, index});
    } else {
        it->second = index;
    }
}

void VirtualTable::add_initializer(const Binding& binding) {
    const auto slot = static_bindings_.size();
    static_bindings_.push_back(binding);
    emplace_name(initializer_name, slot);
}

void VirtualTable::add_status(ConstPool::IndexType name_index, SymbolSignature signature, uint32_t index) {
    Binding binding{};
    binding.signature = signature;
    binding.status_index = index;
    const auto slot = static_bindings_.size();
    static_bindings_.push_back(binding);
    emplace(name_index, slot);
}
