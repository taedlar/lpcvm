// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "lpc_parser.hpp"
#include "vm_executor.hpp"
#include "object_class.hpp"
#include <iterator>

void ObjectClass::set_source_location(std::size_t bytecode_offset, ConstPool::IndexType file_name, ConstPool::IndexType func_name, int lineno, int column) {
    if (!const_pool_)
        throw std::runtime_error("Source location requires a constant pool");
    SourceLocation loc{
        file_name == ConstPool::INVALID_INDEX ? std::string_view("<unknown-file>") : const_pool_->fetch_string(file_name)->view(),
        func_name == ConstPool::INVALID_INDEX ? std::string_view("") : const_pool_->fetch_string(func_name)->view(),
        lineno,
        column
    };
    source_locations_.insert_or_assign(bytecode_offset, loc);
}

std::optional<ObjectClass::SourceLocation> ObjectClass::lookup_source_location(const uint8_t* pc) const {
    if (!pc || bytecode_.empty() || source_locations_.empty())
        return std::nullopt;

    const auto address = reinterpret_cast<std::uintptr_t>(pc);
    const auto start = reinterpret_cast<std::uintptr_t>(bytecode_.data());
    if (address < start || address - start >= bytecode_.size())
        return std::nullopt;

    const auto next = source_locations_.upper_bound(address - start);
    if (next == source_locations_.begin())
        return std::nullopt;
    return std::prev(next)->second;
}

ObjectClass::ObjectClass(std::size_t num_vars, ConstTable* consts, SymbolTable* globals)
    : num_variables_(num_vars) {
    if (consts) {
        if (globals) {
            globals->emit_names(consts);
        }
        const_pool_ = consts->freeze();
    }
    virtual_table_ = std::make_shared<VirtualTable>(const_pool_);
}

std::size_t ObjectClass::num_variables_inheriting() const {
    std::size_t total = num_variables_;
    for (const auto& inheritance : inherits_) {
        if (!inheritance.parent)
            throw std::runtime_error("Inheritance parent has not been resolved");
        total += inheritance.parent->num_variables_inheriting();
    }
    return total;
}

void ObjectClass::inherit_from(std::shared_ptr<ObjectClass> parent) {
    if (!parent)
        throw std::invalid_argument("Inheritance parent must not be null");
    Inheritance inheritance;
    inheritance.parent = std::move(parent);
    inherits_.push_back(std::move(inheritance));
}

bool ObjectClass::lookup_method(const std::string_view name, lpcvm::Execution* entry) const {
    VirtualTable::Binding out_binding;
    if (virtual_table_ && virtual_table_->lookup(name, out_binding)) {
        if (entry) {
            entry->start_ = bytecode_.data() + out_binding.bytecode_offset;
            entry->end_ = entry->start_ + out_binding.bytecode_length;
            entry->prog_ = this;
            entry->num_mounts_ = out_binding.num_mounts;
            entry->var0_ = 0; // TODO: lookup inheritance mapping of globals
        }
        return true;
    }
    return false;
}

const VirtualTable::Binding& ObjectClass::get_method(std::size_t index) const {
    if (!virtual_table_)
        throw std::runtime_error("VirtualTable not initialized");
    return (*virtual_table_)[index];
}
