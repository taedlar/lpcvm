// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "virtual_table.hpp"
#include <algorithm>
#include <functional>

const VirtualTable::Binding* VirtualTable::find(std::string_view name) const {
    if (!name_pool_)
        return nullptr;
    return find(name_pool_->find_name_identity(name));
}

const VirtualTable::Binding* VirtualTable::find(void* identity) const {
    if (!name_pool_ || !identity)
        return nullptr;
    auto it = std::lower_bound(
        binding_index_by_name_.begin(),
        binding_index_by_name_.end(),
        identity,
        [](const auto& lhs, const void* rhs) {
            return std::less<const void*>{}(lhs.first, rhs);
        }
    );
    if (it != binding_index_by_name_.end() && it->first == identity)
        return &static_bindings_.at(it->second);
    return nullptr;
}

bool VirtualTable::lookup (const std::string_view name, Binding& out_binding, bool include_private) const {
    const auto* binding = find(name);
    if (!binding || !binding->signature.b.is_function ||
        (!include_private && !binding->signature.b.is_public))
        return false;
    out_binding = *binding;
    return true;
}

bool VirtualTable::lookup(void* method_identity, Binding& out_binding, bool include_private) const {
    const auto* binding = find(method_identity);
    if (!binding && method_identity && name_pool_) {
        auto* interned = name_pool_->find_name_identity(method_identity);
        if (interned && interned != method_identity)
            binding = find(interned);
    }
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
    auto* identity = name_pool_->name_identity(name_index);
    auto it = std::lower_bound(
        binding_index_by_name_.begin(),
        binding_index_by_name_.end(),
        identity,
        [](const auto& lhs, const void* rhs) {
            return std::less<const void*>{}(lhs.first, rhs);
        }
    );
    if (it == binding_index_by_name_.end() || it->first != identity) {
        binding_index_by_name_.insert(it, {identity, index});
    } else {
        it->second = index;
    }
}

void VirtualTable::add_initializer(ConstPool::IndexType name_index, const Binding& binding) {
    const auto slot = static_bindings_.size();
    static_bindings_.push_back(binding);
    emplace(name_index, slot);
}

void VirtualTable::add_status(ConstPool::IndexType name_index, SymbolSignature signature, uint32_t index) {
    Binding binding{};
    binding.signature = signature;
    binding.status_index = index;
    const auto slot = static_bindings_.size();
    static_bindings_.push_back(binding);
    emplace(name_index, slot);
}
