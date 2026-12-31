// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

#pragma once
#include <cstdint>

/// \brief The X-macro to list all opcodes for the definition of the enum Opcode and dispatch labels
/// Each opcode always consume the following uint8_t as argument.
/// The F_EXTENDED_ARG opcode is used to extend the argument for the next opcode (CPython style).
/// This allows for arguments larger than 8 bits by using one or more F_EXTENDED_ARG opcodes before
/// the actual opcode.
#define ALL_OPCODES(X) \
    X(F_EXTENDED_ARG) \
    X(F_PUSH_N) \
    X(F_POP_N) \
    X(F_CONST_I4) \
    X(F_CONST_I8) \
    X(F_CONST_U4) \
    X(F_CONST_U8) \
    X(F_CONST_F4) \
    X(F_CONST_F8) \
    X(F_CONST_STR) \
    X(F_LOAD_GLOBAL) \
    X(F_STORE_GLOBAL) \
    X(F_LOAD_LOCAL) \
    X(F_STORE_LOCAL) \
    X(F_UNARY_OP) \
    X(F_BINARY_OP) \
    X(F_PUSH_SELF) \
    X(F_PUSH_FUNC) \
    X(F_CALL) \
    X(F_JUMP) \
    X(F_JUMP_IF_FALSE) \
    X(F_JUMP_IF_FALSE_OR_POP) \
    X(F_JUMP_IF_TRUE_OR_POP) \
    X(F_RETURN) \
    X(F_STR_BEGIN) \
    X(F_STR_APPEND) \
    X(F_STR_FINISH) \
    X(F_STORE_LOCAL_BUFFER) \
    X(F_STR_FINISH_LOCAL) \
    X(F_ADJUST_ARGS) \
    X(F_AGGREGATE_ARRAY) \
    X(F_SWAP) \
    X(F_COPY) \
    X(F_ROTATE) \
    X(F_LOAD_INDEX) \
    X(F_STORE_INDEX) \
    X(F_AGGREGATE_MAPPING) \
    X(F_BIND_MOUNT) \
    X(F_LOAD_MOUNT) \
    X(F_CALL_MODULE) \
    X(F_LOAD_GLOBAL_MOUNT) \
    X(F_ENTER_USING) \
    X(F_EXIT_USING) \
    X(F_LOAD_USING) \
    X(F_CALL_OTHER) \
    X(F_CLONE_PACKAGE) \
    X(F_MATCH_SCALAR) \
    X(F_ITER_INIT) \
    X(F_ITER_NEXT) \
    X(F_CATCH_BEGIN) \
    X(F_CATCH_END) \
    X(F_DESTRUCT) \
    X(F_ENVIRONMENT) \
    X(F_CONTAINS) \
    X(F_MOVE_OBJECT) \
    X(F_ARRAY_APPEND) \
    X(F_ITER_INIT_SINGLE) \
    X(F_LOAD_STATUS) \
    X(F_STORE_STATUS) \
    X(F_QUERY_STATUS) \
    X(F_QUERY_MODULE_STATUS) \

