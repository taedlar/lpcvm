// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "vm_object.hpp"
#include "vm_containment.hpp"

namespace lpcvm {

Object::~Object() {
    clear_containment();
    delete weave_;
}

} // namespace lpcvm
