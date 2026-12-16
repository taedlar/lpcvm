// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

#include "native_module.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

#include "vm_executor.hpp"

namespace {

static SValue container_value(const lpcvm::DataStack& stack, std::size_t slot,
                             const std::shared_ptr<ManagedRuntime>& fabric) {
    const auto& value = stack[slot];
    if (std::holds_alternative<TemporaryString>(value) || std::holds_alternative<LpcBufferRef>(value)) {
        if (!fabric)
            throw std::runtime_error("Unable to store a string without a fabric");
        return fabric->make_shared_string(stack.string_at(slot));
    }
    return value;
}

static int adjust_call_arguments(const SymbolSignature& signature, lpcvm::DataStack& stack, std::size_t fp,
                                 int num_args, bool has_keywords,
                                 const std::shared_ptr<ManagedRuntime>& fabric) {
    if (num_args < 0)
        throw std::runtime_error("Invalid argument count");

    const std::size_t actual = static_cast<std::size_t>(num_args);
    const std::size_t formal = signature.b.num_formal_params;
    if (formal > std::numeric_limits<int>::max())
        throw std::runtime_error("Formal parameter count exceeds limits");

    if (signature.b.is_vararg) {
        if (formal == 0)
            throw std::runtime_error("Vararg entry requires a final formal parameter");
        const std::size_t fixed = formal - 1;
        const std::size_t positional = actual - (has_keywords ? 1 : 0);
        if (positional > UINT32_MAX)
            throw std::length_error("Too many positional arguments");

        LpcMappingRef mapping;
        if (has_keywords) {
            const auto* supplied = std::get_if<LpcMappingRef>(&stack.top());
            if (!supplied || !*supplied)
                throw std::runtime_error("Expected a keyword argument mapping");
            mapping = *supplied;
        } else {
            if (!fabric)
                throw std::runtime_error("Vararg mapping creation requires a fabric");
            mapping = fabric->make_container<LpcMappingRef>(positional > fixed ? positional - fixed : 0);
        }

        for (std::size_t i = fixed; i < positional; ++i) {
            // Match integer literals: zero is signed, positive positions are unsigned.
            const SValue key = i == 0 ? SValue(int32_t{0}) : SValue(static_cast<uint32_t>(i));
            mapping->find_or_insert({key}).value = container_value(stack, fp + i, fabric);
        }

        if (has_keywords)
            stack.pop();
        if (positional > fixed)
            stack.pop_n(positional - fixed);
        else if (positional < fixed)
            stack.push_n(fixed - positional);
        stack.push(mapping);
        return static_cast<int>(formal);
    }

    if (actual < formal)
        stack.push_n(formal - actual);
    else if (actual > formal)
        stack.pop_n(actual - formal);
    return static_cast<int>(formal);
}

} // namespace

void NativeModule::add_prototype(std::string_view name, NativePrototype prototype) {
    if (!prototype)
        throw std::invalid_argument("Native prototype must not be null");
    if (finalized_)
        throw std::logic_error("NativeModule method table already finalized");
    auto fabric = retain_fabric();
    if (!fabric)
        throw std::runtime_error("NativeModule requires a live fabric to intern prototype names");
    prototypes_.push_back({fabric->make_shared_string(name), prototype});
}

void NativeModule::add_method(std::string_view name, SymbolSignature signature, NativeMethod method) {
    if (!method)
        throw std::invalid_argument("Native method must not be null");
    if (finalized_)
        throw std::logic_error("NativeModule method table already finalized");
    auto fabric = retain_fabric();
    if (!fabric)
        throw std::runtime_error("NativeModule requires a live fabric to intern method names");

    MethodEntry entry;
    entry.name = fabric->make_shared_string(name);
    entry.signature = signature;
    entry.method = method;
    methods_.push_back(std::move(entry));
}

std::vector<NativeModule::ExportedMethod> NativeModule::export_methods() const {
    if (!finalized_)
        throw std::logic_error("NativeModule must be finalized before exporting methods");
    std::vector<ExportedMethod> exported;
    exported.reserve(methods_.size());
    for (const auto& entry : methods_)
        exported.push_back({entry.name, entry.signature});
    return exported;
}

void NativeModule::import_method(lpcvm::SharedPtr<NativeModule> source, std::string_view name) {
    if (!source || std::addressof(*source) == this)
        throw std::invalid_argument("NativeModule import requires a non-null source other than itself");
    if (finalized_)
        throw std::logic_error("NativeModule method table already finalized");

    const auto exported = source->export_methods();
    const auto method = std::find_if(exported.begin(), exported.end(), [name](const ExportedMethod& entry) {
        return entry.name->view() == name;
    });
    if (method == exported.end())
        throw std::invalid_argument("NativeModule source does not export the requested method");
    if (std::any_of(methods_.begin(), methods_.end(), [name](const MethodEntry& entry) {
            return entry.name->view() == name;
        }))
        throw std::invalid_argument("NativeModule method '" + std::string(name) +
                                    "' already exists; use an aliased mount instead");
    const auto original = std::lower_bound(
        source->methods_.begin(), source->methods_.end(), std::addressof(*method->name),
        [](const MethodEntry& entry, const LpcString* identity) {
            return std::less<const LpcString*>{}(entry.identity(), identity);
        });
    auto fabric = retain_fabric();
    if (!fabric)
        throw std::runtime_error("NativeModule requires a live fabric to intern method names");

    MethodEntry entry;
    entry.name = fabric->make_shared_string(name);
    entry.signature = method->signature;
    entry.method = original->method;
    entry.source = original->source ? original->source : std::move(source);
    methods_.push_back(std::move(entry));
}

