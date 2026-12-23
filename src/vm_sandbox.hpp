// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#pragma once
#include <cstdio>
#include <filesystem>
#include <string_view>
#include <unordered_map>
#include "fabric.hpp"

namespace lpcvm {

class Sandbox: public ManagedRuntime {
public:
    Sandbox(const PathType &mudlib_root)
        : mudlib_root_(mudlib_root) {}

    struct MaintenanceIntervals {
        std::optional<MaintenanceClock::duration> garbage_collection;
        std::optional<MaintenanceClock::duration> shared_string_sweep;
        std::optional<MaintenanceClock::duration> buffer_trim;
    };

    // Disabled intervals are nullopt. Enabled intervals must be positive.
    // Reconfiguration restarts their deadlines from now.
    void configure_maintenance(const MaintenanceIntervals& intervals,
                               MaintenanceClock::time_point now = MaintenanceClock::now());
    void maintain(MaintenanceClock::time_point now = MaintenanceClock::now()) override;

    // Paths (including /absolute paths) are relative to the mudlib root.
    // The path must exist, including for write modes.
    // Returns nullptr and sets errno on failure. Symlinks must resolve inside
    // the root. The host must prevent concurrent filesystem changes between
    // path validation and opening; this is not an OS-level filesystem jail.
    FILE* file_open(const char* path, const char* mode) override;

    // As in ManagedRuntime, but absolute names/directories refer to the mudlib.
    // Returns a canonical mudlib-relative path usable with file_open(). Escapes
    // throw filesystem_error (permission_denied). The same filesystem race
    // limitation as file_open() applies.
    std::optional<PathType> file_search(
        const PathType& name, const std::vector<PathType>& search_paths) override;

    /*
     * All objects in the sandbox can be found with an unique name.
     * Objects loaded through the sandbox use normalized mudlib-relative paths
     * with forward slashes, no leading slash, and no source file extension
     * (for example, std/player).
     * If the object name contains a `#` character, it is a cloned object.
     * Cloned objects are typically created via the `clone_object` method.
     * Otherwise, the object is a blueprint object that can be cloned to
     * create new instances.
     *
     * Once an object is loaded or cloned, the sandbox maintains a reference
     * to it in the object table until it is explicitly destructed with
     * the `destruct_object` method or in the sandbox's destructor.
     * 
     * Loading and cloning require shared ownership of the sandbox; otherwise
     * they throw std::bad_weak_ptr when creating an object.
     *
     * In LPC, objects are always passed around by handle (weak references).
     * This allows the sandbox to represent any external resource as an
     * object in the sandbox without taking ownership of it. For example,
     * file handles or network connections can be represented as objects
     * without the sandbox being responsible for their lifetime.
     */
    // A missing extensionless path falls back to the corresponding .lpc source.
    ObjectHandle load_object (const PathType &path) override;
    std::shared_ptr<ObjectClass> resolve_inheritance(std::string_view name) override;

private:
    struct MaintenanceTask {
        std::optional<MaintenanceClock::duration> interval;
        MaintenanceClock::time_point deadline;
    };
    MaintenanceTask garbage_collection_;
    MaintenanceTask shared_string_sweep_;
    MaintenanceTask buffer_trim_;
    bool maintaining_ = false;
    PathType mudlib_root_;
    std::vector<PathType> loading_blueprints_;
};

} // namespace lpcvm
