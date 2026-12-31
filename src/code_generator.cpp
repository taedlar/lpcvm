// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

#include "config.hpp"
#include "code_generator.hpp"
#include <algorithm>
#include <set>
#include <stdexcept>
#include <variant>

using namespace lpcvm;

static bool is_scalar_string(const AST::Variable& variable) {
    return variable.entry && variable.entry->signature.b.data_type == T_STRING &&
        !variable.entry->signature.b.is_array && !variable.entry->signature.b.is_function;
}

static bool collect_string_terms(const ASTNode& expression, std::vector<const ASTNode*>& terms) {
    if (const auto* binary = std::get_if<AST::BinaryOp>(&expression.node)) {
        return binary->arg == oparg::ADD && binary->lhs && binary->rhs &&
            collect_string_terms(*binary->lhs, terms) && collect_string_terms(*binary->rhs, terms);
    }
    if (const auto* variable = std::get_if<AST::Variable>(&expression.node)) {
        if (!is_scalar_string(*variable))
            return false;
    } else if (!std::holds_alternative<AST::StringLiteral>(expression.node)) {
        return false;
    }
    terms.push_back(&expression);
    return true;
}

static void reject_nested_switch_labels(const ASTNode& node) {
    const auto visit = [](const std::unique_ptr<ASTNode>& child) {
        if (child)
            reject_nested_switch_labels(*child);
    };
    std::visit(overloaded {
        [&](const AST::Switch& v) { visit(v.condition); },
        [](const AST::SwitchLabel&) {
            throw std::runtime_error("Switch labels must be directly in the switch body");
        },
        [&](const AST::Block& v) { visit(v.stmts); },
        [&](const AST::List& v) { for (const auto& elt : v.elts) reject_nested_switch_labels(elt); },
        [&](const AST::Cond& v) { visit(v.condition); visit(v.body); visit(v.else_body); },
        [&](const AST::PreTestedLoop& v) { visit(v.condition); visit(v.step); visit(v.body); },
        [&](const AST::PostTestedLoop& v) { visit(v.body); visit(v.condition); },
        [&](const AST::IterativeLoop& v) {
            if (v.bindings) { visit(v.bindings->key); visit(v.bindings->value); }
            visit(v.collection); visit(v.body);
        },
        [&](const AST::Using& v) { visit(v.context); visit(v.body); },
        [&](const AST::Mount& v) { visit(v.res_decl); visit(v.body); visit(v.else_body); },
        [&](const AST::ResourceDecl& v) { visit(v.path); },
        [&](const AST::Return& v) { visit(v.expr); },
        [&](const AST::Catch& v) { visit(v.expr); },
        [&](const AST::Destruct& v) { visit(v.target); },
        [&](const AST::ArrayLiteral& v) { for (const auto& elt : v.elts) reject_nested_switch_labels(elt); },
        [&](const AST::ArrayComprehension& v) {
            if (v.clause) { visit(v.clause->value); visit(v.clause->collection); visit(v.clause->condition); }
        },
        [&](const AST::MappingLiteral& v) { for (const auto& elt : v.elts) reject_nested_switch_labels(elt); },
        [&](const AST::MappingComprehension& v) {
            if (v.clause) { visit(v.clause->key); visit(v.clause->value); visit(v.clause->collection); visit(v.clause->condition); }
        },
        [&](const AST::Index& v) { visit(v.container); visit(v.index); },
        [&](const AST::Environment& v) { visit(v.object); },
        [&](const AST::Contains& v) { visit(v.object); visit(v.environment); },
        [&](const AST::Assign& v) { visit(v.lhs); visit(v.rhs); },
        [&](const AST::UnaryOp& v) { visit(v.operand); },
        [&](const AST::BinaryOp& v) { visit(v.lhs); visit(v.rhs); },
        [&](const AST::TernaryOp& v) { visit(v.condition); visit(v.true_expr); visit(v.false_expr); },
        [&](const AST::FunctionCall& v) { visit(v.arguments); },
        [&](const AST::ResourceCall& v) { visit(v.acquisition); visit(v.arguments); },
        [&](const AST::CallOther& v) { visit(v.object); visit(v.arguments); },
        [&](const AST::StatusQuery& v) { visit(v.target); },
        [&](const AST::KeywordArgument& v) { visit(v.value); },
        [&](const AST::New& v) { visit(v.blueprint); visit(v.arg_list); },
        [](const auto&) {}
    }, node.node);
}

void Bytecode::grow_bytecode(std::size_t length) {
    constexpr std::size_t allocation_granularity = 64;
    const auto max_capacity = bytecode_.max_size();
    if (length > max_capacity - bytecode_.size())
        throw std::length_error("Bytecode exceeds maximum size");
    const auto capacity = bytecode_.capacity();
    const auto growth = std::min(max_capacity - capacity,
        std::max(capacity, allocation_granularity));
    auto new_capacity = std::max(bytecode_.size() + length, capacity + growth);
    const auto padding = (allocation_granularity -
        new_capacity % allocation_granularity) % allocation_granularity;
    if (padding <= max_capacity - new_capacity)
        new_capacity += padding;
    bytecode_.reserve(new_capacity);
}

