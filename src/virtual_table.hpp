// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>
#include "symbol_table.hpp"
#include "const_pool.hpp"

/**
 * \brief Represents the virtual table for a runtime class, managing method
 * and status bindings and enabling dynamic dispatch.
 *
 * Public lookup filters private methods. Static lookup can include private local
 * definitions; ObjectClass applies the shared inheritance traversal to this table.
 * Name lookup requires the compilation fabric to remain alive and is confined
 * to its owning thread.
 */
class ObjectClass;

class VirtualTable {
public:
    static constexpr std::string_view initializer_name = "\x01global-initializer";

    VirtualTable(std::shared_ptr<ConstPool> name_pool, std::size_t num_methods = 0,
                 std::size_t num_statuses = 0)
        : name_pool_(std::move(name_pool)) {
        if (num_methods > static_bindings_.max_size() ||
            num_statuses > static_bindings_.max_size() - num_methods)
            throw std::length_error("Too many virtual table bindings");
        static_bindings_.reserve(num_methods + num_statuses);
        static_bindings_.resize(num_methods);
    }
    ~VirtualTable() = default;

    /**
     * \brief Represents a method or status binding in the virtual table.
     */
    struct binding_s {
        SymbolSignature signature;
        uint16_t num_mounts{0}; // peak number of lexical mount descriptors per call
        int16_t inheriting; // inheritance path index, or -1 for the local class
        union {
            int32_t bytecode_offset;
            uint32_t status_index;
        };
        uint32_t bytecode_length;

        void set_inheriting(int32_t path) {
            if (path < -1 || path > std::numeric_limits<decltype(inheriting)>::max())
                throw std::length_error("Too many inheritance paths");
            inheriting = static_cast<decltype(inheriting)>(path);
        }
    };

    using Binding = binding_s;

    const Binding& operator[](std::size_t index) const {
        if (index >= static_bindings_.size())
            throw std::out_of_range("VirtualTable: static binding index out of range");
        return static_bindings_.at(index);
    }

    /**
     * \brief Looks up a local method binding by its name (binary search).
     *
     * \param name The name of the method to look up.
     * \param out_binding A reference to a Binding object where the result will be stored if found.
     * \return true if the method is found, false otherwise.
     */
    bool lookup (const std::string_view name, Binding& out_binding, bool include_private = false) const;
    // Keep C strings on the name lookup path, including mutable buffers.
    bool lookup(const char* name, Binding& out_binding, bool include_private = false) const {
        return lookup(std::string_view(name), out_binding, include_private);
    }
    // The identity is a live interned member name, as in lpcvm::Object.
    bool lookup(void* method_identity, Binding& out_binding, bool include_private = false) const;
    bool lookup(std::nullptr_t, Binding& out_binding, bool include_private = false) const {
        return lookup(static_cast<void*>(nullptr), out_binding, include_private);
    }

    // Returns a local status regardless of visibility; the caller handles shadowing.
    bool lookup_status(std::string_view name, Binding& out_binding) const;

    template<typename Visitor>
    void for_each_status(Visitor&& visit) const {
        for (const auto& [name, index] : binding_index_by_name_) {
            const auto& binding = static_bindings_.at(index);
            if (!binding.signature.b.is_function && binding.signature.b.data_type == T_STATUS)
                visit(binding);
        }
    }

    /**
     * \brief Binds a method to a specific index in the static bindings.
     * This is used for F_CALL static binding resolution at runtime.
     *
     * \param index The function index at which to bind the method.
     * \param binding The binding information for the method.
     */
    bool bind (std::size_t index, const Binding& binding);

    /**
     * \brief Adds a new method binding to the virtual table.
     *
     * \param name_index The index of the method name in the constant pool.
     * \param binding The binding information for the method.
     */
    void emplace (ConstPool::IndexType name_index, std::size_t index);
    void add_status(ConstPool::IndexType name_index, SymbolSignature signature, uint32_t index);
    void add_initializer(ConstPool::IndexType name_index, const Binding& binding);

private:
    friend class SymbolTable;
    friend class LpcCompiler;

    const Binding* find(std::string_view name) const;
    const Binding* find(void* identity) const;

    std::shared_ptr<ConstPool> name_pool_;

    /**
     * \brief Local bindings sorted by interned name identity.
     * The constant pool owns the names for the lifetime of these identities.
     * 
     * Used for name-based member resolution at runtime.
     */
    std::vector<std::pair<void*, std::size_t>> binding_index_by_name_;

    std::vector<Binding> static_bindings_; // includes F_CALL slots and local status entries
};
