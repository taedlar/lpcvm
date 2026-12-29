// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#pragma once
#include "vm_object.hpp"

namespace lpcvm {

class Containment {
private:
    friend class Object;
    friend bool move_object(ObjectHandle obj, ObjectHandle env_obj);

    ObjectHandle env;
    ObjectHandle first_inv;
    ObjectHandle next_inv;
    uint64_t inventory_generation{0};
};

} // namespace lpcvm
