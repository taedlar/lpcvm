# Stack Virtual Machine Architecture

The stack VM executes bytecode as language-neutral target code. A compiler maps
its source language into the VM's instructions, value representation, and calling
convention. The executor operates on stack slots, constant-pool entries, state
slots, and function bindings; source grammar and high-level language policies
belong to the compiler and host runtime.

LPC is the current frontend. Language neutrality describes the execution boundary,
not a claim that other language frontends already exist. A frontend must honor
the VM's concrete type, operator, and control-flow semantics, or lower its own
semantics into suitable instruction sequences and runtime services.

See [lpc-language.md](lpc-language.md) for the evolving LPC language and compiler,
[lpcvm.md](lpcvm.md) for runtime classes and object lifetimes,
[vm-fabric.md](vm-fabric.md) for fabric implementations and service contracts, and
[development.md](development.md) for build, test, and benchmark workflows.

## Execution Inputs

An `Execution` view associates a bytecode range with an optional program image,
receiving LPC object, and fabric. The host supplies a `DataStack`, a `ReturnStack`, and
the number of arguments already on the data stack when invoking `execute()`.

The current program-image container is named `ObjectClass`. It holds bytecode,
constants, and method bindings that locate function bytecode ranges. `ObjectState`
holds mutable value slots separately, so multiple instances can share program
code and constants. Blueprint registration, cloning, and hot-reloading are
higher-level uses of this separation, described in [lpcvm.md](lpcvm.md).
Variable and status names use fabric-interned `LpcStringRef` values, shared
across program images in the same fabric and retained by the program image.
Unnamed variable slots have null name references.
Objects with statuses allocate a status record containing a byte-packed string;
objects without statuses allocate no status record. Small strings may avoid
another allocation. The object resolves status identities and maps logical slots
through its class-owned layout. Instances retain their class; instantiation
freezes the class and its inherited graph so the layout remains stable. Local status names and their
logical slot indices share the virtual table's name index with method bindings;
the constant pool retains the names. Static call slots remain method bindings.

Each instruction determines which inputs it needs: constant loads require a
constant pool, global-slot access requires an LPC object, and string creation
requires a fabric. Numeric-only execution can omit the fabric.

## Data Stack and Values

`DataStack` holds `SValue` slots for arguments, locals, intermediate operands, and
return values. `SValue` is a compact tagged variant: primitive values are stored
directly, compound values use reference-counted storage, and object values use
handles. The same representation is used for mutable state slots.

The frame pointer identifies the first argument of the active function. Local
loads and stores address `fp + index`; `F_PUSH_N` allocates additional slots for
locals or temporary storage. Global loads and stores address the attached state
using a state offset and instruction argument. These are instance state slots,
not process-wide global variables.

Most operations consume operands from the top of the stack and leave a result.
For example, two constant loads followed by `F_BINARY_OP ADD` change the stack
from `[..., left, right]` to `[..., sum]`. Stores copy the top value into the
selected slot while leaving that value on the stack; `F_POP_N` discards values
that are no longer needed. `F_SWAP` exchanges the top two values without copying
temporary string storage. The compiler uses it after evaluating compound
assignment operands in RHS-first order, before applying `F_BINARY_OP`.

`F_AGGREGATE_ARRAY n` consumes `n` values in source order and pushes a new
fabric-managed array. Indexed operations validate the array, integral index,
and bounds. `F_LOAD_INDEX 0` replaces `[array, index]` with the element;
argument `1` retains the array and index beneath the loaded value.
`F_STORE_INDEX 0` replaces `[array, index, value]` with the assigned value.
Stores and array construction promote temporary strings and local string buffers
to owned strings before putting them in the array.
`F_ARRAY_APPEND 0` consumes `[array, value]`, promotes strings, and appends the
value; array comprehensions use this alongside the ordinary iterator instructions.

`F_AGGREGATE_MAPPING n` similarly consumes `n` key/value pairs and pushes a
fabric-managed mapping. Keys and values are promoted to owned strings when
needed; duplicate keys are applied in source order, so the final value wins.
The indexed load and store instructions also accept mappings with arbitrary
materialized keys. Missing-key loads return an empty value without insertion;
stores insert or replace an entry. Both load modes preserve the same stack
layout as array indexing. String keys are promoted to owned strings before
lookup, and stored values before insertion.

