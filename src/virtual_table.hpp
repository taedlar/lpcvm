// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#pragma once

#include <cstdint>
#include <utility>
#include <vector>
#include "symbol_table.hpp"
#include "const_pool.hpp"

/**
 * \brief Represents the virtual table for a runtime class, managing method
 * bindings and enabling dynamic dispatch.
 *
 * Public lookup filters private methods. Static lookup can include private local
 * definitions; ObjectClass applies the shared inheritance traversal to this table.
 */
class ObjectClass;

class VirtualTable {
public:
    VirtualTable(std::shared_ptr<ConstPool> name_pool) : name_pool_(std::move(name_pool)) {}
    ~VirtualTable() = default;

    /**
     * \brief Represents a method binding in the virtual table.
     */
    struct binding_s {
        SymbolSignature signature;
        int32_t inheriting;
        int32_t bytecode_offset;
        uint32_t bytecode_length;
        uint32_t num_mounts{0}; // peak number of lexical mount descriptors per call
        const ObjectClass* program{nullptr}; // implementation, retained by the inheritance graph
        int32_t variable_base{0}; // relative state offset from the binding's owning class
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

private:
    friend class SymbolTable;
    friend class LpcCompiler;

    std::shared_ptr<ConstPool> name_pool_;

    /**
     * \brief The list of method bindings in the virtual table, sorted by
     * method name. The method name must be interned in the constant pool.
     * The strong reference name_pool_ ensures that the string_view remains
     * valid.
     * 
     * Used for name-based method resolution at runtime.
     */
    std::vector<std::pair<std::string_view, std::size_t>> bindings_;

    std::vector<Binding> static_bindings_; // used for F_CALL static binding resolution
};