void Bytecode::emit_string_terms(const std::vector<const ASTNode*>& terms, const ASTNode& expr) {
    emit_expression(*terms.front());
    set_source_location(expr);
    emit(F_STR_BEGIN);
    for (std::size_t term = 1; term < terms.size(); ++term) {
        emit_expression(*terms[term]);
        set_source_location(expr);
        emit(F_STR_APPEND);
    }
}

void Bytecode::enter_locals(const AST::Block& block, uint32_t parameters) {
    if (block.num_locals > UINT32_MAX - stack_depth_)
        throw std::length_error("Stack frame too large");
    if (block.num_locals)
        local_scopes_.push_back({block.local_base, stack_depth_});
    if (block.num_locals > parameters)
        emit(F_PUSH_N, block.num_locals - parameters);
    stack_depth_ += block.num_locals;
}

void Bytecode::leave_locals(const AST::Block& block, uint32_t parameters) {
    if (block.num_locals > parameters)
        emit(F_POP_N, block.num_locals - parameters);
    if (block.num_locals)
        local_scopes_.pop_back();
    stack_depth_ -= block.num_locals;
}

uint32_t Bytecode::local_slot(uint32_t index) const {
    // A nested scope can reuse indices of declarations later in its parent.
    for (auto scope = local_scopes_.rbegin(); scope != local_scopes_.rend(); ++scope) {
        if (index >= scope->local_base)
            return scope->stack_base + (index - scope->local_base);
    }
    return index;
}

// Earlier operands remain live while this operand runs, including inside catch blocks.
void Bytecode::emit_operand(const ASTNode& expr, std::size_t pending) {
    if (pending > UINT32_MAX - stack_depth_)
        throw std::length_error("Stack frame too large");
    stack_depth_ += pending;
    emit_expression(expr);
    stack_depth_ -= pending;
}

std::size_t Bytecode::emit_control_jump(const ControlContext& target) {
    for (auto depth = catch_depth_; depth > target.catch_depth; --depth)
        emit(F_CATCH_END);
    if (stack_depth_ > target.stack_depth)
        emit(F_POP_N, stack_depth_ - target.stack_depth);
    for (auto depth = using_depth_; depth > target.using_depth; --depth)
        emit(F_EXIT_USING);
    return emit_jump(F_JUMP);
}

void Bytecode::emit_variable_load(const AST::Variable& var) {
    if (!var.entry || !var.entry->value || !std::holds_alternative<uint32_t>(*var.entry->value))
        throw std::runtime_error("Variable has no storage index");
    const auto index = std::get<uint32_t>(*var.entry->value);
    const bool local = var.entry->signature.b.is_local;
    emit(var.entry->signature.b.data_type == T_STATUS ? F_LOAD_STATUS :
         local ? F_LOAD_LOCAL : F_LOAD_GLOBAL, local ? local_slot(index) : index);
}

void Bytecode::emit_variable_store(const AST::Variable& var) {
    if (!var.entry || !var.entry->value || !std::holds_alternative<uint32_t>(*var.entry->value))
        throw std::runtime_error("Variable has no storage index");
    const bool local = var.entry->signature.b.is_local;
    const auto op = var.entry->signature.b.data_type == T_STATUS ? F_STORE_STATUS :
        !local ? F_STORE_GLOBAL :
        options_.use_local_string_buffer && is_scalar_string(var) ? F_STORE_LOCAL_BUFFER : F_STORE_LOCAL;
    const auto index = std::get<uint32_t>(*var.entry->value);
    emit(op, local ? local_slot(index) : index);
}

void Bytecode::emit_comprehension(const AST::Comprehension& clause, const ASTNode& expr, bool mapping) {
    if (!clause.targets.value || !clause.value || !clause.collection || !clause.condition ||
        mapping != static_cast<bool>(clause.key))
        throw std::runtime_error("Invalid comprehension AST");
    if (stack_depth_ > UINT32_MAX - 7)
        throw std::length_error("Stack frame too large");
    const auto result_slot = stack_depth_;
    const auto state_slot = result_slot + 1;
    emit(mapping ? F_AGGREGATE_MAPPING : F_AGGREGATE_ARRAY, 0);
    emit(F_PUSH_N, 6);
    stack_depth_ += 7;
    emit_expression(*clause.collection);
    emit(F_STORE_LOCAL, state_slot);
    emit(F_POP_N, 1);
    set_source_location(expr);
    emit(clause.targets.key ? F_ITER_INIT : F_ITER_INIT_SINGLE, state_slot);
    const auto top = position();
    emit(F_ITER_NEXT, state_slot);
    const auto done = emit_jump(F_JUMP_IF_FALSE);
    if (clause.targets.key) {
        emit(F_LOAD_LOCAL, state_slot + 4);
        emit_variable_store(AST::Variable{clause.targets.key});
        emit(F_POP_N, 1);
    }
    emit(F_LOAD_LOCAL, state_slot + 5);
    emit_variable_store(AST::Variable{clause.targets.value});
    emit(F_POP_N, 1);
    std::optional<std::size_t> skip;
    if (!std::holds_alternative<std::monostate>(clause.condition->node)) {
        emit_expression(*clause.condition);
        skip = emit_jump(F_JUMP_IF_FALSE);
    }
    emit(F_LOAD_LOCAL, result_slot);
    if (mapping)
        emit_operand(*clause.key, 1);
    emit_operand(*clause.value, mapping ? 2 : 1);
    set_source_location(expr);
    if (mapping) {
        emit(F_STORE_INDEX);
        emit(F_POP_N, 1);
    } else {
        emit(F_ARRAY_APPEND);
    }
    if (skip)
        patch_jump(*skip);
    emit_jump_to(F_JUMP, top);
    patch_jump(done);
    emit(F_POP_N, 6);
    stack_depth_ -= 7;
}

