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
#include <mutex>
#include <set>

namespace {
// An inheritance change can affect lookups of any descendant.
std::atomic<uint64_t> current_layout_epoch{1};
// Never reuse a class identity, even after its address is recycled.
std::atomic<uint64_t> next_class_identity{1};
std::mutex layout_freeze_mutex;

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

uint64_t ObjectClass::layout_epoch() noexcept {
    return current_layout_epoch.load(std::memory_order_relaxed);
}

std::string_view ObjectClass::source_file() const {
    return source_file_ == ConstPool::INVALID_INDEX
        ? std::string_view{} : const_pool_->fetch_string(source_file_)->view();
}

void ObjectClass::set_source_location(std::size_t bytecode_offset, ConstPool::IndexType file_name, ConstPool::IndexType func_name, int lineno, int column) {
    if (identity_.frozen)
        throw std::runtime_error("Cannot change an instantiated object class");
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

ObjectClass::ObjectClass(std::size_t num_vars, ConstTable* consts, SymbolTable* globals,
                         std::size_t num_methods, bool allow_implicit_create)
    : num_own_variables_(num_vars) {
    struct StatusBinding {
        ConstPool::IndexType name;
        SymbolSignature signature;
        uint32_t index;
    };
    std::vector<StatusBinding> statuses;
    if (globals) {
        for (const auto& [name, entry] : globals->symbols()) {
            const bool status = !entry->signature.b.is_function &&
                entry->signature.b.data_type == T_STATUS && entry->value &&
                std::holds_alternative<uint32_t>(*entry->value);
            if (status) {
                if (!consts)
                    throw std::invalid_argument("Status names require a constant table");
                statuses.push_back({consts->find_or_add(std::string_view(name)),
                                    entry->signature, std::get<uint32_t>(*entry->value)});
            }
        }
    }
    if (consts) {
        if (globals) {
            globals->emit_names(consts, allow_implicit_create);
        }
        const_pool_ = consts->freeze();
    }
    virtual_table_ = std::make_shared<VirtualTable>(const_pool_, num_methods, statuses.size());
    for (const auto& status : statuses)
        virtual_table_->add_status(status.name, status.signature, status.index);
}

ObjectClass::ObjectClass(const ObjectClass& other)
    : identity_(other.identity_), source_file_(other.source_file_), bytecode_(other.bytecode_),
      inherits_(other.inherits_), global_mounts_(other.global_mounts_),
      const_pool_(other.const_pool_), virtual_table_(other.virtual_table_),
      num_own_variables_(other.num_own_variables_), source_locations_(other.source_locations_) {}

ObjectClass& ObjectClass::operator=(const ObjectClass& other) {
    if (identity_.frozen)
        throw std::runtime_error("Cannot replace an instantiated object class");
    if (this == &other)
        return *this;
    ObjectClass copy(other);
    invalidate_layouts();
    using std::swap;
    swap(identity_.value, copy.identity_.value);
    swap(source_file_, copy.source_file_);
    swap(bytecode_, copy.bytecode_);
    swap(inherits_, copy.inherits_);
    swap(global_mounts_, copy.global_mounts_);
    swap(const_pool_, copy.const_pool_);
    swap(virtual_table_, copy.virtual_table_);
    swap(num_own_variables_, copy.num_own_variables_);
    swap(state_layout_, copy.state_layout_);
    swap(source_locations_, copy.source_locations_);
    return *this;
}

ObjectClass::~ObjectClass() = default;

ManagedRuntime* ObjectClass::graph_fabric() const {
    auto* fabric = this->fabric();
    for (const auto& edge : inherits_) {
        if (!edge.parent)
            throw std::runtime_error("Inheritance parent has not been resolved");
        auto* parent_fabric = edge.parent->graph_fabric();
        if (fabric && parent_fabric && fabric != parent_fabric)
            throw std::invalid_argument("Inheritance requires a single compilation fabric");
        if (!fabric)
            fabric = parent_fabric;
    }
    return fabric;
}

void ObjectClass::require_fabric(const ManagedRuntime* fabric) const {
    // Frozen graphs have already been validated and cannot change.
    const auto* compiled = identity_.frozen.load(std::memory_order_acquire) && const_pool_
        ? this->fabric() : graph_fabric();
    if (compiled && compiled != fabric)
        throw std::invalid_argument("Object class belongs to a different fabric");
}

bool ObjectClass::lookup_initializer(VirtualTable::Binding& binding) const {
    return virtual_table_->lookup(VirtualTable::initializer_name, binding, true);
}

bool ObjectClass::is_status_variable(std::size_t index) const {
    bool found = false;
    virtual_table_->for_each_status([&](const auto& status) {
        found = found || status.status_index == index;
    });
    return found;
}

std::optional<std::size_t> ObjectClass::lookup_status(std::string_view name) const {
    VirtualTable::Binding status;
    if (virtual_table_->lookup_status(name, status))
        return status.signature.b.is_public ? std::optional<std::size_t>(status.status_index) : std::nullopt;
    for (std::size_t i = inherits_.size(); i > 0; --i) {
        const auto& edge = inherits_[i - 1];
        if (!edge.is_direct() || !edge.signature.b.is_public)
            continue;
        if (!edge.parent || edge.variable_base < 0)
            throw std::runtime_error("Inheritance has not been resolved");
        if (const auto index = edge.parent->lookup_status(name))
            return static_cast<std::size_t>(edge.variable_base) + *index;
    }
    return std::nullopt;
}

std::unique_ptr<const ObjectStateLayout> ObjectClass::build_state_layout() const {
    const auto size = num_variables_inheriting();
    if (size > INT32_MAX)
        throw std::length_error("Object state exceeds int32_t offsets");
    auto layout = std::make_unique<ObjectStateLayout>();
    layout->slots.resize(size, ObjectStateLayout::unassigned);
    const auto visit = [&](const auto& self, const ObjectClass& program, std::size_t base) -> void {
        if (base > layout->slots.size() || program.num_own_variables_ > layout->slots.size() - base)
            throw std::runtime_error("Invalid inherited state layout");
        for (std::size_t i = 0; i < program.num_own_variables_; ++i)
            if (layout->slots[base + i] != ObjectStateLayout::unassigned)
                throw std::runtime_error("Overlapping inherited state layout");
        program.virtual_table_->for_each_status([&](const auto& status) {
            if (status.status_index >= program.num_own_variables_ ||
                layout->num_statuses >= ObjectStateLayout::status_marker - 1)
                throw std::runtime_error("Invalid status layout");
            layout->slots[base + status.status_index] =
                ObjectStateLayout::status_marker | static_cast<uint32_t>(layout->num_statuses++);
        });
        for (std::size_t i = 0; i < program.num_own_variables_; ++i)
            if (layout->slots[base + i] == ObjectStateLayout::unassigned)
                layout->slots[base + i] = static_cast<uint32_t>(layout->num_values++);
        for (const auto& edge : program.inherits_) {
            if (!edge.is_direct())
                continue;
            if (!edge.parent || edge.variable_base < 0)
                throw std::runtime_error("Inheritance has not been resolved");
            self(self, *edge.parent, base + static_cast<std::size_t>(edge.variable_base));
        }
    };
    visit(visit, *this, 0);
    if (std::find(layout->slots.begin(), layout->slots.end(), ObjectStateLayout::unassigned) != layout->slots.end())
        throw std::runtime_error("Incomplete inherited state layout");
    return layout;
}

void ObjectClass::freeze() {
    if (identity_.frozen.load(std::memory_order_acquire))
        return;
    std::lock_guard lock(layout_freeze_mutex);
    if (identity_.frozen)
        return;
    graph_fabric();
    std::vector<std::pair<ObjectClass*, std::unique_ptr<const ObjectStateLayout>>> graph;
    const auto collect = [&](const auto& self, ObjectClass& program) -> void {
        if (program.identity_.frozen ||
            std::find_if(graph.begin(), graph.end(), [&](const auto& entry) {
                return entry.first == &program;
            }) != graph.end())
            return;
        graph.emplace_back(&program, nullptr);
        for (const auto& edge : program.inherits_) {
            if (!edge.parent)
                throw std::runtime_error("Inheritance parent has not been resolved");
            self(self, *edge.parent);
        }
    };
    collect(collect, *this);
    for (auto& [program, layout] : graph)
        layout = program->build_state_layout();
    for (auto& [program, layout] : graph)
        program->state_layout_ = std::move(layout);
    for (auto& [program, layout] : graph)
        program->identity_.frozen.store(true, std::memory_order_release);
}

std::size_t ObjectClass::num_variables_inheriting() const {
    std::size_t total = num_own_variables_;
    for (const auto& inheritance : inherits_) {
        if (!inheritance.is_direct())
            continue;
        if (!inheritance.parent)
            throw std::runtime_error("Inheritance parent has not been resolved");
        const auto count = inheritance.parent->num_variables_inheriting();
        if (total > INT32_MAX || count > INT32_MAX - total)
            throw std::length_error("Inherited state exceeds int32_t offsets");
        total += count;
    }
    return total;
}

std::size_t ObjectClass::num_inherits() const {
    return std::count_if(inherits_.begin(), inherits_.end(),
                         [](const auto& edge) { return edge.is_direct(); });
}

std::size_t ObjectClass::direct_inherit_index(std::size_t index) const {
    for (std::size_t i = 0; i < inherits_.size(); ++i) {
        if (inherits_[i].is_direct()) {
            if (index == 0)
                return i;
            --index;
        }
    }
    throw std::out_of_range("Direct inheritance index out of range");
}

const ObjectClass::Inheritance& ObjectClass::get_inherit(std::size_t index) const {
    return inherits_.at(direct_inherit_index(index));
}

void ObjectClass::inherit_from(std::shared_ptr<ObjectClass> parent) {
    SymbolSignature signature{};
    signature.b.is_public = 1;
    inherit_from(std::move(parent), signature);
}

void ObjectClass::inherit_from(std::shared_ptr<ObjectClass> parent, SymbolSignature signature) {
    if (identity_.frozen)
        throw std::runtime_error("Cannot change an instantiated object class");
    if (!parent)
        throw std::invalid_argument("Inheritance parent must not be null");
    const auto* fabric = graph_fabric();
    const auto* parent_fabric = parent->graph_fabric();
    if (fabric && parent_fabric && fabric != parent_fabric)
        throw std::invalid_argument("Inheritance requires a single compilation fabric");
    std::set<const ObjectClass*> ancestry{this};
    std::function<void(const ObjectClass*)> validate = [&](const ObjectClass* program) {
        if (!ancestry.insert(program).second)
            throw std::runtime_error("Cyclic inheritance");
        // Cached paths retain their targets even if an ancestor later changes.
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
    if (inherits_.size() > INT32_MAX)
        throw std::length_error("Too many inheritance paths");
    Inheritance inheritance;
    inheritance.signature = signature;
    inheritance.variable_base = static_cast<int32_t>(base);
    inheritance.parent = std::move(parent);
    invalidate_layouts();
    inherits_.push_back(std::move(inheritance));
}

int32_t ObjectClass::register_inheritance_path(const std::vector<std::size_t>& path) {
    if (path.empty())
        return -1;
    auto it = path.rbegin();
    auto index = *it;
    if (index >= inherits_.size() || !inherits_[index].is_direct())
        throw std::runtime_error("Invalid direct inheritance path");
    while (++it != path.rend()) {
        const auto& prefix = inherits_.at(index);
        if (!prefix.parent || prefix.variable_base < 0)
            throw std::runtime_error("Inheritance has not been resolved");
        const auto& edge = prefix.parent->inherits_.at(*it);
        if (!edge.is_direct() || !edge.parent || edge.variable_base < 0)
            throw std::runtime_error("Invalid inherited path");
        if (prefix.variable_base > INT32_MAX - edge.variable_base)
            throw std::length_error("Inherited state exceeds int32_t offsets");
        const auto base = prefix.variable_base + edge.variable_base;
        const auto found = std::find_if(inherits_.begin(), inherits_.end(), [&](const auto& candidate) {
            return candidate.path_parent == static_cast<int32_t>(index) &&
                candidate.path_edge == *it && candidate.parent == edge.parent &&
                candidate.variable_base == base;
        });
        if (found != inherits_.end()) {
            index = static_cast<std::size_t>(found - inherits_.begin());
            continue;
        }
        if (inherits_.size() > INT32_MAX)
            throw std::length_error("Too many inheritance paths");
        Inheritance inherited;
        inherited.parent = edge.parent;
        inherited.signature = edge.signature;
        inherited.variable_base = base;
        inherited.path_parent = static_cast<int32_t>(index);
        if (*it > UINT32_MAX)
            throw std::length_error("Inheritance edge index exceeds uint32_t");
        inherited.path_edge = static_cast<uint32_t>(*it);
        index = inherits_.size();
        inherits_.push_back(std::move(inherited));
    }
    return static_cast<int32_t>(index);
}

template<typename Name>
bool ObjectClass::resolve_method_impl(Name name, ResolvedMethod& result,
                                      bool static_lookup, std::optional<std::size_t> slot,
                                      std::vector<std::size_t>* path) const {
    if (!slot && virtual_table_ && virtual_table_->lookup(name, result.binding, static_lookup)) {
        result.program = this;
        result.variable_base = 0;
        return true;
    }
    const auto search_parent = [&](std::size_t index) {
        const auto& edge = inherits_.at(index);
        if (!edge.is_direct())
            return false;
        if (!static_lookup && !edge.signature.b.is_public)
            return false;
        if (!edge.parent || edge.variable_base < 0)
            throw std::runtime_error("Inheritance has not been resolved");
        if (!edge.parent->resolve_method_impl(name, result, false, {}, path))
            return false;
        if (result.variable_base > INT32_MAX - edge.variable_base)
            throw std::length_error("Inherited state exceeds int32_t offsets");
        result.variable_base += edge.variable_base;
        if (path)
            path->push_back(index);
        return true;
    };
    if (slot)
        return search_parent(direct_inherit_index(*slot));
    for (std::size_t i = inherits_.size(); i > 0; --i)
        if (search_parent(i - 1))
            return true;
    return false;
}

bool ObjectClass::resolve_method(std::string_view name, ResolvedMethod& result,
                                 bool static_lookup, std::optional<std::size_t> slot,
                                 std::vector<std::size_t>* path) const {
    return resolve_method_impl(name, result, static_lookup, slot, path);
}

bool ObjectClass::lookup_method(const std::string_view name, lpcvm::Execution* entry,
                                bool static_lookup) const {
    ResolvedMethod result;
    if (resolve_method(name, result, static_lookup)) {
        if (entry)
            result.bind(*entry);
        return true;
    }
    return false;
}

bool ObjectClass::lookup_method(void* identity, lpcvm::Execution* entry,
                                bool static_lookup) const {
    if (!identity)
        return false;
    ResolvedMethod result;
    if (resolve_method_impl(identity, result, static_lookup, {}, nullptr)) {
        if (entry)
            result.bind(*entry);
        return true;
    }
    return false;
}

void ObjectClass::ResolvedMethod::bind(lpcvm::Execution& entry) const {
    if (!program)
        throw std::invalid_argument("Resolved method has no program");
    entry.start_ = program->bytecode() + binding.bytecode_offset;
    entry.end_ = entry.start_ + binding.bytecode_length;
    entry.prog_ = program;
    entry.num_mounts_ = binding.num_mounts;
    entry.var0_ = variable_base;
}

const VirtualTable::Binding& ObjectClass::get_method(std::size_t index) const {
    if (!virtual_table_)
        throw std::runtime_error("VirtualTable not initialized");
    const auto& binding = (*virtual_table_)[index];
    if (!binding.signature.b.is_function)
        throw std::runtime_error("Binding is not a method");
    return binding;
}
