// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

#pragma once
#include <cstdint>
#include <memory>
#include <utility>
#include <variant>
#include <vector>
#include "const_pool.hpp"
#include "symbol_table.hpp"
#include "object_class.hpp"

/**
 * @brief Represents a 1-based source position (zero means unknown).
 */
struct ScannerLocation {
    ConstPool::IndexType current_file; // index of the current source filename in the constant pool
    ConstPool::IndexType current_func; // index of the current function name in the constant pool
    int32_t lineno;
    int32_t column;
};

struct ASTNode;

/**
 * Abstract Syntax Tree (AST) node definitions for the LPC virtual machine.
 * Each struct represents a different kind of AST node.
 *
 * The variant part of ASTNode stores the actual node data (with 8 bytes index)
 * and:
 * - three std::unique_ptr (8 bytes each)
 * - a std::shared_ptr (16 bytes) and a std::unique_ptr (8 bytes)
 * - a std::vector (24 bytes)
 *
 * The size of ASTNode is determined by the largest variant alternative.
 * In current implementation, we keep the variant part within 32 bytes so the
 * total size of ASTNode is 48 bytes (32 bytes variant data plus 16 bytes
 * lexial scanner location record).
 *
 * Use std::move when passing ASTNode. Assignment from a mutable ASTNode
 * also transfers ownership to support Bison's default action ($$ = $1).
 */
namespace AST {
    struct Program {
        std::vector<ASTNode> defs; // *(FunctionDecl | FunctionDef | Inheritance)
    };
    struct ResourceDecl {
        std::shared_ptr<SymbolTable::Entry> entry; // a descriptor for the mounted object
        std::unique_ptr<ASTNode> path; // StringLiteral representing the resource path
    };
    struct Mount {
        std::unique_ptr<ASTNode> res_decl; // list of ResourceDecl or StringLiteral
        std::unique_ptr<ASTNode> body; // do this when mounted successfully
        std::unique_ptr<ASTNode> else_body; // optional else body
    };
    struct Using {
        std::unique_ptr<ASTNode> context; // alias Variable or object expression evaluated once on entry
        std::unique_ptr<ASTNode> body;
    };
    struct Inheritance {
        std::unique_ptr<ASTNode> res_decl; // ResourceDecl or StringLiteral, as in Mount
        SymbolSignature signature{}; // inheritance modifiers, including unaliased clauses
        uint32_t inheriting_slot{0}; // zero-based direct inheritance index, independent of resources
    };
    struct FunctionDecl {
        std::shared_ptr<SymbolTable::Entry> entry;
        std::unique_ptr<ASTNode> param_list; // ParameterList
    };
    struct ParameterList {
        std::vector<std::shared_ptr<SymbolTable::Entry>> parameters;
    };
    struct FunctionDef {
        std::unique_ptr<ASTNode> decl; // FunctionDecl
        std::unique_ptr<ASTNode> body; // Block
        uint32_t num_mounts{0}; // peak lexical mount slots for this function
    };
    struct Block {
        uint32_t num_locals; // for block scope
        std::unique_ptr<ASTNode> stmts;
        uint32_t local_base = 0; // first lexical index assigned in this scope
    };
    struct Cond {
        std::unique_ptr<ASTNode> condition;
        std::unique_ptr<ASTNode> body;
        std::unique_ptr<ASTNode> else_body; // optional else body
    };
    struct PreTestedLoop {
        std::unique_ptr<ASTNode> condition;
        std::unique_ptr<ASTNode> step;
        std::unique_ptr<ASTNode> body;
    };
    struct PostTestedLoop {
        std::unique_ptr<ASTNode> body;
        std::unique_ptr<ASTNode> condition;
    };
    struct IterativeBindings {
        uint32_t state_slot;
        std::unique_ptr<ASTNode> key;
        std::unique_ptr<ASTNode> value;
    };
    struct IterativeLoop {
        std::unique_ptr<IterativeBindings> bindings;
        std::unique_ptr<ASTNode> collection;
        std::unique_ptr<ASTNode> body;
    };
    struct Return {
        std::unique_ptr<ASTNode> expr;
    };
    struct Break {
    };
    struct Continue {
    };
    struct Switch {
        std::unique_ptr<ASTNode> condition;
        std::unique_ptr<ASTNode> body;
    };
    struct SwitchLabel {
        std::unique_ptr<ASTNode> value; // null for default
        std::unique_ptr<ASTNode> statement;
    };
    struct Catch {
        std::unique_ptr<ASTNode> expr;
        ConstPool::IndexType zero_index;
    };
    struct Destruct {
        std::unique_ptr<ASTNode> target;
    };
    struct ArrayLiteral {
        std::vector<ASTNode> elts;
    };
    struct ComprehensionTargets {
        std::shared_ptr<SymbolTable::Entry> key;
        std::shared_ptr<SymbolTable::Entry> value;
    };
    struct Comprehension {
        ComprehensionTargets targets;
        std::unique_ptr<ASTNode> value;
        std::unique_ptr<ASTNode> collection;
        std::unique_ptr<ASTNode> condition;
        std::unique_ptr<ASTNode> key; // mapping result, absent for arrays
    };
    struct ArrayComprehension {
        std::unique_ptr<Comprehension> clause;
    };
    struct MappingLiteral {
        // Alternating key/value expressions in source order.
        std::vector<ASTNode> elts;
    };
    struct MappingComprehension {
        std::unique_ptr<Comprehension> clause;
    };
    struct Index {
        std::unique_ptr<ASTNode> container;
        std::unique_ptr<ASTNode> index;
    };
    struct Environment {
        std::unique_ptr<ASTNode> object;
    };
    struct Contains {
        std::unique_ptr<ASTNode> object;
        std::unique_ptr<ASTNode> environment;
    };
    struct Assign {
        int arg; // namespace oparg::AssignOpArg
        std::unique_ptr<ASTNode> lhs;
        std::unique_ptr<ASTNode> rhs;
    };
    struct UnaryOp {
        int arg; // namespace oparg::UnaryOpArg
        std::unique_ptr<ASTNode> operand;
    };
    struct BinaryOp {
        int arg; // namespace oparg::BinaryOpArg
        std::unique_ptr<ASTNode> lhs;
        std::unique_ptr<ASTNode> rhs;
    };
    struct TernaryOp {
        std::unique_ptr<ASTNode> condition;
        std::unique_ptr<ASTNode> true_expr;
        std::unique_ptr<ASTNode> false_expr;
    };
    struct List {
        std::vector<ASTNode> elts;
    };
    struct FunctionCall {
        std::shared_ptr<SymbolTable::Entry> entry; // compile-time method binding
        std::unique_ptr<ASTNode> arguments; // List
    };
    struct ResourceAcquire {
        std::shared_ptr<SymbolTable::Entry> res_entry; // Resource entry
        ConstPool::IndexType res_name_idx;
        enum class Context : uint8_t { INHERITANCE, OBJECT, MODULE } context{Context::MODULE};
    };
    struct ResourceCall {
        std::unique_ptr<ASTNode> acquisition; // Resource acquisition
        std::unique_ptr<ASTNode> arguments; // List
    };
    struct CallOther {
        std::unique_ptr<ASTNode> object; // Target object
        ConstPool::IndexType method_name_idx;
        std::unique_ptr<ASTNode> arguments; // List
    };
    struct StatusQuery {
        std::unique_ptr<ASTNode> target; // object expression or resource acquisition
        ConstPool::IndexType name_idx;
        bool module;
    };
    struct KeywordArgument {
        ConstPool::IndexType idx;
        std::unique_ptr<ASTNode> value; // expr0
        KeywordArgument(const std::string& name, ConstTable& const_table)
            : idx(const_table.find_or_add(name)) {}
    };
    struct NumericConst {
        ConstTable::NumericType value;
        ConstPool::IndexType index;
    };
    struct StringLiteral {
        ConstPool::IndexType idx;
        StringLiteral(const std::string& str, ConstTable& const_table)
            : idx(const_table.find_or_add(str)) {}
    };
    struct Variable {
        std::shared_ptr<SymbolTable::Entry> entry;
    };
    struct Self {
    };
    struct New {
        std::unique_ptr<ASTNode> blueprint;
        std::unique_ptr<ASTNode> arg_list; // globals initializer list
    };
}

