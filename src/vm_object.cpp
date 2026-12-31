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

int Object::call_create(DataStack* data_stack, ReturnStack* return_stack) {
    if (!data_stack || !return_stack)
        return -1;
    const auto fabric = retain_fabric();
    if (!fabric)
        throw std::runtime_error("Create requires a live fabric");
    const auto identity = fabric->make_shared_string("create");
    return call_method(&*identity, data_stack, return_stack, 0);
}

std::optional<bool> Object::query_status(void* member_identity) const {
    if (!member_identity)
        return std::nullopt;
    const auto index = resolve_status(member_identity);
    if (!index)
        return std::nullopt;
    return status_at(*index);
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
