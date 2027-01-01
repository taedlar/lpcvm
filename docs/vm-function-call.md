# Function Calling

In LPCVM, the following function calling scenarios are provided:

Scenario | Caller | Callee | Description
--- | --- | --- | ---
`F_CALL` | Bytecode | Bytecode | LPC code with static binding (local functions and inherited functions)
`F_CALL_OTHER` | Bytecode | Native or Bytecode | LPC code with runtime binding
`F_CALL_MODULE` | Bytecode | Native or Bytecode | Mounted modules
`lpcvm::Execution` | Native Code | Bytecode | lpcshell, MUD driver

## `F_CALL`
1. Push function index
2. Push arguments
3. `F_CALL`: push control frame, jump to begin of function bytecode

Static method bindings identify an implementation program and a relative state
offset. Inherited calls switch programs and add that offset to the current state
base; return restores the caller's program and state base. `f()` and `Parent.f()`
are resolved after all declarations have been collected, using the same
inheritance resolver as public runtime lookup. A void bytecode call supplies a
void expression value to its LPC caller; host-entered void methods still return
zero results.

`using (Parent) { .method(args); }` selects an inheritance alias lexically and
lowers to the same static binding and `F_CALL` as `Parent.method(args)`. It adds
no runtime context frames. Nested mount and inheritance contexts select the
innermost context: dot calls require an inheritance alias, and `::` calls require
a mount alias. Ordinary calls retain their normal lookup. Inheritance contexts do not propagate to callees.

## `F_CALL_OTHER`
1. Push object reference
2. Push function name as shared string
3. Push arguments
4. `F_CALL_OTHER`: dispatch the named method on the target object

`target->method(args)` evaluates the target once, then the arguments in source
order. The target must be a live object reference with a fabric;
weak handles (including `self`) are locked for the duration of the call. The
method name is emitted as a shared string. The operand counts the object,
method name, and actual argument slots. `CALL_KEYWORDS` marks a trailing keyword
mapping, with argument normalization following `F_CALL` conventions.

LPC callees use the bytecode fast path with their own program, state, and fabric.
Other objects receive `call_method`, with the name interned in the receiver's
fabric. The method consumes its arguments and returns zero or one values;
the executor checks the data and return stacks. A missing method is an error.
For LPC targets, the receiver's fabric caches public method resolution by class
and name; inheritance changes invalidate the cached result. Native dispatch
continues to call the object directly.

All compiled classes in an inheritance graph and their LPC objects must use
the same fabric. That fabric must outlive the classes and their constant pools;
they borrow it without extending its lifetime or checking for expiration. Name
resolution must run on its owning thread. The virtual table stores opaque
identities owned by the constant pool. `ObjectClass::fabric()` returns its own
constant pool's fabric, or null when the class has no pool.
Direct identity lookups also accept names from another fabric, resolving them
in the compilation fabric when necessary. The fabric's `make_shared_string`
and `find_shared_string` must agree on interned identities.

Call frames retain the caller and restore its context, including local mounts and lexical `using`
contexts, on return. Both call operands and the callee's arguments and locals
are removed, leaving one expression result; a void return becomes a void value.
Invalid targets, missing methods, and malformed operands raise execution errors.
Exceptions preserve the callee's source location and object. As with `F_CALL`,
LPC return frames remain available for inspection after an exception; callers must
pop them or destroy the return stack to release their retained references.

## `F_CALL_MODULE`
1. Push resource descriptor (module name or object reference) and function name
2. Push arguments
3. `F_CALL_MODULE`: acquire a named resource from the execution fabric or use
   the mounted object reference, then dispatch to native code or an LPC method.

### Function-local mounts

```lpc
int example(string module_name) {
    mount (module_name => Module);
    return Module::add(2, 3);
}
```

The host registers a named `NativeModule` with `ManagedRuntime::emplace_object`.
Its methods must be registered with `add_method` and `finalize_methods` before
calling them. Module names use the fabric's object-table namespace verbatim.
See [Native Modules](native-modules.md) for the callback stack contract,
signature setup, imports, prototypes, registration, and ownership rules.

`mount` evaluates its path and binds a nonempty string to a local descriptor;
it does not look up or retain the registered module. `F_BIND_MOUNT slot` consumes
the path and stores its immutable, fabric-interned name at `mnt0_ + slot`.
The mount body runs after binding; resource availability does not select the
`else` branch. Invalid binding values raise an execution error.

