// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "fabric.hpp"
#include "lpc_types.hpp"
#include "vm_object.hpp"
#include "vm_containment.hpp"

namespace lpcvm {

void Object::initialize_status_storage(std::size_t count) {
    if (!count) {
        status_storage_.reset();
    } else if (!status_storage_) {
        status_storage_ = std::make_unique<StatusStorage>(count);
    } else {
        status_storage_->bits.assign(count / 8 + (count % 8 != 0), '\0');
        status_storage_->count = count;
    }
}

bool Object::query_status(void* member_identity) const {
    if (!member_identity)
        return false;
    const auto index = resolve_status(member_identity);
    return index && status_at(*index);
}

bool Object::query_status(std::string_view name) const {
    auto fabric = retain_fabric();
    if (!fabric)
        throw std::runtime_error("Status query requires a live fabric");
    const auto identity = fabric->make_shared_string(name);
    return query_status(&*identity);
}

bool Object::set_status(void* member_identity, bool value) {
    if (!member_identity)
        return false;
    const auto index = resolve_status(member_identity);
    if (!index)
        return false;
    set_status_at(*index, value);
    return true;
}

Object::~Object() {
    clear_containment();
    delete weave_;
}

} // namespace lpcvm
