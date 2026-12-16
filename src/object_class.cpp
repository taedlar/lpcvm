// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "lpc_parser.hpp"
#include "vm_executor.hpp"
#include "object_class.hpp"
#include <iterator>
#include <functional>
#include <set>

std::string_view ObjectClass::source_file() const {
    return source_file_ == ConstPool::INVALID_INDEX
        ? std::string_view{} : const_pool_->fetch_string(source_file_)->view();
}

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
    if (globals) {
        variable_names_.resize(num_vars);
        for (const auto& [name, entry] : globals->symbols()) {
            if (!entry->signature.b.is_function && !entry->signature.b.is_const &&
                entry->signature.b.data_type != T_RESOURCE &&
                entry->signature.b.data_type != T_INHERITANCE && entry->value &&
                std::holds_alternative<uint32_t>(*entry->value))
                variable_names_.at(std::get<uint32_t>(*entry->value)) = name;
        }
    }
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
        const auto count = inheritance.parent->num_variables_inheriting();
        if (total > INT32_MAX || count > INT32_MAX - total)
            throw std::length_error("Inherited state exceeds int32_t offsets");
        total += count;
    }
    return total;
}

void ObjectClass::inherit_from(std::shared_ptr<ObjectClass> parent, SymbolSignature signature) {
    if (!parent)
        throw std::invalid_argument("Inheritance parent must not be null");
    std::set<const ObjectClass*> ancestry{this};
    std::function<void(const ObjectClass*)> validate = [&](const ObjectClass* program) {
        if (!ancestry.insert(program).second)
            throw std::runtime_error("Cyclic inheritance");
        for (const auto& edge : program->inherits_) {
            if (!edge.parent)
                throw std::runtime_error("Inheritance parent has not been resolved");
            validate(edge.parent.get());
        }
        ancestry.erase(program);
    };
    validate(parent.get());
    const auto base = num_variables_inheriting();
    const auto count = parent->num_variables_inheriting();
    if (base > INT32_MAX || count > INT32_MAX - base)
        throw std::length_error("Inherited state exceeds int32_t offsets");
    Inheritance inheritance;
    inheritance.signature = signature;
    inheritance.variable_base = static_cast<int32_t>(base);
    inheritance.parent = std::move(parent);
    inherits_.push_back(std::move(inheritance));
}

bool ObjectClass::resolve_method(std::string_view name, VirtualTable::Binding& binding,
                                 bool static_lookup, std::optional<std::size_t> slot) const {
    if (!slot && virtual_table_ && virtual_table_->lookup(name, binding, static_lookup)) {
        binding.program = this;
        binding.variable_base = 0;
        return true;
    }
    const auto search_parent = [&](std::size_t index) {
        const auto& edge = inherits_.at(index);
        if (!static_lookup && edge.signature.b.is_private)
            return false;
        if (!edge.parent || edge.variable_base < 0)
            throw std::runtime_error("Inheritance has not been resolved");
        if (!edge.parent->resolve_method(name, binding))
            return false;
        if (binding.variable_base > INT32_MAX - edge.variable_base)
            throw std::length_error("Inherited state exceeds int32_t offsets");
        binding.variable_base += edge.variable_base;
        binding.inheriting = static_cast<int32_t>(index);
        return true;
    };
    if (slot)
        return search_parent(*slot);
    for (std::size_t i = inherits_.size(); i > 0; --i)
        if (search_parent(i - 1))
            return true;
    return false;
}

bool ObjectClass::lookup_method(const std::string_view name, lpcvm::Execution* entry) const {
    VirtualTable::Binding out_binding;
    if (resolve_method(name, out_binding)) {
        if (entry) {
            entry->start_ = out_binding.program->bytecode() + out_binding.bytecode_offset;
            entry->end_ = entry->start_ + out_binding.bytecode_length;
            entry->prog_ = out_binding.program;
            entry->num_mounts_ = out_binding.num_mounts;
            entry->var0_ = out_binding.variable_base;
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