`F_ITER_INIT` and `F_ITER_NEXT` use six frame-local slots for the retained
container, visited mapping keys, cursor, removal generation, key, and value.
The next instruction pushes a success flag. Array traversal reads the live size;
mapping traversal tracks visited keys and restarts its scan after removals that
may move entries. Loop scope cleanup releases this state.
`F_ITER_INIT_SINGLE` additionally accepts an object handle. Inventory iteration
tracks weak visited handles and restarts from the first child when the
environment's inventory generation changes; expired environments are empty.

`F_COPY depth` duplicates a stack value (`0` selects the top), copying temporary
string storage as needed. `F_ROTATE n` rotates the top `n` slots one place left.
These let the compiler retain an indexed target while applying ordinary binary
or unary instructions, without evaluating its array or index expressions again.
`F_MATCH_SCALAR 1` validates the top value without consuming it; argument `0`
consumes two scalar values and pushes their match result. It compares integers
by value, nonzero floats and doubles only within their own type, strings by
content, and live object handles by identity. Numeric zeros match across types
and also match void or expired object handles; compound values are rejected.

Temporary strings are immutable and owned by their data stack. Stack slots are
read-only to callers; controlled local copies duplicate temporary string bytes,
and replacing or removing a slot releases its buffer range. Views returned by
`fetch_temp_string` must not be retained across buffer mutations. A global store
promotes a temporary string to an owning `LpcStringRef` through the fabric;
the assignment expression retains its stack value.

Releasing a temporary at the end of the string buffer truncates the buffer
without scanning stack slots. Non-tail releases compact the buffer and adjust
live nonempty temporary offsets. Empty temporaries have no meaningful buffer
offset and require neither compaction nor offset repair.

### String Accumulator

Each `execute()` invocation owns one initially inactive string accumulator,
separate from the stack's temporary-string buffer. Its capacity is reused across
concatenation chains within that invocation, not across invocations. The compiler
emits these instructions by default for eligible string addition chains;
clearing `CodeGenerationOptions::use_string_accumulator` retains stack-based
addition for comparison. See
[string-runtime.md](string-runtime.md) for storage, ownership, cleanup costs,
and compiler eligibility rules.

- `F_STR_BEGIN 0` requires an inactive accumulator, copies the stack-top string
  into it, consumes the operand, and activates the accumulator.
- `F_STR_APPEND 0` requires an active accumulator, appends the stack-top string,
  and consumes the operand. Append retains capacity and avoids intermediate
  results in the stack's string buffer.
- `F_STR_FINISH 0` requires an active accumulator, copies its bytes into a normal
  stack-owned temporary, and deactivates it while retaining its capacity.

All three instructions require a zero argument. Operands may be shared or
temporary strings, including empty strings and embedded NULs. Null references,
non-string operands, invalid states, and missing operands are errors. Accumulated
length is limited to `uint32_t`; finishing also respects the stack buffer's size
limit. Validation or allocation failure leaves the instruction's operand and
accumulator contents unchanged. An execution failure discards the accumulator.

Calls and returns, including implicit returns at the end of bytecode, require
an inactive accumulator. Finish a chain before making a call or starting another
chain. Ordinary instructions can execute while it is active.

Consuming a shared string or a buffer-tail temporary needs no buffer compaction
or stack scan. Consuming a non-tail temporary uses normal stack cleanup.
Finishing still copies the result, and storing over a temporary local still uses
normal local replacement semantics.

## Call Frames and Returns

The executor maintains a program counter, frame pointer, active bytecode bounds,
and state offset. `ReturnStack` stores the caller's continuation separately from
operand values: the return program counter, frame pointer, state offset, and
bytecode bounds.

`F_PUSH_FUNC` places a method-table index on the data stack. The arguments follow
that index, and `F_CALL` specifies their total slot count, including the index.
It resolves the callee's binding, saves the caller's execution state, establishes the
callee's frame, and switches to its bytecode range. Calls are dispatched by the
VM loop rather than by recursively invoking the C++ executor.

Static inherited-call bindings index a retained inheritance-path record containing
the defining program and cumulative state offset. Calls on the same path share
that record; repeated paths to the same program remain distinct. Direct edges
continue to govern dynamic lookup and inheritance traversal. Cycle validation
also includes retained paths, since they keep their target programs alive even
after an ancestor changes.

