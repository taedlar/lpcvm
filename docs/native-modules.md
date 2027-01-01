# Native Modules

Native modules are the host-to-LPC extension boundary in LPCVM. A C++ host
registers a `NativeModule` in a fabric; LPC code can then call its methods or
use its named prototypes to create LPC-callable objects. This guide describes
both the VM callback contract and the LPC resource syntax.

For general object and value ownership, see [LPCVM Ontology](lpcvm.md). For
mount lookup and bytecode dispatch details, see [Function Calling](vm-function-call.md)
and [LPC Language](lpc-language.md#resource-descriptors-and-module-calls).

## What a Native Module Is

`NativeModule` is an `lpcvm::Object` with a finalized table of named methods and
optional named prototypes. It is not itself LPC bytecode. Its methods are C++
callbacks; its prototypes are C++ factories that return registered objects
callable through LPC's normal object-call interface.

The host controls the capability boundary:

- A module is discoverable by LPC only when it is registered in the relevant
  fabric or retained by a compiled global mount.
- LPC mount syntax does not restrict what C++ code a callback can do. Treat
  registered modules as privileged host capabilities; expose only operations
  appropriate for the code that can mount them.
- LPC values, object state, stacks, and LPCVM reference counts are
  thread-confined. Use a module on its owning VM worker thread.

The primary API is declared in [native_module.hpp](../src/native_module.hpp).
The shell's I/O module in [console_module.hpp](../src/lpcshell/console_module.hpp)
and [console_module.cpp](../src/lpcshell/console_module.cpp) is a small working
example.

## Registering and Publishing a Module

A module must have a nonempty, stable `name()` to be registered with
`ManagedRuntime::emplace_object()`. Construct it with the fabric whose strings,
objects, and LPC values it will use. Add all methods and prototypes, then call
`finalize_methods()` after registration and before publishing or using it.
Registration holds a strong object reference; the returned object handle is weak.

The snippets below use these headers:

```cpp
#include "lpc_compiler.hpp"
#include "native_module.hpp"
#include "vm_executor.hpp"

#include <cstdint>
#include <cstddef>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>
```

```cpp
class MathModule final : public NativeModule {
public:
    explicit MathModule(std::shared_ptr<ManagedRuntime> fabric)
        : NativeModule(std::move(fabric)) {
        SymbolSignature signature{};
        signature.b.is_function = 1;
        signature.b.data_type = T_INT;
        signature.b.num_formal_params = 2;
        add_method("add", signature, add);
        finalize_methods();
    }

    std::string_view name() const override { return "math"; }

private:
    static int add(NativeModule*, lpcvm::DataStack*, lpcvm::ReturnStack*, int);
};
```

In the host, register the module before compiling code that uses a global
aliased mount:

```cpp
auto fabric = std::make_shared<ManagedRuntime>();
auto math = lpcvm::create_shared<MathModule>(fabric);
fabric->emplace_object(math);

LpcCompiler compiler;
compiler.use_fabric(fabric);
compiler.parse(R"(
    mount ("math" => Math);
    int main() { return Math::add(19, 23); }
)");
auto program = compiler.generate_code();
```

Production hosts should check the result of `parse()` and `generate_code()` and
report `compiler.messages()` on failure. The compiler's fabric is used to
resolve global native mounts; execution also needs a fabric for module calls.

## Native Method Signatures

`SymbolSignature` is the metadata passed to `add_method(name, signature,
callback)`. Initialize it to zero, then set the fields relevant to the method:

- `is_function = 1` marks a method.
- `data_type` describes the declared return type.
- `num_formal_params` is the formal parameter count (an 8-bit field, up to 255).
- `is_vararg = 1` makes the final formal parameter the catch-all mapping.

The VM uses the formal count and `is_vararg` to normalize arguments. It does
not use `data_type` to coerce or validate runtime argument values; callbacks
must validate values they consume. For a fixed-arity method, missing arguments
are padded with void (`std::monostate`) and surplus positional arguments are
discarded before the callback runs. The callback receives the normalized count,
which equals `num_formal_params`.

For a vararg method, `num_formal_params` includes the final catch-all slot and
must be at least one. The preceding slots are fixed parameters. The final slot
contains an `LpcMappingRef`: supplied keyword arguments are passed through, and
surplus positional arguments are added under their zero-based argument
positions. If the caller supplied no keyword mapping, the VM creates one. When
calling `call_method()` directly, set `has_keywords` to true only when the last
actual argument is that keyword mapping; a positional mapping alone is not a
keyword argument.

`add_method()` rejects null callbacks and changes after finalization. Method
names must be unique; duplicate methods are diagnosed by `finalize_methods()`.
Method and prototype names share one namespace. Names are interned in the
module's fabric, so public calls should go through `call_method()` or the VM
dispatcher rather than passing arbitrary string pointers to `query_member()`.

Native objects expose Boolean statuses by calling the protected
`initialize_status_storage(count)` and overriding `resolve_status(void*)` to
map member identities to bit indices. Retain the names as `LpcStringRef`s
interned in the object's fabric and return `std::nullopt` for unknown identities.
`lpcvm::Object` subclasses, including `NativeModule` subclasses, can use
`identity_matches(identity, retained_name)` in `resolve_status()` to
compare interned identities without comparing string contents. It returns false
if either argument is null; names from different fabrics do not match.
The protected `status_at()` and `set_status_at()` access those bits by index;
the public `query_status(identity)` and `set_status(identity, value)` resolve
them by identity. Direct callers must pass an `LpcString` pointer interned in
the receiver's fabric; `apply_object_status()` interns cross-fabric query names
there. The VM uses this apply for external status reads, consulting the fabric's
provider first. Native objects may override the identity-based `query_status()`
to provide computed statuses; direct calls bypass the fabric provider. The setter
returns false for an unknown identity. The
`query_status(std::string_view)` convenience overload interns in the receiver's
live fabric. LPC uses `Alias::name` for a mounted module and
`object->name` for an object. Queries do not invoke `call_method()` and do not
report method or prototype availability. Module queries follow the same mount
acquisition and load-policy rules as module calls. As with other object state,
status queries and mutations are confined to the owning VM thread.

## Callback Stack Contract

The callback type is:

```cpp
int (*)(NativeModule* self, lpcvm::DataStack* data,
        lpcvm::ReturnStack* returns, int num_args)
```

The callback receives a pointer to the receiver module (`self`), the caller's
stacks, and the normalized argument count. Arguments occupy the top
`num_args` data-stack slots; older caller values may be below them. The callback
must:

1. Read or retain any argument data it needs.
2. Consume all normalized argument slots.
3. Push exactly as many result values as it returns.
4. Leave the return stack at its entry depth.

Native LPC calls accept zero or one result. A zero-result native call evaluates
to void in LPC, so it remains usable as an expression. The VM checks the
callback's result count and stack shape for LPC dispatch. Direct C++ callers
should enforce the same stack contract themselves. Return a nonnegative result
count on success; a negative callback result is invalid and becomes an error.
Throw a standard C++ exception for invalid inputs or host-operation failures;
errors propagate through VM execution and can be handled by LPC `catch`.

Here is an implementation for the `add` method above:

```cpp
int MathModule::add(NativeModule*, lpcvm::DataStack* stack,
                    lpcvm::ReturnStack*, int num_args) {
    if (num_args != 2)
        throw std::runtime_error("Invalid normalized argument count");

    const auto first = stack->size() - static_cast<std::size_t>(num_args);
    const auto as_int = [](const SValue& value) -> int32_t {
        if (const auto* n = std::get_if<int32_t>(&value))
            return *n;
        if (const auto* n = std::get_if<uint32_t>(&value);
            n && *n <= static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
            return static_cast<int32_t>(*n);
        throw std::runtime_error("Expected a 32-bit integer");
    };

    const int64_t sum = static_cast<int64_t>(as_int((*stack)[first])) +
                        as_int((*stack)[first + 1]);
    if (sum < std::numeric_limits<int32_t>::min() ||
        sum > std::numeric_limits<int32_t>::max())
        throw std::runtime_error("Integer addition overflow");
    stack->pop_n(static_cast<std::size_t>(num_args));
    stack->push(static_cast<int32_t>(sum));
    return 1;
}
```

Avoid retaining references into the data stack across stack mutations. A string
read through `string_at()` or `top_string()` is a borrowed view; copy or intern
it before retaining it. Use `push_temp_string()` for a string result that only
needs to be returned to the VM. If a temporary string or buffer must outlive
its stack slot (for example, when stored in a container), promote it to an
owning shared string using the module's live fabric.

## Importing Methods

`import_method(source, name)` imports one method from an owning
`lpcvm::SharedPtr<NativeModule>`. The source must already be finalized and the
destination must not be finalized. `export_methods()` is likewise available
only after finalization and includes previously imported methods.

An import copies the resolved callback and signature and retains the module
that originally registered that method. Calling an imported method passes the
original module as `self`, not the destination that imported it. This preserves
stateful receiver behavior across multiple import layers. The destination
interns its copy of the method name in its own fabric, so import dispatch can
cross fabrics; however, the original source fabric must remain alive for calls.
The source module reference does not keep its fabric alive.

Methods and imports occupy one namespace. An imported duplicate is rejected
immediately; other duplicate method names fail finalization. The diagnostic
recommends using an aliased LPC mount when two providers need to remain
separately addressable. Imports are native-only, cannot be added after
finalization, and cannot form cycles because each source must be finalized
before it can be imported.

```cpp
class MathFacade final : public NativeModule {
public:
    MathFacade(std::shared_ptr<ManagedRuntime> fabric,
               lpcvm::SharedPtr<NativeModule> source)
        : NativeModule(std::move(fabric)) {
        import_method(std::move(source), "add");
        finalize_methods();
    }

    std::string_view name() const override { return "math-facade"; }
};

auto source = lpcvm::create_shared<MathModule>(fabric);
fabric->emplace_object(source);
auto facade = lpcvm::create_shared<MathFacade>(fabric, source);
fabric->emplace_object(facade);
```

## Native Prototypes

Use `add_prototype(name, factory)` to make an LPC object factory available as
`new(Package::Name)` or, inside `using (Package)`, `new(::Name)`. A prototype
is not a callable method and is not included in `export_methods()` or method
imports. It shares the method namespace, so a prototype and method cannot have
the same name.

The factory callback receives the package as `NativeModule*` and both VM
stacks. It does not receive initializer arguments. Its only responsibility is
to construct and register the object; after the factory returns, the VM passes
the initializer list to the new object's public `create` method using normal
positional and keyword argument binding. The clone must expose a public
`create`; missing and private methods are errors. See [LPC packages and
modules](lpc-language.md#lpc-packages-and-modules) for the separate
load-time behavior of mounted objects.

On success, a factory pushes exactly one live object handle registered in the
package's fabric, leaves the return stack unchanged, and returns `1`. It must
not alter any preexisting data-stack entries. The VM verifies the resulting
stack shape, that the handle locks, and that the target is registered in that
same fabric. For an unknown prototype, dispatch returns `-1` without changing
either stack. If a factory returns `-1`, it must also leave both stacks
unchanged. Construction failures should throw. If construction registers an
object before later work can fail, the factory must remove that partial
registration before rethrowing.

A common cleanup pattern is to register the new object, then remove that
registration if transferring its handle to the stack fails:

```cpp
const auto handle = fabric->emplace_object(
    lpcvm::create_shared<Widget>(fabric, object_name, value));
try {
    stack->push(handle);
} catch (...) {
    fabric->destruct_object(handle);
    throw;
}
return 1;
```

A prototype factory is the native equivalent of an LPC package constructor: it
can create any registered `lpcvm::Object` implementation that satisfies the
public method-call contract, not just an `LpcObject`. Calls on the resulting
handle use normal LPC object dispatch.

## Making Methods Available in LPC

### Aliased mounts

An aliased global mount gives LPC a named resource descriptor:

```lpc
mount ("math" => Math);

int calculate() {
    return Math::add(19, 23);
}
```

Global mount paths must be compile-time strings. The compiler resolves a
registered native module while generating the class; the class retains that
module reference. Replacing or removing the object-table entry afterward does
not change the class-owned global binding. The module's fabric still must stay
alive for calls.

A function-local aliased mount can use a dynamic path:

```lpc
int calculate(string requested_module) {
    mount (requested_module => Module);
    return Module::add(19, 23);
}
```

The local mount binds the name, not the module object. Each direct
`Alias::method()` call resolves the current registration. A `using (Alias)`
block instead acquires the module once and retains it through that block:

```lpc
int calculate(string requested_module) {
    mount (requested_module => Module);
    using (Module) {
        return ::add(19, 23);
    }
}
```

The unprefixed `::` call uses only the selected module; it does not fall back
to the implicit global EFUN namespace. Nested contexts select the innermost
module, and a callee does not inherit the caller's `using` context.

### The implicit EFUN namespace

An unaliased global mount contributes methods to the implicit root namespace:

```lpc
mount ("efun://console");

void prompt() {
    ::write("Name: ");
}
```

The compiler resolves unaliased global native mounts and imports only methods
referenced by `::method()` into a class-owned module. A missing method is a
compile-time error; two mounted providers for a referenced name are ambiguous.
Use aliased mounts when code needs to choose between providers or when it needs
an explicit `using` boundary.

### Named prototypes

Register a module containing prototypes in the fabric, mount it with an alias,
then construct the named object in LPC:

```lpc
mount ("native-package" => Package);

object widget = new(Package::Widget){ 7, label = "demo" };
```

The initializer list is passed to the new object's public `create` method.
The factory only constructs and registers the object; it does not receive the
initializer values. A prototype object can then be called like any other LPC
object.

## Lifetimes, Imports, and Resolution

Keep the following ownership rules in mind when hosting modules:

- `emplace_object()` retains a registered module in the fabric's object table.
  The returned `ObjectHandle` is weak. Removing the registration releases that
  table reference, but active calls, `using` scopes, global class mounts, and
  imports may retain the object longer.
- Local mounts retain a name, not a module; they resolve the registered object
  when called. Global aliased native mounts bind the object at compile time.
- `using (Alias)` retains the resolved object for the context's lifetime,
  including across nested calls and early exits.
- An imported method retains its original module, but not that module's fabric.
  Keep the source fabric alive for as long as the import may be called.
- Native method names are compared by interned identity. Runtime dispatch
  interns the requested method name in the receiver's fabric. Direct C++ calls
  must use a name interned by that same fabric.

Mount requests and loading may pass through fabric policy hooks. Local mount
paths can be dynamic and policy-aware; global native mounts are resolved during
compilation. Hosts that need policy decisions should review
[Fabric Apply Functions](vm-fabric-apply.md) and the resource-loading rules in
[VM Fabric](vm-fabric.md).

## Failure Modes and Checklist

The VM reports missing modules, missing methods, unsupported resources,
expired or invalid prototype results, malformed stack results, and callback
exceptions as execution errors. A method lookup miss returns `-1` before
argument normalization; an invalid result count from a registered method is an
error. Native callbacks should not return success-shaped defaults for failed
host operations.

Before publishing a module, verify:

- It has a stable, nonempty object name and is constructed with the intended
  fabric.
- Every callback and factory is non-null and registered before finalization.
- Signatures accurately declare formal arity and vararg behavior; callbacks
  validate value types explicitly.
- Method callbacks consume normalized inputs, produce the declared number of
  values, and preserve the return-stack depth.
- Prototype factories register their result in the package fabric and clean up
  partial registrations on exceptions. Initializer validation belongs to the
  resulting object's public `create` method.
- Any imported method's original module and fabric remain alive for the
  required duration.
- The module exposes only host capabilities appropriate to the LPC code that
  can mount it.