void Bytecode::emit_switch(const AST::Switch& switch_stmt) {
    if (!switch_stmt.condition || !switch_stmt.body)
        throw std::runtime_error("Invalid switch AST");

    using NumericKey = std::variant<int64_t, uint64_t, float, double>;
    std::set<NumericKey> numeric_cases;
    std::set<ConstPool::IndexType> string_cases;
    std::vector<const ASTNode*> cases;
    const ASTNode* default_label = nullptr;
    const auto collect_labels = [&](const ASTNode& statement) {
        const ASTNode* node = &statement;
        while (const auto* label = std::get_if<AST::SwitchLabel>(&node->node)) {
            if (!label->statement)
                throw std::runtime_error("Switch label has no statement");
            if (!label->value) {
                if (default_label)
                    throw std::runtime_error("Duplicate default label");
                default_label = node;
            } else if (const auto* number = std::get_if<AST::NumericConst>(&label->value->node)) {
                const auto key = std::visit([](auto value) -> NumericKey {
                    using T = decltype(value);
                    if (value == 0)
                        return uint64_t{0};
                    if constexpr (std::is_integral_v<T>) {
                        if constexpr (std::is_signed_v<T>) {
                            if (value < 0)
                                return static_cast<int64_t>(value);
                        }
                        return static_cast<uint64_t>(value);
                    } else {
                        return value;
                    }
                }, number->value);
                if (!numeric_cases.insert(key).second)
                    throw std::runtime_error("Duplicate case value");
                cases.push_back(node);
            } else if (const auto* string = std::get_if<AST::StringLiteral>(&label->value->node)) {
                if (!string_cases.insert(string->idx).second)
                    throw std::runtime_error("Duplicate case value");
                cases.push_back(node);
            } else {
                throw std::runtime_error("Switch case requires a literal value");
            }
            node = label->statement.get();
        }
        reject_nested_switch_labels(*node);
    };

    const auto* block = std::get_if<AST::Block>(&switch_stmt.body->node);
    const AST::List* statements = nullptr;
    if (block) {
        if (!block->stmts || !(statements = std::get_if<AST::List>(&block->stmts->node)))
            throw std::runtime_error("Invalid switch body");
        for (const auto& stmt : statements->elts)
            collect_labels(stmt);
    } else {
        collect_labels(*switch_stmt.body);
    }

    emit_expression(*switch_stmt.condition);
    set_source_location(*switch_stmt.condition);
    emit(F_MATCH_SCALAR, 1);
    controls_.push_back({false, stack_depth_, using_depth_, catch_depth_, {}, {}});
    switches_.push_back({});

    const auto num_locals = block ? block->num_locals : 0;
    if (num_locals) {
        if (num_locals == UINT32_MAX)
            throw std::length_error("Too many switch locals");
        enter_locals(*block);
        emit(F_ROTATE, num_locals + 1);
    }

    for (const auto* node : cases) {
        const auto& label = std::get<AST::SwitchLabel>(node->node);
        emit(F_COPY, 0);
        emit_expression(*label.value);
        set_source_location(*node);
        emit(F_MATCH_SCALAR, 0);
        const auto next = emit_jump(F_JUMP_IF_FALSE);
        emit(F_POP_N, 1);
        const auto target = emit_jump(F_JUMP);
        switches_.back().labels.emplace(node, target);
        patch_jump(next);
    }
    emit(F_POP_N, 1);
    const auto no_match = emit_jump(F_JUMP);
    if (default_label)
        switches_.back().labels.emplace(default_label, no_match);

    if (statements) {
        for (const auto& stmt : statements->elts)
            emit_statement(stmt);
    } else {
        emit_statement(*switch_stmt.body);
    }
    if (!default_label)
        patch_jump(no_match);
    if (num_locals)
        leave_locals(*block);
    auto ctx = std::move(controls_.back());
    controls_.pop_back();
    switches_.pop_back();
    for (auto pos : ctx.breaks)
        patch_jump(pos);
}