/// F_BIND_MOUNT stores and consumes a string module name in a local descriptor slot.
/// F_LOAD_MOUNT pushes the bound module name from a local descriptor slot.
/// F_LOAD_GLOBAL_MOUNT pushes the object retained in a class mount slot.
/// F_ENTER_USING 0 consumes a module name or object; 1 consumes an object reference
/// or handle. It retains the acquired object until context exit.
/// F_EXIT_USING releases the innermost retained context.
/// F_LOAD_USING pushes the innermost retained context for a module or remote call.
/// F_CALL_MODULE consumes [module name or object, method name, arguments...] and pushes one result
/// (void for a native method returning no values). Operand is the total slot count.
/// F_CALL_OTHER consumes [object, shared method name, arguments...].
/// Operand is the total slot count, optionally ORed with CALL_KEYWORDS.
/// Returns one expression value (void when the method returns no values).
/// F_CLONE_PACKAGE consumes [package name or object, member name, (key, value)...],
/// where a void key denotes a positional initializer. Its operand is the pair count.
/// It pushes the cloned object's handle.
/// F_COPY duplicates the value at the given depth (zero is the top).
/// F_MATCH_SCALAR 0 consumes two scalar values and pushes whether they match;
/// argument 1 validates the top value without consuming it.
/// Integers match by value across widths/signs, floats match their own type,
/// strings match by content, and live object handles match by identity.
/// Numeric zero matches numeric zero, void, or an expired object handle.
/// Compound values are rejected.
/// F_ROTATE rotates the top argument values one position left.
/// F_LOAD_INDEX: [container, index] -> [value] (0), or [container, index, value] (1).
/// F_STORE_INDEX: [container, index, value] -> [value]; argument must be zero.
/// F_AGGREGATE_MAPPING n consumes n key/value pairs in source order and pushes a mapping.
/// F_ARRAY_APPEND 0 consumes [array, value], appending an owned value to the array.
/// F_ITER_INIT n initializes six frame-local slots starting at n: container, visited
/// keys, cursor, removal generation, key, and value. F_ITER_NEXT n updates the key
/// and value slots and pushes a boolean indicating whether an entry was found.
/// F_ITER_INIT_SINGLE also permits an object handle and iterates direct inventory.
/// F_CATCH_BEGIN saves a handler at the unsigned forward offset from the next instruction.
/// F_CATCH_END removes the innermost handler in the current frame; its argument is zero.
/// F_DESTRUCT replaces an object handle on top of the stack with void after
/// removing the live object from its owning runtime. Expired handles become void.
/// F_ENVIRONMENT replaces an object handle with its environment handle.
/// F_CONTAINS consumes [object, environment] and pushes an integer membership result.
/// F_MOVE_OBJECT consumes [environment, object], moves the object, and leaves the environment.
/// F_LOAD_STATUS and F_STORE_STATUS access a Boolean object-state slot; stores
/// normalize the stack top to integer zero or one and leave it as the result.
/// F_QUERY_STATUS and F_QUERY_MODULE_STATUS consume an object or module descriptor
/// and push integer zero or one; the operand is an unmarked string pool index.
/// An unresolved status raises a runtime error in the LPC caller.
/// These containment opcodes require a zero argument and object handles as operands.
/// F_SWAP exchanges the top two stack values; its argument must be zero.
/// F_STORE_LOCAL_BUFFER copies the stack-top string into an LpcBuffer local, reusing it when unshared.
/// F_STR_FINISH_LOCAL moves the accumulator into an LpcBuffer local and pushes the local's reference.
/// F_ADJUST_ARGS normalizes the entry frame to its argument count by padding or discarding arguments.
/// With ARGS_VARARG, its final slot receives a mapping of keyword and surplus positional arguments.
/// F_CALL / F_CALL_OTHER with CALL_KEYWORDS have a keyword mapping as their final actual argument.
/// Bytecode calls returning no values supply one void expression value to their caller.
/// F_JUMP adds its argument to the program counter (relative to the next instruction).
/// F_JUMP_IF_FALSE pops the top of the stack and jumps only if the value is false (zero/void).
/// F_JUMP_IF_FALSE_OR_POP / F_JUMP_IF_TRUE_OR_POP peek the top of the stack: if it is false / true, jump and
/// keep the value as the result; otherwise pop it and continue (used for short-circuit && and ||).
/// \brief The enum definition for opcodes using the X-macro technique.
/// This enum must be 0-based, with the first opcode having the value 0.
enum Opcode: uint8_t {
#define AS_ENUM(op) op,
    ALL_OPCODES(AS_ENUM)
#undef AS_ENUM
    INVALID_VALUE // start of invalid opcode, this must come last
};

namespace oparg {

inline constexpr uint32_t ARGS_VARARG = uint32_t{1} << 31;
inline constexpr uint32_t CALL_KEYWORDS = uint32_t{1} << 31;

/**
 *  @brief The enum definition for unary operation arguments used by the
 *  F_UNARY_OP opcode.
 */
enum UnaryOpArg {
    NOT,
    NEG,
    BITWISE_NOT,
    INC,
    DEC,
    INVALID_UNARY_OPARG
};

/**
 *  @brief The enum definition for binary operation arguments used by the
 *  F_BINARY_OP opcode. The consolidated binary operation argument follows
 *  the design style of Python's bytecode.
 */
enum BinaryOpArg {
    COMMA,
    ADD,
    SUB,
    MUL,
    DIV,
    MOD,
    BITWISE_AND,
    BITWISE_OR,
    BITWISE_XOR,
    LSH,
    RSH,
    LOGICAL_AND,
    LOGICAL_OR,
    EQUAL,
    NOT_EQUAL,
    LESS,
    LESS_EQUAL,
    GREATER,
    GREATER_EQUAL,
    INVALID_BINARY_OPARG
};

/**
 *  @brief The enum definition for assignment operation arguments used by the
 *  F_STORE_GLOBAL or F_STORE_LOCAL opcode.
 */
enum AssignOpArg {
    ASSIGN,
    ASSIGN_ADD,
    ASSIGN_SUB,
    ASSIGN_MUL,
    ASSIGN_DIV,
    ASSIGN_MOD,
    ASSIGN_AND,
    ASSIGN_OR,
    ASSIGN_XOR,
    ASSIGN_LSH,
    ASSIGN_RSH,
    ASSIGN_PREFIX_INC,
    ASSIGN_PREFIX_DEC,
    ASSIGN_SUFFIX_INC,
    ASSIGN_SUFFIX_DEC,
    INVALID_ASSIGN_OPARG
};

} // namespace oparg
