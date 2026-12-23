// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "vm_exception.hpp"
#include "vm_sandbox.hpp"
#include "lpc_compiler.hpp"
#include "vm_file_utils.hpp"
#include <utility>
#include <cerrno>
#include <stdexcept>
#include <algorithm>

using namespace lpcvm;

namespace {
ManagedRuntime::MaintenanceClock::time_point next_maintenance(
    ManagedRuntime::MaintenanceClock::time_point now,
    ManagedRuntime::MaintenanceClock::duration interval) {
    using Clock = ManagedRuntime::MaintenanceClock;
    return now > Clock::time_point::max() - interval
        ? Clock::time_point::max() : now + interval;
}
}

void Sandbox::configure_maintenance(const MaintenanceIntervals& intervals,
                                    MaintenanceClock::time_point now) {
    if (maintaining_)
        throw std::logic_error("Cannot configure maintenance during maintenance");
    for (const auto& interval : {intervals.garbage_collection, intervals.shared_string_sweep,
                                 intervals.buffer_trim}) {
        if (interval && *interval <= MaintenanceClock::duration::zero())
            throw std::invalid_argument("Maintenance intervals must be positive");
    }
    const auto configure = [now](MaintenanceTask& task, auto interval) {
        task.interval = interval;
        if (interval)
            task.deadline = next_maintenance(now, *interval);
    };
    configure(garbage_collection_, intervals.garbage_collection);
    configure(shared_string_sweep_, intervals.shared_string_sweep);
    configure(buffer_trim_, intervals.buffer_trim);
}

void Sandbox::maintain(MaintenanceClock::time_point now) {
    if (maintaining_)
        throw std::logic_error("Reentrant maintenance");
    struct MaintenanceGuard {
        bool& active;
        explicit MaintenanceGuard(bool& value) : active(value) { active = true; }
        ~MaintenanceGuard() { active = false; }
    } guard(maintaining_);
    const auto run = [now](MaintenanceTask& task, auto operation) {
        if (task.interval && now >= task.deadline) {
            operation();
            task.deadline = next_maintenance(now, *task.interval);
        }
    };
    run(garbage_collection_, [this] { collect_garbage(); });
    run(shared_string_sweep_, [this] { sweep_shared_strings(); });
    run(buffer_trim_, [this] { trim_buffer_pool(); });
}

// Clone suffixes belong to the object name, not the source extension.
static std::string object_key(PathType local_path) {
    auto filename = local_path.filename().generic_string();
    const auto clone = filename.find('#');
    const auto suffix = clone == std::string::npos ? std::string() : filename.substr(clone);
    PathType source_name(filename.substr(0, clone));
    source_name.replace_extension();
    local_path.replace_filename(source_name.generic_string() + suffix);
    return local_path.generic_string();
}

FILE* Sandbox::file_open(const char* path, const char* mode) {
    using namespace lpcvm::detail;
    if (!path || !*path || !mode || !*mode) {
        errno = EINVAL;
        return nullptr;
    }

    try {
        const auto resolved = canonicalize_object_path(path, mudlib_root_);
        return std::fopen(resolved.filesystem_path.string().c_str(), mode);
    } catch (const fs::filesystem_error& error) {
        errno = error.code().value();
        return nullptr;
    }
}

std::optional<PathType> Sandbox::file_search(
    const PathType& name, const std::vector<PathType>& search_paths) {
    using namespace lpcvm::detail;
    return search_file(name, search_paths, [this](const auto& candidate) {
        const auto resolved = canonicalize_object_path(candidate, mudlib_root_);
        return std::make_pair(resolved.filesystem_path, resolved.local_path);
    });
}

ObjectHandle Sandbox::load_object (const PathType &path) {
    using namespace lpcvm::detail;
    auto fabric = shared_from_this();
    const auto canonical_path = [&] {
        try {
            return canonicalize_object_path(path, mudlib_root_);
        } catch (const std::filesystem::filesystem_error& error) {
            if (path.has_extension() || error.code() != std::errc::no_such_file_or_directory)
                throw;
            auto source_path = path;
            source_path += ".lpc";
            return canonicalize_object_path(source_path, mudlib_root_);
        }
    }();
    if (std::find(loading_blueprints_.begin(), loading_blueprints_.end(),
                  canonical_path.local_path) != loading_blueprints_.end())
        throw std::runtime_error("Cyclic blueprint loading: " + path.string());
    loading_blueprints_.push_back(canonical_path.local_path);
    struct LoadingGuard {
        std::vector<PathType>& paths;
        ~LoadingGuard() { paths.pop_back(); }
    } loading_guard{loading_blueprints_};
    FILE* file = std::fopen(canonical_path.filesystem_path.string().c_str(), "r");
    if (!file) {
        throw std::runtime_error("Failed to open file: " + path.string());
    }

    // Compile the object using the LPC compiler
    LpcCompiler compiler(file);
    compiler.use_fabric(fabric);
    compiler.set_filename(canonical_path.local_path.generic_string());
    if (!compiler.parse()) {
        fclose(file);
        return ObjectHandle();
    }

    // Create and return the LPC object handle
    auto prog = compiler.generate_code();
    fclose(file);
    if (!prog)
        return ObjectHandle();

    return LpcObject::create(fabric, object_key(canonical_path.local_path), prog);
}

std::shared_ptr<ObjectClass> Sandbox::resolve_inheritance(std::string_view name) {
    PathType path(name);
    if (!path.has_extension())
        path += ".lpc";
    const auto resolved = detail::canonicalize_object_path(path, mudlib_root_);
    const auto key = object_key(resolved.local_path);
    if (!find_object(key)) {
        if (!load_object(resolved.local_path))
            throw std::runtime_error("Failed to load inheritance: " + std::string(name));
    }
    return ManagedRuntime::resolve_inheritance(key);
}