Bytecode& Bytecode::emit_statement(const ASTNode& stmt) {
    std::visit(overloaded {
        [&](const AST::Block& block) {
            emit_block(block);
        },
        [&](const AST::Cond& cond) {
            emit_expression(*cond.condition);
            const auto to_else = emit_jump(F_JUMP_IF_FALSE);
            emit_statement(*cond.body);
            if (cond.else_body && cond.else_body->node.index() != 0) {
                const auto to_end = emit_jump(F_JUMP);
                patch_jump(to_else);
                emit_statement(*cond.else_body);
                patch_jump(to_end);
            }
            else {
                patch_jump(to_else);
            }
        },
        [&](const AST::PreTestedLoop& loop) {
            const auto top = position();
            std::size_t exit_jump = 0;
            const bool has_cond = loop.condition && loop.condition->node.index() != 0;
            if (has_cond) {
                emit_expression(*loop.condition);
                exit_jump = emit_jump(F_JUMP_IF_FALSE);
            }
            controls_.push_back({true, stack_depth_, using_depth_, catch_depth_, {}, {}});
            emit_statement(*loop.body);
            auto ctx = std::move(controls_.back());
            controls_.pop_back();
            for (auto pos: ctx.continues)
                patch_jump(pos);
            if (loop.step && loop.step->node.index() != 0)
                emit_statement(*loop.step);
            emit_jump_to(F_JUMP, top);
            if (has_cond)
                patch_jump(exit_jump);
            for (auto pos: ctx.breaks)
                patch_jump(pos);
        },
        [&](const AST::PostTestedLoop& loop) {
            const auto top = position();
            controls_.push_back({true, stack_depth_, using_depth_, catch_depth_, {}, {}});
            emit_statement(*loop.body);
            auto ctx = std::move(controls_.back());
            controls_.pop_back();
            for (auto pos: ctx.continues)
                patch_jump(pos);
            emit_expression(*loop.condition);
            const auto exit_jump = emit_jump(F_JUMP_IF_FALSE);
            emit_jump_to(F_JUMP, top);
            patch_jump(exit_jump);
            for (auto pos: ctx.breaks)
                patch_jump(pos);
        },
        [&](const AST::IterativeLoop& loop) {
            if (!loop.bindings || !loop.bindings->value || !loop.collection || !loop.body)
                throw std::runtime_error("Invalid foreach AST");
            const auto& bindings = *loop.bindings;
            emit_expression(*loop.collection);
            const auto state_slot = local_slot(bindings.state_slot);
            emit(F_STORE_LOCAL, state_slot);
            emit(F_POP_N, 1);
            set_source_location(stmt);
            emit(bindings.key ? F_ITER_INIT : F_ITER_INIT_SINGLE, state_slot);
            const auto top = position();
            emit(F_ITER_NEXT, state_slot);
            const auto exit_jump = emit_jump(F_JUMP_IF_FALSE);
            const auto store_target = [&](const ASTNode& target, uint32_t slot) {
                emit(F_LOAD_LOCAL, slot);
                if (const auto* var = std::get_if<AST::Variable>(&target.node)) {
                    emit_variable_store(*var);
                } else if (const auto* index = std::get_if<AST::Index>(&target.node)) {
                    emit_operand(*index->container, 1);
                    emit_operand(*index->index, 2);
                    emit(F_ROTATE, 3);
                    emit(F_STORE_INDEX);
                } else {
                    throw std::runtime_error("Unsupported foreach assignment target");
                }
                emit(F_POP_N, 1);
            };
            if (bindings.key)
                store_target(*bindings.key, state_slot + 4);
            store_target(*bindings.value, state_slot + 5);
            controls_.push_back({true, stack_depth_, using_depth_, catch_depth_, {}, {}});
            emit_statement(*loop.body);
            auto ctx = std::move(controls_.back());
            controls_.pop_back();
            for (auto pos : ctx.continues)
                patch_jump(pos);
            emit_jump_to(F_JUMP, top);
            patch_jump(exit_jump);
            for (auto pos : ctx.breaks)
                patch_jump(pos);
        },
        [&](const AST::Switch& switch_stmt) {
            emit_switch(switch_stmt);
        },
        [&](const AST::SwitchLabel& label) {
            if (switches_.empty())
                throw std::runtime_error("Switch label outside switch");
            auto it = switches_.back().labels.find(&stmt);
            if (it == switches_.back().labels.end())
                throw std::runtime_error("Switch labels must be directly in the switch body");
            patch_jump(it->second);
            emit_statement(*label.statement);
        },
        [&](const AST::Break&) {
            if (controls_.empty())
                throw std::runtime_error("break statement outside of loop or switch");
            auto& target = controls_.back();
            target.breaks.push_back(emit_control_jump(target));
        },
        [&](const AST::Continue&) {
            auto loop = std::find_if(controls_.rbegin(), controls_.rend(),
                [](const auto& context) { return context.is_loop; });
            if (loop == controls_.rend())
                throw std::runtime_error("continue statement outside of loop");
            loop->continues.push_back(emit_control_jump(*loop));
        },
        [&](const AST::Mount& mount) {
            for (const auto& declaration : std::get<AST::List>(mount.res_decl->node).elts) {
                const auto* resource = std::get_if<AST::ResourceDecl>(&declaration.node);
                if (!resource || !resource->entry->signature.b.is_local)
                    throw std::runtime_error("Native mounts require an explicit function-local alias");
                emit_expression(*resource->path);
                set_source_location(declaration);
                emit(F_BIND_MOUNT, std::get<uint32_t>(*resource->entry->value));
            }
            // Binding captures names, not resource availability. Acquisition occurs at :: calls.
            if (mount.body)
                emit_statement(*mount.body);
        },
        [&](const AST::Using& using_stmt) {
            const auto* variable = std::get_if<AST::Variable>(&using_stmt.context->node);
            auto mount = variable ? variable->entry : nullptr;
            if (mount && mount->resource_kind != SymbolTable::Entry::ResourceKind::MOUNT &&
                mount->resource_kind != SymbolTable::Entry::ResourceKind::INHERITANCE)
                mount = nullptr;
            if (mount && (!mount->value || !std::holds_alternative<uint32_t>(*mount->value) ||
                (mount->resource_kind != SymbolTable::Entry::ResourceKind::MOUNT &&
                 mount->resource_kind != SymbolTable::Entry::ResourceKind::INHERITANCE)))
                throw std::runtime_error("Using requires a mount or inheritance alias");
            const bool retained = !mount || mount->resource_kind == SymbolTable::Entry::ResourceKind::MOUNT;
            if (retained) {
                if (mount) {
                    const auto slot = std::get<uint32_t>(*mount->value);
                    emit(mount->signature.b.is_local ? F_LOAD_MOUNT : F_LOAD_GLOBAL_MOUNT, slot);
                } else {
                    emit_expression(*using_stmt.context);
                }
                set_source_location(stmt);
                emit(F_ENTER_USING, mount ? 0 : 1);
                ++using_depth_;
            }
            using_contexts_.push_back(mount);
            emit_statement(*using_stmt.body);
            using_contexts_.pop_back();
            if (retained) {
                --using_depth_;
                emit(F_EXIT_USING);
            }
        },
        [&](const std::monostate&) {
            // empty statement
        },
        [&](const AST::Destruct& destruct) {
            if (!destruct.target)
                throw std::runtime_error("Invalid destruct AST");
            if (const auto* var = std::get_if<AST::Variable>(&destruct.target->node)) {
                emit_variable_load(*var);
                set_source_location(stmt);
                emit(F_DESTRUCT);
                emit_variable_store(*var);
            } else if (const auto* index = std::get_if<AST::Index>(&destruct.target->node)) {
                emit_expression(*index->container);
                emit_operand(*index->index, 1);
                set_source_location(stmt);
                emit(F_LOAD_INDEX, 1);
                emit(F_DESTRUCT);
                emit(F_STORE_INDEX);
            } else {
                throw std::runtime_error("Unsupported destruct target");
            }
            emit(F_POP_N, 1);
        },
        [&](const AST::Return& ret_stmt) {
            if (ret_stmt.expr) {
                emit_expression(*ret_stmt.expr);
                emit(F_RETURN, 1);
            }
            else {
                emit(F_RETURN, 0);
            }
        },
        [&](auto& expr) {
            emit_expression(stmt);
            emit(F_POP_N, 1); // Pop the result of the expression if it's a statement
        }
    }, stmt.node);
    return *this;
}

