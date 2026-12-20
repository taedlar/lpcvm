// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

#pragma once
#include "fabric.hpp"

enum LPCVM_APPLY_RESULT {
    LPCVM_APPLY_SUCCESS = 0,
    LPCVM_APPLY_DENIED = 1,
    LPCVM_APPLY_RESOURCE_NOT_FOUND = 2
};

namespace lpcvm {

    /**
     * Apply a resource mount request to the given managed runtime.
     *
     * @param sb The managed runtime to apply the resource mount to.
     * Calls get_master()->resource_mount(request, source_file, requester) when a master is installed.
     * A string result is interned in sb; without a master, interns request.
     * Missing hooks or non-string results deny the request. Policy exceptions
     * propagate. This resolves a name only; it does not check resource existence.
     *
     * @param resource Receives the actual resource name; cleared on denial.
     * @param request The request string specifying the mount details.
     * @param source_file Host-supplied source identity, unaffected by #line; empty if unknown.
     * @param requester Current object, or empty during compilation/objectless execution.
     *        Passed to LPC as an ObjectHandle; retained for the duration of the call.
     * @return LPCVM_APPLY_SUCCESS or LPCVM_APPLY_DENIED.
     */
    int apply_resource_mount (ManagedRuntime& sb, LpcStringRef& resource, std::string_view request,
        std::string_view source_file, ObjectRef requester);

    // Find first; only missing objects invoke master->object_load(name, source_file,
    // requester). A nonzero integer permits loading; missing/invalid hooks deny.
    // Without a master loading is allowed. Exceptions propagate. load_path, if
    // supplied, selects the source passed to load_object without changing the
    // object identity seen by lookup and policy.
    int apply_object_load(ManagedRuntime& sb, ObjectRef& object, std::string_view name,
        std::string_view source_file, ObjectRef requester, const PathType* load_path = nullptr);

    // Notify the master on isolated stacks. Reporting must preserve the host exception.
    void apply_uncaught_exception(ManagedRuntime& sb, const LpcMappingRef& error,
        ObjectRef party) noexcept;

} // namespace lpcvm
