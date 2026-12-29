// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "vm_containment.hpp"

namespace lpcvm {

ObjectHandle Object::get_environment() const noexcept {
    return weave_ ? weave_->env : ObjectHandle{};
}

ObjectHandle Object::get_first_inventory() const noexcept {
    return weave_ ? weave_->first_inv : ObjectHandle{};
}

ObjectHandle Object::get_next_inventory() const noexcept {
    return weave_ ? weave_->next_inv : ObjectHandle{};
}

uint64_t Object::inventory_generation() const noexcept {
    return weave_ ? weave_->inventory_generation : 0;
}

void Object::unlink_from_environment() noexcept {
    if (!weave_)
        return;
    auto parent = weave_->env.lock();
    if (parent) {
        auto* link = &(*parent)->weave_->first_inv;
        while (link->identity()) {
            if (link->identity() == this) {
                *link = weave_->next_inv;
                ++(*parent)->weave_->inventory_generation;
                break;
            }
            auto sibling = link->lock();
            if (!sibling)
                break;
            link = &(*sibling)->weave_->next_inv;
        }
    }
    weave_->env = {};
    weave_->next_inv = {};
}

void Object::clear_containment() noexcept {
    if (!weave_)
        return;
    unlink_from_environment();
    auto child = weave_->first_inv;
    weave_->first_inv = {};
    if (child.identity())
        ++weave_->inventory_generation;
    while (auto ref = child.lock()) {
        auto next = (*ref)->weave_->next_inv;
        (*ref)->weave_->env = {};
        (*ref)->weave_->next_inv = {};
        child = std::move(next);
    }
}

void prepare_object_destruction(Object* object) noexcept {
    object->clear_containment();
}

bool move_object(ObjectHandle obj, ObjectHandle env_obj) {
    auto object = obj.lock();
    auto environment = env_obj.lock();
    if (!object || !environment)
        return false;
    auto fabric = (*object)->retain_fabric();
    if (!fabric || fabric != (*environment)->retain_fabric())
        return false;
    for (auto ancestor = env_obj; ancestor;) {
        if (ancestor == obj)
            return false;
        auto ref = ancestor.lock();
        ancestor = (*ref)->get_environment();
    }
    if ((*object)->get_environment() == env_obj)
        return true;

    auto object_weave = (*object)->weave_ ? nullptr : std::make_unique<Containment>();
    auto env_weave = (*environment)->weave_ ? nullptr : std::make_unique<Containment>();
    if (object_weave)
        (*object)->weave_ = object_weave.release();
    if (env_weave)
        (*environment)->weave_ = env_weave.release();

    (*object)->unlink_from_environment();
    (*object)->weave_->env = env_obj;
    (*object)->weave_->next_inv = (*environment)->weave_->first_inv;
    (*environment)->weave_->first_inv = obj;
    ++(*environment)->weave_->inventory_generation;
    return true;
}

void eject_object(ObjectHandle obj) noexcept {
    if (auto ref = obj.lock())
        (*ref)->unlink_from_environment();
}

} // namespace lpcvm