void NativeModule::finalize_methods() {
    const auto by_identity = [](const MethodEntry& lhs, const MethodEntry& rhs) {
        return std::less<const LpcString*>{}(lhs.identity(), rhs.identity());
    };

    std::sort(methods_.begin(), methods_.end(), by_identity);

    const auto duplicates = std::adjacent_find(
        methods_.begin(), methods_.end(), [](const MethodEntry& lhs, const MethodEntry& rhs) {
            return lhs.identity() == rhs.identity();
        });
    if (duplicates != methods_.end())
        throw std::invalid_argument("NativeModule methods must have unique names");

    std::sort(prototypes_.begin(), prototypes_.end(), [](const auto& lhs, const auto& rhs) {
        return std::less<const LpcString*>{}(std::addressof(*lhs.name), std::addressof(*rhs.name));
    });
    for (std::size_t i = 0; i < prototypes_.size(); ++i) {
        const auto* name = std::addressof(*prototypes_[i].name);
        if (i && prototypes_[i - 1].name == prototypes_[i].name)
            throw std::invalid_argument("NativeModule prototypes must have unique names");
        const auto method = std::lower_bound(methods_.begin(), methods_.end(), name,
            [](const MethodEntry& entry, const LpcString* key) {
                return std::less<const LpcString*>{}(entry.identity(), key);
            });
        if (method != methods_.end() && method->identity() == name)
            throw std::invalid_argument("NativeModule method and prototype names must be distinct");
    }
    finalized_ = true;
}

NativeModule::MemberType NativeModule::query_member(void* member_identity) const {
    if (!finalized_ || !member_identity)
        return NotSupported;
    const auto* identity = static_cast<const LpcString*>(member_identity);
    const auto method = std::lower_bound(methods_.begin(), methods_.end(), identity,
        [](const MethodEntry& entry, const LpcString* key) {
            return std::less<const LpcString*>{}(entry.identity(), key);
        });
    if (method != methods_.end() && method->identity() == identity)
        return Method;
    const auto prototype = std::lower_bound(prototypes_.begin(), prototypes_.end(), identity,
        [](const PrototypeEntry& entry, const LpcString* key) {
            return std::less<const LpcString*>{}(std::addressof(*entry.name), key);
        });
    return prototype != prototypes_.end() && std::addressof(*prototype->name) == identity
        ? Prototype : NotSupported;
}

int NativeModule::call_method(void* func_identity, lpcvm::DataStack* data_stack,
                              lpcvm::ReturnStack* return_stack, int num_args, bool has_keywords) {
    if (!finalized_ || !func_identity)
        return -1;
    if (!data_stack || !return_stack || num_args < 0 ||
        static_cast<std::size_t>(num_args) > data_stack->size())
        return -1;
    if (has_keywords && (num_args == 0 || !std::holds_alternative<LpcMappingRef>(data_stack->top()) ||
                         !std::get<LpcMappingRef>(data_stack->top())))
        throw std::runtime_error("Expected a keyword argument mapping");

    const auto* identity = static_cast<const LpcString*>(func_identity);
    const auto it = std::lower_bound(
        methods_.begin(), methods_.end(), identity, [](const MethodEntry& entry, const LpcString* key) {
            return std::less<const LpcString*>{}(entry.identity(), key);
        });
    if (it == methods_.end() || it->identity() != identity)
        return -1;

    const std::size_t fp = data_stack->size() - static_cast<std::size_t>(num_args);
    auto* receiver = it->source ? std::addressof(*it->source) : this;
    const auto fabric = receiver->retain_fabric();
    if (it->source && !fabric)
        throw std::runtime_error("NativeModule import requires a live source fabric");
    const int adjusted = adjust_call_arguments(it->signature, *data_stack, fp, num_args, has_keywords, fabric);
    const int result = it->method(receiver, data_stack, return_stack, adjusted);
    if (result < 0)
        throw std::runtime_error("Native method returned an invalid result count");
    return result;
}

int NativeModule::clone_prototype(void* member_identity, lpcvm::DataStack* data_stack,
                                  lpcvm::ReturnStack* return_stack, int num_initializers) {
    if (!finalized_ || !member_identity || !data_stack || !return_stack || num_initializers < 0 ||
        static_cast<std::size_t>(num_initializers) > data_stack->size() / 2)
        return -1;
    const auto* identity = static_cast<const LpcString*>(member_identity);
    const auto it = std::lower_bound(prototypes_.begin(), prototypes_.end(), identity,
        [](const PrototypeEntry& entry, const LpcString* key) {
            return std::less<const LpcString*>{}(std::addressof(*entry.name), key);
        });
    if (it == prototypes_.end() || std::addressof(*it->name) != identity)
        return -1;
    const auto size = data_stack->size();
    const auto frames = return_stack->size();
    const int result = it->factory(this, data_stack, return_stack, num_initializers);
    if (result == -1 && data_stack->size() == size && return_stack->size() == frames)
        return -1;
    if (result != 1 || data_stack->size() != size - 2 * static_cast<std::size_t>(num_initializers) + 1 ||
        return_stack->size() != frames)
        throw std::runtime_error("Invalid prototype factory stack result");
    const auto* handle = std::get_if<lpcvm::ObjectHandle>(&data_stack->top());
    const auto object = handle ? handle->lock() : std::nullopt;
    const auto fabric = retain_fabric();
    if (!object || !fabric || (*object)->retain_fabric() != fabric || (*object)->name().empty() ||
        !(fabric->find_object((*object)->name()) == *handle))
        throw std::runtime_error("Prototype factory must return a registered object handle");
    return 1;
}