For `Module::method(args)`, `F_LOAD_MOUNT slot` pushes the bound name, followed by
the method name and arguments. The `F_CALL_MODULE` operand counts all these
stack values (two names plus actual arguments). It acquires the current object
registered under that name or loads a missing LPC object. Each call looks up the
registration again, so replacing or removing a module affects subsequent calls.
The acquired strong reference protects a module through callbacks, including a
callback that replaces its own registration. The method name is interned in the
module's fabric to match the native method table's pointer identities.
LPC modules use the same receiver-fabric method-resolution cache as `F_CALL_OTHER`;
the module acquisition itself is not cached.

The native module normalizes arguments using its method signature. Keyword
arguments are packed into a trailing mapping, following `NativeModule`'s existing
vararg convention. `call_method` receives an explicit `has_keywords` flag, so
a positional mapping is not mistaken for keyword arguments. Host callers must
set the flag when their final argument is a keyword mapping. Native callbacks consume their arguments and return the number
of results. LPC native calls accept zero or one result; zero becomes a void
expression value. The executor removes the descriptor and method operands and checks the returned
stack size and return-stack depth. Missing modules or methods, unbound descriptors,
unsupported resources, and invalid callback stack results raise execution errors.
Owning references created for acquisition are released on return or exception.

### Mount-alias `using` contexts

```lpc
mount (module_name => Module);
using (Module) {
    return ::add(2, 3);
}
```

`using(Module)` resolves a local mount name or loads a class-owned mount object
on entry and holds a strong reference to its module object for the context.
`F_ENTER_USING` establishes the context, `F_LOAD_USING` supplies its module to
`F_CALL_MODULE`, and `F_EXIT_USING` releases it on normal exit. Returns,
`break`, `continue`, and execution errors also release active references.
Nested contexts select the innermost module. A function called from within a
context does not inherit it; its `::method()` calls use that function's own
lexical context or the global implicit mount.

An unprefixed `::method()` inside `using` dispatches only through the selected
module. A missing method is an error rather than a fallback to the implicit
global mount. LPC module contexts retain the acquired object as well.

### Object `using` contexts

`using (object_expression) { ->method(args); }` evaluates the expression once.
`F_ENTER_USING 1` locks its object handle and retains a strong reference,
`F_LOAD_USING` supplies the target for `F_CALL_OTHER`, and `F_EXIT_USING` releases
the reference. Return, break, continue, and exception cleanup also release it.
The object remains alive even if its registration is removed within the block.
Nested contexts select the innermost context, and callees do not inherit it.

### Global mounts

```lpc
mount ("math" => Math);
int example() { return Math::add(2, 3); }
```

Before code generation, register the native module in the compiler's fabric.
Each class-owned global mount slot holds either a strong native-module reference,
a resolved resource name, or is empty. Code generation stores LPC objects and
unresolved resources as names for resolution at execution time.
`F_LOAD_GLOBAL_MOUNT` loads the slot's object or name; replacing or removing a
retained native module's registration does not change existing compiled programs.
The module's fabric must remain alive when calling it. Global and local aliases
can be used in the same function; local aliases retain their dynamic lookup behavior.
Global native mount bodies and `else` clauses are not supported.

Inheritance `using` calls use static `F_CALL` bindings as described above.
LPC module calls use the same VM frames and argument normalization as remote
calls, including `CALL_KEYWORDS`, object state, inherited methods, and void results.
Aliased global LPC mounts and local mounts find the current registered object
before each call; `using` retains it for the context's duration. Unaliased global
imports remain native-only.

Missing objects go through `apply_object_load` before the fabric's virtual
`load_object(path)` service. With a master installed, its
`object_load(name, source_file, requester)` hook must return a nonzero integer.
A missing hook or any other result denies loading; policy exceptions propagate.
Without a master loading is allowed. Existing objects bypass this load policy.
`resource_mount` still controls name binding independently. The base runtime
cannot load objects; `Sandbox` supplies LPC compilation and loading. Names should
use the sandbox's normalized object keys (for example `std/player`). A newly
loaded object receives `create` once through `call_create` before the resource
is used; this load-time dispatch may call a private LPC `create`, while a
missing method is allowed. Existing registered objects are not initialized
again.

## `lpcvm::Execution`
1. Prepare bytecode of `ObjectClass`
2. Prepare data stack (arguments)
3. Prepare return stack
4. Call `execute()`, retrieve return value from the data stack
