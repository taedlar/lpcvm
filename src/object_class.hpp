// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#pragma once
#include <atomic>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "const_pool.hpp"
#include "virtual_table.hpp"
#include "vm_object.hpp"

namespace lpcvm {
struct Execution;
}

class ObjectState;
struct ObjectStateLayout;
struct ManagedRuntime;

class ObjectClass {
public:

    // A constant table is required to intern variable and status names from globals.
    ObjectClass(std::size_t num_vars = 0, ConstTable* consts = nullptr, SymbolTable* globals = nullptr);
    ~ObjectClass() = default;

    // Host-supplied compilation identity, independent of debug/#line locations.
    std::string_view source_file() const;

    std::size_t num_mounts() const { return mounts_.size(); }
    const lpcvm::ObjectRef& get_mount(std::size_t index) const { return mounts_.at(index); }
    const LpcStringRef& get_mount_name(std::size_t index) const { return mount_names_.at(index); }
    std::size_t num_variables() const { return num_variables_; }
    std::size_t num_variables_inheriting() const;
    const std::vector<LpcStringRef>& variable_names() const { return variable_names_; }
    bool is_status_variable(std::size_t index) const;
    std::optional<std::size_t> lookup_status(std::string_view name) const;
    void initialize_status_defaults(ObjectState& state, std::size_t base = 0) const;
    std::shared_ptr<const ObjectStateLayout> state_layout() const;
    std::size_t status_initializer_offset() const { return status_initializer_offset_; }
    std::size_t status_initializer_length() const { return status_initializer_length_; }
    uint32_t status_initializer_mounts() const { return status_initializer_mounts_; }

    const uint8_t* bytecode() const { return bytecode_.data(); }
    std::size_t bytecode_size() const { return bytecode_.size(); }
    const ConstPool* const_pool() const { return const_pool_.get(); }

    struct StatusQuery {
        ConstPool::IndexType name;
        bool module;

        StatusQuery(ConstPool::IndexType name, bool module) : name(name), module(module) {}
        StatusQuery(const StatusQuery& other) : name(other.name), module(other.module) {}
        StatusQuery(StatusQuery&& other) noexcept : StatusQuery(other) {}
        StatusQuery& operator=(const StatusQuery& other) {
            name = other.name;
            module = other.module;
            sequence_.store(0);
            receiver_.store(0);
            epoch_.store(0);
            index_.store(missing);
            return *this;
        }
        StatusQuery& operator=(StatusQuery&& other) noexcept { return *this = other; }

        bool lookup(uint64_t receiver, uint64_t epoch, std::optional<std::size_t>& index) const noexcept {
            const auto sequence = sequence_.load();
            if (sequence & 1)
                return false;
            const auto cached_receiver = receiver_.load();
            const auto cached_epoch = epoch_.load();
            const auto cached_index = index_.load();
            if (sequence != sequence_.load() || cached_receiver != receiver || cached_epoch != epoch)
                return false;
            index = cached_index == missing ? std::nullopt : std::optional<std::size_t>(cached_index);
            return true;
        }

        void remember(uint64_t receiver, uint64_t epoch, std::optional<std::size_t> index) const noexcept {
            auto sequence = sequence_.load();
            if ((sequence & 1) || sequence >= std::numeric_limits<uint64_t>::max() - 1 ||
                !sequence_.compare_exchange_strong(sequence, sequence + 1))
                return;
            receiver_.store(receiver);
            epoch_.store(epoch);
            index_.store(index.value_or(missing));
            sequence_.store(sequence + 2);
        }

    private:
        static constexpr std::size_t missing = std::numeric_limits<std::size_t>::max();
        // Publish the receiver, generation and location as one coherent cache entry.
        mutable std::atomic<uint64_t> sequence_{0};
        mutable std::atomic<uint64_t> receiver_{0};
        mutable std::atomic<uint64_t> epoch_{0};
        mutable std::atomic<std::size_t> index_{missing};
    };
    uint32_t add_status_query(ConstPool::IndexType name, bool module);
    const StatusQuery& status_query(std::size_t index) const { return status_queries_.at(index); }
    static uint64_t layout_epoch() noexcept;
    uint64_t identity() const noexcept { return identity_.value; }

    struct SourceLocation {
        std::string_view file_name;
        std::string_view func_name;
        int lineno;
        int column;
    };
    void set_source_location(std::size_t bytecode_offset, ConstPool::IndexType source_file, ConstPool::IndexType func_name, int lineno, int column);
    std::optional<SourceLocation> lookup_source_location(const uint8_t* pc) const;

    bool lookup_method (const std::string_view name, lpcvm::Execution* entry) const;
    const VirtualTable::Binding& get_method(std::size_t index) const;
    // Static lookup admits this class's private methods and private direct edges.
    // Parent lookup always uses only the parent's public interface.
    bool resolve_method(std::string_view name, VirtualTable::Binding& binding,
                        bool static_lookup = false, std::optional<std::size_t> slot = {}) const;

    struct Inheritance {
        std::shared_ptr<ObjectClass> parent;
        SymbolSignature signature{};
        int32_t variable_base = -1; // negative means unset until state layout
    };
    std::size_t num_inherits() const { return inherits_.size(); }
    const Inheritance& get_inherit(std::size_t index) const { return inherits_.at(index); }
    void inherit_from(std::shared_ptr<ObjectClass> parent);
    void inherit_from(std::shared_ptr<ObjectClass> parent, SymbolSignature signature);

private:
    friend class LpcCompiler;
    struct Identity {
        Identity();
        Identity(const Identity&);
        Identity& operator=(const Identity&);
        uint64_t value;
    } identity_;
    ConstPool::IndexType source_file_ = ConstPool::INVALID_INDEX;
    std::vector<uint8_t> bytecode_;
    std::vector<Inheritance> inherits_;
    std::vector<lpcvm::ObjectRef> mounts_;
    std::vector<LpcStringRef> mount_names_;
    std::shared_ptr<ConstPool> const_pool_;
    std::shared_ptr<VirtualTable> virtual_table_;
    std::size_t num_variables_; // (not including inherited variables)
    std::vector<LpcStringRef> variable_names_; // indexed by local variable slot; null for unnamed slots
    struct Status {
        std::size_t index;
        bool is_public;
    };
    struct StringRefLess {
        using is_transparent = void;
        bool operator()(const LpcStringRef& lhs, const LpcStringRef& rhs) const {
            return lhs->view() < rhs->view();
        }
        bool operator()(const LpcStringRef& lhs, std::string_view rhs) const {
            return lhs->view() < rhs;
        }
        bool operator()(std::string_view lhs, const LpcStringRef& rhs) const {
            return lhs < rhs->view();
        }
    };
    std::map<LpcStringRef, Status, StringRefLess> statuses_;
    struct StateLayoutCache {
        std::shared_ptr<const ObjectStateLayout> layout;
        uint64_t epoch;
    };
    mutable std::shared_ptr<const StateLayoutCache> state_layout_cache_;
    std::vector<StatusQuery> status_queries_;
    std::size_t status_initializer_offset_ = 0;
    std::size_t status_initializer_length_ = 0;
    uint32_t status_initializer_mounts_ = 0;

    // debug information
    std::map<std::size_t, SourceLocation> source_locations_;
};