Bytecode& Bytecode::emit_expression(const ASTNode& expr) {
    set_source_location(expr);
    std::visit(overloaded {
        [&](const AST::Catch& clause) {
            if (!clause.expr)
                throw std::runtime_error("Invalid catch AST");
            const auto handler = emit_jump(F_CATCH_BEGIN);
            ++catch_depth_;
            if (std::holds_alternative<AST::Block>(clause.expr->node))
                emit_statement(*clause.expr);
            else {
                emit_expression(*clause.expr);
                emit(F_POP_N, 1);
            }
            --catch_depth_;
            emit(F_CATCH_END);
            set_source_location(expr);
            emit(F_CONST_I4, clause.zero_index);
            patch_jump(handler);
        },
        [&](const AST::NumericConst& constant) {
            std::visit(overloaded {
                [&](const int32_t& int_const)       { emit(F_CONST_I4, constant.index); },
                [&](const uint32_t& uint_const)     { emit(F_CONST_U4, constant.index); },
                [&](const int64_t& int64_const)     { emit(F_CONST_I8, constant.index); },
                [&](const uint64_t& uint64_const)   { emit(F_CONST_U8, constant.index); },
                [&](const float& float_const)       { emit(F_CONST_F4, constant.index); },
                [&](const double& double_const)     { emit(F_CONST_F8, constant.index); },
            }, constant.value);
        },
        [&](const AST::StringLiteral& literal) {
            emit(F_CONST_STR, literal.idx);
        },
        [&](const AST::Variable& var) {
            emit_variable_load(var);
        },
        [&](const AST::Self& self_node) {
            emit(F_PUSH_SELF);
        },
        [&](const AST::MappingLiteral& mapping) {
            for (std::size_t i = 0; i < mapping.elts.size(); ++i)
                emit_operand(mapping.elts[i], i);
            set_source_location(expr);
            emit(F_AGGREGATE_MAPPING, mapping.elts.size() / 2);
        },
        [&](const AST::ArrayLiteral& array) {
            for (std::size_t i = 0; i < array.elts.size(); ++i)
                emit_operand(array.elts[i], i);
            set_source_location(expr);
            emit(F_AGGREGATE_ARRAY, array.elts.size());
        },
        [&](const AST::ArrayComprehension& array) {
            if (!array.clause)
                throw std::runtime_error("Invalid array comprehension AST");
            emit_comprehension(*array.clause, expr, false);
        },
        [&](const AST::MappingComprehension& mapping) {
            if (!mapping.clause)
                throw std::runtime_error("Invalid mapping comprehension AST");
            emit_comprehension(*mapping.clause, expr, true);
        },
        [&](const AST::Index& index) {
            emit_expression(*index.container);
            emit_operand(*index.index, 1);
            set_source_location(expr);
            emit(F_LOAD_INDEX);
        },
        [&](const AST::Environment& environment) {
            emit_expression(*environment.object);
            set_source_location(expr);
            emit(F_ENVIRONMENT);
        },
        [&](const AST::Contains& contains) {
            emit_expression(*contains.object);
            emit_operand(*contains.environment, 1);
            set_source_location(expr);
            emit(F_CONTAINS);
        },
        [&](const AST::Assign& assign) {
            if (!assign.lhs != !assign.rhs) { // ++/-- forms have exactly one operand
                const bool prefix = (assign.arg == oparg::ASSIGN_PREFIX_INC || assign.arg == oparg::ASSIGN_PREFIX_DEC);
                const bool increment = (assign.arg == oparg::ASSIGN_PREFIX_INC || assign.arg == oparg::ASSIGN_SUFFIX_INC);
                const auto& operand = prefix ? *assign.rhs : *assign.lhs;
                const auto* var = std::get_if<AST::Variable>(&operand.node);
                if (const auto* index = std::get_if<AST::Index>(&operand.node)) {
                    emit_expression(*index->container);
                    emit_operand(*index->index, 1);
                    set_source_location(expr);
                    emit(F_LOAD_INDEX, 1);
                    if (!prefix) {
                        emit(F_COPY, 0);
                        // [array, index, old, old] -> [old, array, index, old]
                        emit(F_ROTATE, 4);
                        emit(F_ROTATE, 4);
                        emit(F_ROTATE, 4);
                    }
                    emit(F_UNARY_OP, increment ? oparg::INC : oparg::DEC);
                    emit(F_STORE_INDEX);
                    if (!prefix)
                        emit(F_POP_N, 1);
                    return;
                }
                if (!var)
                    throw std::runtime_error("Unsupported assignment target");
                if (!prefix)
                    emit_variable_load(*var); // the original value is the expression result
                emit_variable_load(*var);
                set_source_location(expr);
                emit(F_UNARY_OP, increment ? oparg::INC : oparg::DEC);
                emit_variable_store(*var);
                if (!prefix)
                    emit(F_POP_N, 1); // discard the updated value, keeping the original
                return;
            }
            if (!assign.lhs)
                return;
            if (const auto* environment = std::get_if<AST::Environment>(&assign.lhs->node)) {
                if (assign.arg != oparg::ASSIGN)
                    throw std::runtime_error("Unsupported environment assignment operator");
                emit_expression(*assign.rhs);
                emit_operand(*environment->object, 1);
                set_source_location(expr);
                emit(F_MOVE_OBJECT);
                return;
            }
            const auto* var = std::get_if<AST::Variable>(&assign.lhs->node);
            const auto* index = std::get_if<AST::Index>(&assign.lhs->node);
            if (!var && !index)
                throw std::runtime_error("Unsupported assignment target");
            if (var && options_.use_string_accumulator && options_.use_local_string_buffer && assign.rhs &&
                var->entry && var->entry->value && std::holds_alternative<uint32_t>(*var->entry->value) &&
                var->entry->signature.b.is_local && is_scalar_string(*var) &&
                (assign.arg == oparg::ASSIGN_ADD || (assign.arg == oparg::ASSIGN &&
                    std::holds_alternative<AST::BinaryOp>(assign.rhs->node)))) {
                std::vector<const ASTNode*> terms;
                if (collect_string_terms(*assign.rhs, terms)) {
                    if (assign.arg == oparg::ASSIGN_ADD) {
                        emit_expression(*assign.rhs);
                        emit_variable_load(*var);
                        set_source_location(expr);
                        emit(F_STR_BEGIN);
                        emit(F_STR_APPEND);
                    } else {
                        emit_string_terms(terms, expr);
                    }
                    emit(F_STR_FINISH_LOCAL, local_slot(std::get<uint32_t>(*var->entry->value)));
                    return;
                }
            }
            int binary_arg;
            switch (assign.arg) {
                case oparg::ASSIGN:     binary_arg = -1; break;
                case oparg::ASSIGN_ADD: binary_arg = oparg::ADD; break;
                case oparg::ASSIGN_SUB: binary_arg = oparg::SUB; break;
                case oparg::ASSIGN_MUL: binary_arg = oparg::MUL; break;
                case oparg::ASSIGN_DIV: binary_arg = oparg::DIV; break;
                case oparg::ASSIGN_MOD: binary_arg = oparg::MOD; break;
                case oparg::ASSIGN_AND: binary_arg = oparg::BITWISE_AND; break;
                case oparg::ASSIGN_OR:  binary_arg = oparg::BITWISE_OR; break;
                case oparg::ASSIGN_XOR: binary_arg = oparg::BITWISE_XOR; break;
                case oparg::ASSIGN_LSH: binary_arg = oparg::LSH; break;
                case oparg::ASSIGN_RSH: binary_arg = oparg::RSH; break;
                default: throw std::runtime_error("Unsupported assignment operator");
            }
            emit_expression(*assign.rhs);
            if (index) {
                emit_operand(*index->container, 1);
                emit_operand(*index->index, 2);
                set_source_location(expr);
                if (binary_arg >= 0) {
                    emit(F_LOAD_INDEX, 1);
                    // [rhs, array, index, lhs] -> [array, index, lhs, rhs]
                    emit(F_ROTATE, 4);
                    emit(F_BINARY_OP, binary_arg);
                } else {
                    emit(F_ROTATE, 3);
                }
                emit(F_STORE_INDEX);
                return;
            }
            if (binary_arg >= 0)
                emit_variable_load(*var);
            set_source_location(expr);
            if (binary_arg >= 0) {
                // Evaluate RHS first, then restore the binary opcode's [lhs, rhs] order.
                emit(F_SWAP);
                emit(F_BINARY_OP, binary_arg);
            }
            emit_variable_store(*var); // the assigned value remains on the stack as the expression result
        },
        [&](const AST::TernaryOp& ternary) {
            emit_expression(*ternary.condition);
            set_source_location(expr);
            const auto to_false = emit_jump(F_JUMP_IF_FALSE);
            emit_expression(*ternary.true_expr);
            const auto to_end = emit_jump(F_JUMP);
            patch_jump(to_false);
            emit_expression(*ternary.false_expr);
            patch_jump(to_end);
        },
        [&](const AST::UnaryOp& unary_op) {
            emit_expression(*unary_op.operand);
            set_source_location(expr);
            emit(F_UNARY_OP, unary_op.arg);
        },
        [&](const AST::BinaryOp& bin_op) {
            if (bin_op.arg == oparg::COMMA) {
                emit_expression(*bin_op.lhs);
                emit(F_POP_N, 1);
                emit_expression(*bin_op.rhs);
                return;
            }
            if (options_.use_string_accumulator && bin_op.arg == oparg::ADD) {
                std::vector<const ASTNode*> terms;
                if (collect_string_terms(expr, terms)) {
                    emit_string_terms(terms, expr);
                    emit(F_STR_FINISH);
                    return;
                }
            }
            if (bin_op.arg == oparg::LOGICAL_AND || bin_op.arg == oparg::LOGICAL_OR) {
                // short-circuit: the lhs value is the result unless it must be replaced by the rhs
                emit_expression(*bin_op.lhs);
                set_source_location(expr);
                const auto to_end = emit_jump(bin_op.arg == oparg::LOGICAL_AND ? F_JUMP_IF_FALSE_OR_POP : F_JUMP_IF_TRUE_OR_POP);
                emit_expression(*bin_op.rhs);
                patch_jump(to_end);
                return;
            }
            emit_expression(*bin_op.lhs);
            emit_operand(*bin_op.rhs, 1);
            set_source_location(expr);
            emit(F_BINARY_OP, bin_op.arg);
        },
        [&](const AST::New& creation) {
            if (!creation.blueprint || !creation.arg_list)
                throw std::runtime_error("New requires a package member and initializer list");
            const auto* acquisition = std::get_if<AST::ResourceAcquire>(&creation.blueprint->node);
            const auto* args = std::get_if<AST::List>(&creation.arg_list->node);
            if (!acquisition || !args || acquisition->context != AST::ResourceAcquire::Context::MODULE)
                throw std::runtime_error("New requires a package resource");
            const auto& entry = acquisition->res_entry;
            if (entry) {
                if (entry->resource_kind != SymbolTable::Entry::ResourceKind::MOUNT ||
                    !entry->value || !std::holds_alternative<uint32_t>(*entry->value))
                    throw std::runtime_error("New requires a mounted package alias");
                emit(entry->signature.b.is_local ? F_LOAD_MOUNT : F_LOAD_GLOBAL_MOUNT,
                     std::get<uint32_t>(*entry->value));
            } else {
                if (using_contexts_.empty() || !using_contexts_.back() ||
                    using_contexts_.back()->resource_kind != SymbolTable::Entry::ResourceKind::MOUNT)
                    throw std::runtime_error("New requires a package using context");
                emit(F_LOAD_USING);
            }
            emit(F_CONST_STR, acquisition->res_name_idx);
            if (args->elts.size() > UINT32_MAX)
                throw std::length_error("Too many object initializers");
            std::size_t pending = 2; // package and member
            for (const auto& arg : args->elts) {
                const auto* keyword = std::get_if<AST::KeywordArgument>(&arg.node);
                if (keyword)
                    emit(F_CONST_STR, keyword->idx);
                else
                    emit(F_PUSH_N, 1);
                emit_operand(keyword ? *keyword->value : arg, pending + 1);
                pending += 2;
            }
            set_source_location(expr);
            emit(F_CLONE_PACKAGE, static_cast<uint32_t>(args->elts.size()));
        },
        [&](const AST::ResourceCall& call) {
            const auto& acquisition = std::get<AST::ResourceAcquire>(call.acquisition->node);
            const auto& entry = acquisition.res_entry;
            if (!entry) {
                if (acquisition.context == AST::ResourceAcquire::Context::INHERITANCE) {
                    if (using_contexts_.empty() || !using_contexts_.back() || using_contexts_.back()->resource_kind !=
                            SymbolTable::Entry::ResourceKind::INHERITANCE)
                        throw std::runtime_error("Dot calls require an inheritance using context");
                    if (!bind_method_ || !prog_ || !prog_->const_pool())
                        throw std::runtime_error("Inherited using calls require a method binding context");
                    const auto name = prog_->const_pool()->fetch_string(acquisition.res_name_idx);
                    const auto index = bind_method_(name->view(), using_contexts_.back()->name);
                    set_source_location(expr);
                    emit(F_PUSH_FUNC, index);
                    emit_call(F_CALL, std::get<AST::List>(call.arguments->node), expr);
                    return;
                }
                if (acquisition.context == AST::ResourceAcquire::Context::MODULE && !using_contexts_.empty()) {
                    if (!using_contexts_.back() || using_contexts_.back()->resource_kind != SymbolTable::Entry::ResourceKind::MOUNT)
                        throw std::runtime_error("Module calls require a mount using context; use .method() for inheritance");
                    emit(F_LOAD_USING);
                } else if (acquisition.context == AST::ResourceAcquire::Context::MODULE) {
                    if (!import_native_method_)
                        throw std::runtime_error("Native call requires an unaliased global mount");
                    import_native_method_(acquisition.res_name_idx);
                    emit(F_LOAD_GLOBAL_MOUNT, 0);
                } else {
                    if (using_contexts_.empty() || using_contexts_.back())
                        throw std::runtime_error("Arrow calls require an object using context");
                    emit(F_LOAD_USING);
                }
            } else {
                if (entry->signature.b.data_type != T_RESOURCE ||
                    entry->resource_kind != SymbolTable::Entry::ResourceKind::MOUNT)
                    throw std::runtime_error("Native calls require a resource alias");
                emit(entry->signature.b.is_local ? F_LOAD_MOUNT : F_LOAD_GLOBAL_MOUNT,
                     std::get<uint32_t>(*entry->value));
            }
            emit(F_CONST_STR, acquisition.res_name_idx);
            emit_call(acquisition.context == AST::ResourceAcquire::Context::OBJECT ? F_CALL_OTHER : F_CALL_MODULE,
                      std::get<AST::List>(call.arguments->node), expr);
        },
        [&](const AST::CallOther& call) {
            emit_expression(*call.object);
            emit(F_CONST_STR, call.method_name_idx);
            emit_call(F_CALL_OTHER, std::get<AST::List>(call.arguments->node), expr);
        },
        [&](const AST::StatusQuery& query) {
            if (query.module) {
                const auto* acquisition = std::get_if<AST::ResourceAcquire>(&query.target->node);
                const auto entry = acquisition ? acquisition->res_entry : nullptr;
                if (!entry || entry->resource_kind != SymbolTable::Entry::ResourceKind::MOUNT ||
                    !entry->value || !std::holds_alternative<uint32_t>(*entry->value))
                    throw std::runtime_error("Status query requires a mounted alias");
                emit(entry->signature.b.is_local ? F_LOAD_MOUNT : F_LOAD_GLOBAL_MOUNT,
                     std::get<uint32_t>(*entry->value));
            } else {
                emit_expression(*query.target);
            }
            if (!prog_)
                throw std::runtime_error("Status query requires a program");
            set_source_location(expr);
            if (!(query.name_idx & ConstPool::STRING_REF_MARKER) ||
                query.name_idx == ConstPool::INVALID_INDEX)
                throw std::runtime_error("Invalid status query name");
            emit(query.module ? F_QUERY_MODULE_STATUS : F_QUERY_STATUS,
                 query.name_idx & ConstPool::STRING_REF_INDEX_MASK);
        },
        [&](const AST::FunctionCall& func_call) {
            const auto& entry = func_call.entry;
            const auto alias = entry->inheritance_alias
                ? std::string_view(entry->inheritance_alias->name) : std::string_view{};
            auto func_idx = bind_method_ ? bind_method_(entry->name, alias)
                : std::get<uint32_t>(*entry->value);
            set_source_location(expr);
            emit(F_PUSH_FUNC, func_idx);
            emit_call(F_CALL, std::get<AST::List>(func_call.arguments->node), expr);
        },
        [&](auto&) {
            // Handle other expression types
        }
    }, expr.node);
    return *this;
}