struct ASTNode {
    using Storage = std::variant<
        std::monostate,
        AST::Program,
        AST::ResourceDecl,
        AST::Mount,
        AST::Using,
        AST::Inheritance,
        AST::FunctionDef,
        AST::FunctionDecl,
        AST::ParameterList,
        AST::Block,
        AST::Cond,
        AST::PreTestedLoop,
        AST::PostTestedLoop,
        AST::IterativeLoop,
        AST::Return,
        AST::Break,
        AST::Continue,
        AST::Switch,
        AST::SwitchLabel,
        AST::Catch,
        AST::Destruct,
        AST::ArrayLiteral,
        AST::ArrayComprehension,
        AST::MappingLiteral,
        AST::MappingComprehension,
        AST::Index,
        AST::Environment,
        AST::Contains,
        AST::Assign,
        AST::UnaryOp,
        AST::BinaryOp,
        AST::TernaryOp,
        AST::List,
        AST::FunctionCall,
        AST::ResourceAcquire,
        AST::ResourceCall,
        AST::CallOther,
        AST::StatusQuery,
        AST::KeywordArgument,
        AST::NumericConst,
        AST::StringLiteral,
        AST::Variable,
        AST::Self,
        AST::New
    >;

    ASTNode() = default;
    ASTNode(const ASTNode&) = delete;
    ASTNode& operator=(const ASTNode&) = delete;
    // Bison's default rule action assigns from a mutable semantic value.
    ASTNode& operator=(ASTNode& value) noexcept {
        return *this = std::move(value);
    }
    ASTNode(ASTNode&&) = default;
    ASTNode& operator=(ASTNode&&) = default;

    template<typename T>
    ASTNode(T&& value, ScannerLocation source = {}) : node(std::forward<T>(value)), src(source) {}

    Storage node;
    ScannerLocation src{};
};

#ifndef _MSC_VER
static_assert(sizeof(ASTNode::Storage) <= 32, "AST variant must fit within 32 bytes");
static_assert(sizeof(ASTNode) <= 48, "ASTNode must fit within 48 bytes");
#endif