Each method binding records its local mount descriptor count. `F_CALL` appends
that many empty descriptors to the execution-owned mount stack and sets `mnt0_`
to the callee's base. `F_RETURN`, including implicit return, truncates this stack
at the callee's base and restores the caller's base from `ReturnStack`. Recursive
calls therefore have independent descriptor slots. Host method lookup supplies
the same count for allocation at `execute()` entry. Class mounts remain separate;
local mount indices are relative to `mnt0_`. Execution unwinding destroys the
mount stack and releases its owning string references. Local descriptors bind
module names; resource calls acquire the current module separately (see
[Function Calling](vm-function-call.md#function-local-native-mounts)).
For the native callback and prototype contracts, see
[Native Modules](native-modules.md).

Compiled function bodies begin with `F_ADJUST_ARGS`, whose operand is the formal
parameter count. It pads missing arguments with void values and discards surplus
arguments before allocating locals. The instruction is valid only at function
entry and also applies to host calls through `execute()`.

Keyword arguments are packed into one trailing mapping with string keys. The
high operand bit (`CALL_KEYWORDS`) on `F_CALL` marks this mapping, distinguishing
it from a positional mapping value. The remaining bits hold the total slot count.
For a final `...name` formal parameter, the compiler sets the high operand bit
(`ARGS_VARARG`) on `F_ADJUST_ARGS`. This entry collects surplus positional values
into the keyword mapping using their zero-based positions in the full actual
argument list as integer keys, removes their stack slots, and places the mapping
in the final formal slot. Missing fixed arguments are padded with void; absent
keyword arguments produce a new mapping, which may be empty. Host `execute()`
arguments are positional. Collected strings are promoted to owned storage.

`F_RETURN` specifies the number of values to preserve at the top of the stack.
It removes the completed frame's arguments, locals, and temporaries, then restores
the caller's continuation. Returning from the entry frame transfers control to
the host and reports the number of return values remaining on the data stack.
Execution state belongs to the invocation and its stacks; there is no process-wide
program counter or stack pointer.

## Bytecode Encoding and Dispatch

Each instruction consists of an 8-bit opcode and an 8-bit argument.
`F_EXTENDED_ARG` prefixes supply higher argument bytes, allowing the following
instruction to assemble a wider argument. The executor uses a 32-bit argument
accumulator and resets it after dispatching an ordinary instruction.

The dispatch loop uses computed goto with GCC and Clang, with a switch-based
fallback for other compilers. Both dispatch paths implement the instruction set
in [vm_opcodes.hpp](../src/vm_opcodes.hpp); execution handlers live in
[vm_executor.cpp](../src/vm_executor.cpp).

| Group | Opcodes | Stack or execution effect |
|-------|---------|---------------------------|
| Argument extension | `F_EXTENDED_ARG` | Accumulate higher bytes of the next instruction argument. |
| Stack | `F_PUSH_N`, `F_POP_N` | Allocate or discard value slots. |
| Constants | `F_CONST_I4/I8/U4/U8/F4/F8`, `F_CONST_STR` | Push a typed constant-pool entry. |
| Storage | `F_LOAD_LOCAL`, `F_STORE_LOCAL`, `F_LOAD_GLOBAL`, `F_STORE_GLOBAL` | Load a slot or copy the top value into it; stores preserve the top value. |
| Local buffer | `F_STORE_LOCAL_BUFFER`, `F_STR_FINISH_LOCAL` | Copy the top string, or move the active accumulator, into a fabric-pooled `LpcBuffer` local, reusing an unshared buffer; the stored value is left on the stack. |
| Operators | `F_UNARY_OP`, `F_BINARY_OP`, `F_MATCH_SCALAR` | Apply an operator or validate and match scalar values. |
| Containment | `F_ENVIRONMENT`, `F_CONTAINS`, `F_MOVE_OBJECT` | Read an object's environment, test direct membership, or move an object and leave its destination on the stack. Arguments must be zero. |
| String accumulator | `F_STR_BEGIN`, `F_STR_APPEND`, `F_STR_FINISH` | Consume a string to begin/append a chain, or push its completed temporary result. Arguments must be zero. |
| Calls | `F_PUSH_FUNC`, `F_CALL`, `F_ADJUST_ARGS`, `F_RETURN` | Select a function, enter and normalize its frame, or return values to the caller. |
| Branches | `F_JUMP`, `F_JUMP_IF_FALSE`, `F_JUMP_IF_FALSE_OR_POP`, `F_JUMP_IF_TRUE_OR_POP` | Change the program counter, optionally testing or removing the top value. |
| Exception handling | `F_CATCH_BEGIN`, `F_CATCH_END` | Save a handler and execution context; remove it on normal exit. A caught exception restores the saved depths and pushes a diagnostic mapping at the handler target. |

`F_CATCH_BEGIN` encodes a forward byte offset from the next instruction. The
target must lie on a two-byte boundary relative to the function start and
point to a complete instruction or the implicit return at the end of the function.

### Operator Semantics

The argument to `F_UNARY_OP` or `F_BINARY_OP` selects the operation. Unary
operations include logical negation, numeric negation, bitwise complement, and
increment/decrement. Increment and decrement preserve the operand's numeric type,
including floating point; operand support is defined by the individual handler.

Binary numeric operations promote operands to a common type: floating point
takes precedence, same-signedness integers take the wider type, and mixed-sign
integers become `int64`, or `uint64` when the unsigned operand is 64-bit. Bitwise
and modulo operations require integer operands; shifts retain the left operand's
type. Division by zero raises a VM exception. These are target-code semantics
that a frontend must account for when compiling expressions.

`ADD` also concatenates two strings, whether interned or stack-owned, into a
stack-owned temporary string. It preserves embedded NULs and does not require
a fabric. Other mixed string/numeric operands and other string binary operations
are unsupported. The frontend lowers `+=` using the same `ADD` operation followed
by a store; a global store promotes the temporary through the fabric.

### Branch Semantics

Branch offsets are signed byte displacements relative to the next instruction.
Targets are checked against the active function's bytecode range.

- `F_JUMP` branches unconditionally.
- `F_JUMP_IF_FALSE` consumes its condition and branches when it is false.
- `F_JUMP_IF_FALSE_OR_POP` and `F_JUMP_IF_TRUE_OR_POP` preserve the top value when
  taking the branch, and pop it when continuing to the next instruction.

Numeric zero and void are false; other values are true. These primitives support
conditional execution, loops, and value-preserving short-circuit evaluation
without encoding source-language statement forms in the instruction set.

## Fabric Boundary and Language Policies

The fabric supplies host runtime services beyond stack and bytecode mechanics.
`Execution` retains a `std::shared_ptr<ManagedRuntime>`. `ManagedRuntime` provides
shared-string allocation, filesystem access, and object table management.
Storing a temporary string in object state obtains an owning string through the
fabric. `F_CONST_STR` loads an owning string directly from the constant pool.

The object table is a core fabric service that maintains strong references to all
registered LPC objects and maps their unique names to references. This enables
execution without filesystem or compilation services (numeric-only execution with
objects), and supports fabric implementations that manage object lifetimes
differently than a traditional LPC mudlib. `Sandbox` extends `ManagedRuntime` with
a filesystem root and object loading/cloning services specific to file-based object
management.

This boundary could be extended with host calls, I/O and network events, and
high-level language policy hooks. An LPC runtime could use such hooks to consult
a **master object** for policies governing resource access, object loading, or
privileged operations. The host service would receive the request and caller
context, consult the policy, and perform or reject the operation. The executor
would continue to implement the same low-level stack and call mechanics.

Resource mounts consult `lpcvm::apply_resource_mount` at the fabric boundary.
It calls the installed master's `resource_mount(request, source_file, requester)` method, or interns the
request unchanged when no master is installed. Global mounts resolve during
compilation; lexical mounts resolve when bound. See [VM Fabric](vm-fabric.md)
for the policy result contract. Caller identity and policies for other privileged
operations remain future extensions.

## Execution Ownership and Future Scheduling

Stacks, mutable state, and reference counts are thread-confined. An invocation
must retain access to its program image, state, and fabric for the duration of
execution. Runtime checks detect conditions such as stack underflow, invalid
opcodes, and out-of-range branch targets; they do not constitute a complete
verifier for arbitrary bytecode.

Virtual threading remains a long-term goal and is not supported by the current
executor. Suspension would need to preserve the program counter, frame state,
data stack, and return stack. Scheduling must prevent concurrent access to the
same mutable state or stacks. Continuations holding thread-confined references
would need to stay on their owning worker or use an explicit safe handoff mechanism.
