// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "lpc_parser.hpp"
#include "vm_executor.hpp"
#include "object_class.hpp"
#include "object_state.hpp"
#include <algorithm>
#include <atomic>
#include <iterator>
#include <functional>
#include <limits>
#include <set>

namespace {
// An inheritance change can affect lookups and layouts of any descendant.
std::atomic<uint64_t> current_layout_epoch{1};
// Never reuse a class identity, even after its address is recycled.
std::atomic<uint64_t> next_class_identity{1};

uint64_t allocate_class_identity() {
    auto identity = next_class_identity.load(std::memory_order_relaxed);
    do {
        if (identity == std::numeric_limits<uint64_t>::max())
            throw std::overflow_error("Object class identity exhausted");
    } while (!next_class_identity.compare_exchange_weak(
        identity, identity + 1, std::memory_order_relaxed));
    return identity;
}

void invalidate_layouts() {
    auto epoch = current_layout_epoch.load(std::memory_order_relaxed);
    do {
        if (epoch == std::numeric_limits<uint64_t>::max())
            throw std::overflow_error("Object layout generation exhausted");
    } while (!current_layout_epoch.compare_exchange_weak(
        epoch, epoch + 1, std::memory_order_relaxed));
}
}

ObjectClass::Identity::Identity() : value(allocate_class_identity()) {}
ObjectClass::Identity::Identity(const Identity&) : Identity() {}
ObjectClass::Identity& ObjectClass::Identity::operator=(const Identity&) {
    invalidate_layouts();
    value = allocate_class_identity();
    return *this;
}

uint64_t ObjectClass::layout_epoch() noexcept {
    return current_layout_epoch.load(std::memory_order_relaxed);
}

uint32_t ObjectClass::add_status_query(ConstPool::IndexType name, bool module) {
    if (status_queries_.size() >= std::numeric_limits<uint32_t>::max())
        throw std::length_error("Too many status query sites");
    const auto index = static_cast<uint32_t>(status_queries_.size());
    status_queries_.emplace_back(name, module);
    return index;
}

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
            const bool variable = !entry->signature.b.is_function && !entry->signature.b.is_const &&
                entry->signature.b.data_type != T_RESOURCE &&
                entry->signature.b.data_type != T_INHERITANCE && entry->value &&
                std::holds_alternative<uint32_t>(*entry->value);
            const bool status = entry->signature.b.data_type == T_STATUS && entry->value &&
                std::holds_alternative<uint32_t>(*entry->value);
            if (variable || status) {
                if (!consts)
                    throw std::invalid_argument("Object class names require a constant table");
                auto interned = consts->intern_string(name);
                const auto index = std::get<uint32_t>(*entry->value);
                if (variable)
                    variable_names_.at(index) = interned;
                if (status)
                    statuses_.emplace(std::move(interned), Status{index,
                        static_cast<bool>(entry->signature.b.is_public)});
            }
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

bool ObjectClass::is_status_variable(std::size_t index) const {
    for (const auto& [name, status] : statuses_)
        if (status.index == index)
            return true;
    return false;
}

std::optional<std::size_t> ObjectClass::lookup_status(std::string_view name) const {
    if (const auto it = statuses_.find(name); it != statuses_.end())
        return it->second.is_public ? std::optional<std::size_t>(it->second.index) : std::nullopt;
    for (std::size_t i = inherits_.size(); i > 0; --i) {
        const auto& edge = inherits_[i - 1];
        if (!edge.signature.b.is_public)
            continue;
        if (!edge.parent || edge.variable_base < 0)
            throw std::runtime_error("Inheritance has not been resolved");
        if (const auto index = edge.parent->lookup_status(name))
            return static_cast<std::size_t>(edge.variable_base) + *index;
    }
    return std::nullopt;
}

void ObjectClass::initialize_status_defaults(ObjectState& state, std::size_t base) const {
    for (const auto& [name, status] : statuses_)
        state.set_status(base + status.index, false);
    for (const auto& edge : inherits_) {
        if (!edge.parent || edge.variable_base < 0)
            throw std::runtime_error("Inheritance has not been resolved");
        edge.parent->initialize_status_defaults(state, base + static_cast<std::size_t>(edge.variable_base));
    }
}

std::shared_ptr<const ObjectStateLayout> ObjectClass::state_layout() const {
    const auto epoch = layout_epoch();
    const auto cached = std::atomic_load_explicit(&state_layout_cache_, std::memory_order_acquire);
    if (cached && cached->epoch == epoch)
        return cached->layout;

    const auto size = num_variables_inheriting();
    if (size > INT32_MAX)
        throw std::length_error("Object state exceeds int32_t offsets");
    auto layout = std::make_shared<ObjectStateLayout>();
    layout->slots.resize(size, ObjectStateLayout::unassigned);
    const auto visit = [&](const auto& self, const ObjectClass& program, std::size_t base) -> void {
        if (base > layout->slots.size() || program.num_variables_ > layout->slots.size() - base)
            throw std::runtime_error("Invalid inherited state layout");
        for (std::size_t i = 0; i < program.num_variables_; ++i)
            if (layout->slots[base + i] != ObjectStateLayout::unassigned)
                throw std::runtime_error("Overlapping inherited state layout");
        for (const auto& [name, status] : program.statuses_) {
            if (status.index >= program.num_variables_ ||
                layout->num_statuses >= ObjectStateLayout::status_marker - 1)
                throw std::runtime_error("Invalid status layout");
            layout->slots[base + status.index] =
                ObjectStateLayout::status_marker | static_cast<uint32_t>(layout->num_statuses++);
        }
        for (std::size_t i = 0; i < program.num_variables_; ++i)
            if (layout->slots[base + i] == ObjectStateLayout::unassigned)
                layout->slots[base + i] = static_cast<uint32_t>(layout->num_values++);
        for (const auto& edge : program.inherits_) {
            if (!edge.parent || edge.variable_base < 0)
                throw std::runtime_error("Inheritance has not been resolved");
            self(self, *edge.parent, base + static_cast<std::size_t>(edge.variable_base));
        }
    };
    visit(visit, *this, 0);
    if (std::find(layout->slots.begin(), layout->slots.end(), ObjectStateLayout::unassigned) != layout->slots.end())
        throw std::runtime_error("Incomplete inherited state layout");
    auto result = std::make_shared<const StateLayoutCache>(StateLayoutCache{std::move(layout), epoch});
    std::atomic_store_explicit(&state_layout_cache_, result, std::memory_order_release);
    return result->layout;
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

void ObjectClass::inherit_from(std::shared_ptr<ObjectClass> parent) {
    SymbolSignature signature{};
    signature.b.is_public = 1;
    inherit_from(std::move(parent), signature);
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
    invalidate_layouts();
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
        if (!static_lookup && !edge.signature.b.is_public)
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
