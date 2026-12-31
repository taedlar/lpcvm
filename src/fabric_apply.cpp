// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "fabric_apply.hpp"
#include "object_class.hpp"
#include "object_state.hpp"
#include "vm_executor.hpp"

namespace lpcvm {

int apply_resource_mount(ManagedRuntime& sb, LpcStringRef& resource, std::string_view request,
        std::string_view source_file, ObjectRef requester) {
    auto requested = sb.make_shared_string(request);
    auto source = sb.make_shared_string(source_file);
    resource = {};
    const auto master = sb.get_master();
    if (!master) {
        resource = std::move(requested);
        return LPCVM_APPLY_SUCCESS;
    }

    // Native method identities are interned in the receiver's fabric.
    const auto policy_fabric = master->retain_fabric();
    if (!policy_fabric)
        return LPCVM_APPLY_DENIED;
    const auto method = policy_fabric->make_shared_string("resource_mount");
    DataStack stack;
    ReturnStack control;
    stack.push(requested);
    stack.push(source);
    stack.push(ObjectHandle(requester));
    if (master->call_method(&*method, &stack, &control, 3) != 1 || stack.size() != 1)
        return LPCVM_APPLY_DENIED;
    const auto& result = stack.top();
    if (const auto* string = std::get_if<LpcStringRef>(&result); string && *string)
        resource = sb.make_shared_string((*string)->view());
    else if (const auto* buffer = std::get_if<LpcBufferRef>(&result); buffer && *buffer)
        resource = sb.make_shared_string((*buffer)->data);
    else if (std::holds_alternative<TemporaryString>(result))
        resource = sb.make_shared_string(stack.top_string());
    else
        return LPCVM_APPLY_DENIED;
    return LPCVM_APPLY_SUCCESS;
}

int apply_object_load(ManagedRuntime& sb, ObjectRef& object, std::string_view name,
        std::string_view source_file, ObjectRef requester, const PathType* load_path) {
    object = sb.find_object(name).lock();
    if (object) return LPCVM_APPLY_SUCCESS;
    const auto requested = sb.make_shared_string(name);
    const auto master = sb.get_master();
    if (master) {
        const auto policy_fabric = master->retain_fabric();
        if (!policy_fabric) return LPCVM_APPLY_DENIED;
        const auto method = policy_fabric->make_shared_string("object_load");
        DataStack stack;
        ReturnStack control;
        stack.push(requested);
        stack.push(sb.make_shared_string(source_file));
        stack.push(ObjectHandle(requester));
        if (master->call_method(&*method, &stack, &control, 3) != 1 || stack.size() != 1)
            return LPCVM_APPLY_DENIED;
        const bool allowed = std::visit([](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_integral_v<T>) return value != 0;
            else return false;
        }, stack.top());
        if (!allowed) return LPCVM_APPLY_DENIED;
    }
    const auto loaded = sb.load_object(
        load_path ? *load_path : PathType(std::string(requested->view()))).lock();
    if (!loaded)
        return LPCVM_APPLY_RESOURCE_NOT_FOUND;

    DataStack create_stack;
    ReturnStack create_control;
    try {
        const int result = (*loaded)->call_create(&create_stack, &create_control);
        if (result == -1) {
            if (!create_stack.empty() || !create_control.empty())
                throw std::runtime_error("Missing create method modified its call state");
        } else if (result < 0 || result > 1 ||
                   create_stack.size() != static_cast<std::size_t>(result) ||
                   !create_control.empty()) {
            throw std::runtime_error("Invalid create method stack result");
        }
    } catch (...) {
        sb.destruct_object(ObjectHandle(*loaded));
        throw;
    }

    object = *loaded;
    return LPCVM_APPLY_SUCCESS;
}

int apply_object_status(bool& value, const ObjectRef& object, void* member_identity) {
    value = false;
    const auto result = detail::query_object_status(object, member_identity, nullptr, 0);
    value = result.value_or(false);
    return LPCVM_APPLY_SUCCESS;
}

std::optional<bool> detail::query_object_status(const ObjectRef& object, void* member_identity,
        const ObjectClass* program, std::size_t site_index) {
    if (!object)
        throw std::invalid_argument("Status query requires an object");
    const auto fabric = object->retain_fabric();
    if (!fabric)
        throw std::runtime_error("Status query requires a live fabric");
    if (!member_identity)
        return std::nullopt;
    const auto identity = fabric->make_shared_string(static_cast<LpcString*>(member_identity)->view());
    if (const auto provided = fabric->query_object_status(object, *identity))
        return provided;
    if (auto* lpc_object = dynamic_cast<LpcObject*>(&*object);
        program && lpc_object && lpc_object->program_ptr() && lpc_object->state()) {
        const auto& site = program->status_query(site_index);
        const auto* receiver = lpc_object->program_ptr();
        const auto epoch = ObjectClass::layout_epoch();
        std::optional<std::size_t> index;
        if (!site.lookup(receiver->identity(), epoch, index)) {
            index = receiver->lookup_status(identity->view());
            if (index)
                index = lpc_object->state()->status_index(*index);
            site.remember(receiver->identity(), epoch, index);
        }
        if (!index)
            return std::nullopt;
        bool value = false;
        detail::apply_object_status(value, object, index);
        return value;
    }
    return object->query_status(&*identity);
}

void apply_uncaught_exception(ManagedRuntime& sb, const LpcMappingRef& error,
        ObjectRef party) noexcept {
    try {
        const auto master = sb.get_master();
        if (!master) return;
        const auto policy_fabric = master->retain_fabric();
        if (!policy_fabric) return;
        const auto method = policy_fabric->make_shared_string("uncaught_exception");
        DataStack stack;
        ReturnStack control;
        stack.push(error);
        stack.push(ObjectHandle(party));
        master->call_method(&*method, &stack, &control, 2);
    } catch (...) {
        // A failing reporter must not replace the original exception.
    }
}

} // namespace lpcvm