void Bytecode::emit_call(Opcode op, const AST::List& args, const ASTNode& expr) {
    std::size_t pending = op == F_CALL ? 1 : 2; // function index or receiver and method
    std::size_t keywords = 0;
    for (const auto& arg : args.elts) {
        const auto* keyword = std::get_if<AST::KeywordArgument>(&arg.node);
        if (keyword) {
            emit(F_CONST_STR, keyword->idx);
            ++pending;
            ++keywords;
        }
        emit_operand(keyword ? *keyword->value : arg, pending);
        ++pending;
    }
    if (keywords) {
        emit(F_AGGREGATE_MAPPING, keywords);
        pending = pending - 2 * keywords + 1;
    }
    if (pending >= oparg::CALL_KEYWORDS)
        throw std::length_error("Too many call arguments");
    set_source_location(expr);
    emit(op, pending | (keywords ? oparg::CALL_KEYWORDS : 0));
}

Bytecode& Bytecode::emit_block(const AST::Block& block, std::optional<std::size_t> num_formal_params, bool vararg) {
    if (!block.stmts || !std::holds_alternative<AST::List>(block.stmts->node))
        return *this;

    const auto parameters = num_formal_params.value_or(0);
    if (parameters > block.num_locals)
        throw std::runtime_error("Number of formal parameters exceeds number of local variables");
    if (num_formal_params)
        emit(F_ADJUST_ARGS, static_cast<uint32_t>(parameters) | (vararg ? oparg::ARGS_VARARG : 0));

    enter_locals(block, parameters);
    for (const auto& stmt : std::get<AST::List>(block.stmts->node).elts)
        emit_statement(stmt);
    leave_locals(block, parameters);
    return *this;
}
