// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include "lpc_types.hpp"
#include "object_class.hpp"
#include "object_state.hpp"
#include "vm_executor.hpp"
#include "vm_sandbox.hpp"

LpcObject::LpcObject(std::shared_ptr<FabricType> sb, std::shared_ptr<ObjectClass> program,
                     std::string_view name)
    : lpcvm::Object(sb),
      program_(std::move(program)), state_(nullptr) {
    if (!name.empty()) {
        if (!sb)
            throw std::invalid_argument("Named object requires a valid fabric");
        name_ = sb->make_shared_string(name);
    }
    if (program_) {
        program_->freeze();
        const auto& layout = program_->frozen_state_layout();
        state_ = std::unique_ptr<ObjectState>(new ObjectState(layout));
        initialize_status_storage(layout.num_statuses);
    }
}

LpcObject::~LpcObject() = default;

lpcvm::svalue_t& LpcObject::variable_at(std::size_t index) {
    if (!program_ || !state_)
        throw std::runtime_error("Object has no state");
    return state_->variable_at(program_->frozen_state_layout(), index);
}

const lpcvm::svalue_t& LpcObject::variable_at(std::size_t index) const {
    if (!program_ || !state_)
        throw std::runtime_error("Object has no state");
    return state_->variable_at(program_->frozen_state_layout(), index);
}

std::size_t LpcObject::status_index(std::size_t index) const {
    if (!program_ || !state_)
        throw std::runtime_error("Object has no state");
    return state_->status_index(program_->frozen_state_layout(), index);
}

void LpcObject::initialize_declarations() {
    if (!program_)
        return;
    auto self = LpcObjectRef::retain(this);
    const auto initialize = [&](const auto& visit, const ObjectClass& program, std::size_t base) -> void {
        for (std::size_t i = 0; i < program.num_inherits(); ++i) {
            const auto& edge = program.get_inherit(i);
            if (!edge.parent || edge.variable_base < 0)
                throw std::runtime_error("Inheritance has not been resolved");
            visit(visit, *edge.parent, base + static_cast<std::size_t>(edge.variable_base));
        }
        VirtualTable::Binding initializer{};
        if (!program.lookup_initializer(initializer))
            return;
        lpcvm::DataStack stack;
        lpcvm::ReturnStack control;
        lpcvm::Execution entry(retain_fabric());
        entry.with_execution_context(retain_fabric(), program.bytecode() + initializer.bytecode_offset,
                      initializer.bytecode_length, &program);
        entry.with_object(self, base);
        entry.num_mounts_ = initializer.num_mounts;
        if (entry.execute(control, stack) != 0 || stack.size() != 0 || control.size() != 0)
            throw std::runtime_error("Invalid declaration initializer result");
    };
    initialize(initialize, *program_, 0);
}

std::optional<std::size_t> LpcObject::resolve_status(void* member_identity) const {
    if (!program_ || !state_)
        return std::nullopt;
    const auto index = program_->lookup_status(static_cast<LpcString*>(member_identity)->view());
    if (!index)
        return std::nullopt;
    return status_index(*index);
}

LpcObject::MemberType LpcObject::query_member(void* member_identity) const {
    if (!member_identity || !program_)
        return NotSupported;
    return program_->lookup_method(static_cast<LpcString*>(member_identity)->view(), nullptr)
        ? Method : NotSupported;
}

int LpcObject::call_method(void* func_identity, lpcvm::DataStack* data_stack,
                           lpcvm::ReturnStack* return_stack, int num_args, bool has_keywords) {
    if (!func_identity || !data_stack || !return_stack || !program_ ||
        num_args < 0 || static_cast<std::size_t>(num_args) > data_stack->size())
        return -1;

    lpcvm::Execution entry(retain_fabric());
    if (!program_->lookup_method(static_cast<LpcString*>(func_identity)->view(), &entry))
        return -1;

    entry.with_object(LpcObjectRef::retain(this), entry.var0_);
    return entry.execute(*return_stack, *data_stack, static_cast<std::size_t>(num_args), has_keywords);
}

int LpcObject::call_create(lpcvm::DataStack* data_stack, lpcvm::ReturnStack* return_stack) {
    if (!data_stack || !return_stack || !program_ || !state_)
        return -1;

    lpcvm::Execution entry(retain_fabric());
    if (!program_->lookup_method("create", &entry, true))
        return -1;

    entry.with_object(LpcObjectRef::retain(this), entry.var0_);
    return entry.execute(*return_stack, *data_stack);
}

LpcObject::HandleType LpcObject::create(std::shared_ptr<FabricType> sb, std::string_view name, std::shared_ptr<ObjectClass> program) {
    if (name.empty())
        throw std::invalid_argument("Object name cannot be empty");
    if (!sb)
        throw std::invalid_argument("Named object requires a valid fabric");
    auto obj_ref = lpcvm::create_shared<LpcObject>(sb, program, name);
    return sb->emplace_object(obj_ref);
}
