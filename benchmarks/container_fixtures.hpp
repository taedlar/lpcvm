// SPDX-License-Identifier: MIT
#pragma once

#include "config.hpp"
#include "fabric.hpp"
#include "vm_svalue.hpp"

namespace container_bench {

// Include both sides of the mapping bucket index width transitions.
inline constexpr int32_t sizes[] = {8, 128, 129, 4096, 32768, 32769};

inline lpcvm::svalue_t& slot(LpcArray& array, int32_t i) {
    return array[i];
}

inline lpcvm::svalue_t& slot(LpcMapping& mapping, int32_t i) {
    return mapping.find_or_insert({i});
}

inline const lpcvm::svalue_t* lookup(const LpcArray& array, int32_t i) {
    return &array[i];
}

inline const lpcvm::svalue_t* lookup(const LpcMapping& mapping, int32_t i) {
    return mapping.find({i});
}

template<class Ref, bool presize>
Ref build(ManagedRuntime& runtime, int32_t n) {
    auto ref = runtime.make_container<Ref>(presize ? n : 0);
    for (int32_t i = 0; i < n; ++i)
        slot(*ref, i).value = i;
    return ref;
}

template<class Container>
bool valid(const Container& container, int32_t n, int32_t offset = 0) {
    if (container.size() != static_cast<std::size_t>(n))
        return false;
    for (int32_t i = 0; i < n; ++i) {
        auto* entry = lookup(container, i);
        auto* value = entry ? std::get_if<int32_t>(&entry->value) : nullptr;
        if (!value || *value != i + offset)
            return false;
    }
    return true;
}

} // namespace container_bench
