# VM Fabric

The fabric supplies host runtime services to LPCVM execution: filesystem access,
shared strings, and object management. This document describes the fabric
implementations, their service contracts, and their use from C++.

See [LPCVM Ontology](lpcvm.md#fabric) for the fabric concept and object and value
lifetimes, and [Stack Virtual Machine Architecture](vm-architecture.md#fabric-boundary-and-language-policies)
for the execution boundary and possible language policy extensions.

`ManagedRuntime` provides the base RAII fabric. `lpcvm::Sandbox` extends it with
LPMud-style object loading, cloning, and filesystem services.

## RAII struct `ManagedRuntime`

Declared in [fabric.hpp](../src/fabric.hpp).

A lightweight RAII fabric usable on the stack for file and string services.
Object creation requires shared ownership, typically through
`std::make_shared<ManagedRuntime>()`. It needs no explicit initialization or
shutdown. Destruction releases its object and string table references. It cannot
be copied or moved. External owning references may survive destruction; a
surviving object's `retain_fabric()` returns empty after the runtime expires.

Provides default file access, shared-string services, and object table management
without requiring a sandbox. This is the base fabric for execution with or without
named object management. `make_shared_string()`, `shared_string_allocation_size()`,
`sweep_shared_strings()`, `emplace_object()`, `find_object()`, and `destruct_object()`
are virtual.

Custom storage implementations should override all three string services
consistently.

`file_search(name, search_paths)` is virtual and searches directories in order
for the first regular file, returning `std::optional<PathType>`.
The base runtime returns a canonical absolute host path. Absolute names are
checked directly; relative names require a search directory (use `"."` to search
the current directory). Missing files, dangling symlinks, and non-directory
search paths are skipped; no match returns `std::nullopt`. Other filesystem
errors are propagated as-is (e.g. `std::filesystem::filesystem_error`).
Empty names and embedded NUL bytes in names or searched directories throw `std::invalid_argument`.

The default fabric interns immutable shared strings. Equal byte sequences created
through `fabric.make_shared_string(value)` share one `LpcString` within
that fabric. The factory copies the input, including embedded NUL bytes.
The table holds a strong reference until sweeping or fabric destruction;
external owning references remain valid after the fabric is destroyed.

```cpp
ManagedRuntime fabric;
auto text = fabric.make_shared_string("hello");
auto bytes = fabric.shared_string_allocation_size(); // 22 on the 64-bit build
text = {};
auto removed_bytes = fabric.sweep_shared_strings(); // 22
```

`shared_string_allocation_size()` sums the allocation sizes of distinct strings
currently in the table: reference-count block, string metadata, characters, and
one trailing NUL byte (17 + length on the 64-bit build). It excludes allocator
and hash-table overhead. `sweep_shared_strings()` removes entries whose only
strong reference belongs to the table and returns their total allocation size.
Both operations take linear time in the table size and run on the owning thread.
Sweeping retains hash buckets; outstanding weak handles can delay the physical
release of removed strings' allocations.

`make_buffer(capacity)` acquires an empty mutable `LpcBuffer` (a `std::string`)
from a pool the runtime creates on first use. Copies of `LpcBufferRef` share
one buffer. When the last reference is released, the buffer is cleared and
recycled onto one of two free lists: buffers that fit in `std::string`'s inline
storage (`LpcBufferPool::small_capacity()`, 15 bytes on libstdc++), and larger
buffers that keep their heap capacity. Requests up to the small capacity are
served only from the small list; larger requests take a large buffer and grow
it if needed. Default limits keep up to 1024 small and 64 large buffers, and
free buffers larger than 64 KiB rather than recycling them.
`buffer_pool_stats()` reports live and recycled counts, and `trim_buffer_pool()`
frees recycled buffers. Live buffers retain the pool and may outlive the
runtime. Buffers released after the runtime is destroyed are freed directly.

### Scheduled maintenance

The host owns the timer and the runtime's thread confinement. `ManagedRuntime::maintain(now)`
is a virtual no-op by default. It may be called directly on the owning thread
at a safe point, when the runtime's container graph is not being mutated.
`now` is a `std::chrono::steady_clock::time_point` and defaults to the current
steady clock time.

Alternatively, a timer on any thread can call `request_maintenance()`. The
runtime must remain alive until the timer is stopped and all callbacks finish.
This only sets an atomic flag; it does not publish other data or perform any
resource operations. Requests coalesce. The executor checks for a pending
request at entry and after every 1,024 completed logical bytecode instructions,
calling `maintain()` on the execution thread. A request can remain pending if
execution ends before the next check. A host may also call
`service_maintenance_request()` at its own safe point, for example while the
executor is idle. Calling `maintain()` directly does not consume a pending
request.

Maintenance never runs concurrently with bytecode execution. The executor
defers servicing requests during nested execution, which can have an outer native
operation in progress. A long-running opcode or native call cannot be interrupted,
and an idle executor cannot service requests. This is a synchronous checkpoint,
not suspension back to the host event loop. Failures propagate to the host
without entering LPC exception handlers; the request remains pending for retry.
An exception aborts the current execution rather than suspending it for retry.
Overrides of `maintain()` must obey the same safe-point and ownership rules.

`Sandbox::configure_maintenance()` enables independent positive intervals for
garbage collection, shared-string sweeping, and buffer trimming; `std::nullopt`
disables a task. All tasks are disabled initially. Configuration starts each
deadline at `now + interval`; reconfiguration restarts deadlines. At each
maintenance call, due tasks run once in that order, and their next deadline is
the supplied `now + interval`. Missed intervals are coalesced. A failed task
and subsequent tasks remain due; successful earlier tasks keep their new
deadlines. Configuration validates all intervals before changing them.
Both configuration and direct maintenance must run on the owning thread, and
reentrant sandbox maintenance is rejected. The host must arrange timer requests
often enough for the desired scheduling precision.

```cpp
using namespace std::chrono_literals;
auto sandbox = std::make_shared<lpcvm::Sandbox>(root);
sandbox->configure_maintenance({30s, 60s, std::nullopt});
// In the host's timer callback (the host guarantees sandbox remains alive):
sandbox->request_maintenance();
// On the owning thread, when idle:
sandbox->service_maintenance_request();
```

The object table holds strong references to all registered LPC objects and maps
their unique names to references. `emplace_object()` registers or updates an object
using its own name, `find_object()` retrieves a registered object by name, and `destruct_object()`
removes an object from the table. Callers receive weak handles; the object is destroyed
once all remaining strong references are released.

```cpp
auto fabric = std::make_shared<ManagedRuntime>();
auto handle = LpcObject::create(fabric, "std/player", nullptr); // creates and registers
auto found = fabric->find_object("std/player");  // returns the LpcObjectRef
fabric->emplace_object(found);  // registers using the object's own name
fabric->destruct_object(handle);  // removes from table
```

The object table is immutable from a caller's perspective through `objects()` const
member. `emplace_object(obj)` rejects null objects, absent or empty names, and objects
belonging to another or expired fabric with `std::invalid_argument` before changing the table.
Replacing an existing name replaces both the object reference and the borrowed key.
The virtual method's overrides should preserve this contract. Derived classes access
the mutable table through `mutable_objects()` for custom implementations.
`LpcObject::create()` interns the name through the fabric and
stores an owning `LpcStringRef`; the object table borrows a view of those bytes.
`LpcObject::name()` returns an owning reference by value, allowing LPC variables
to share the string and retain it after object or fabric destruction. Unnamed
objects constructed directly have a null name reference; `create()` rejects empty
names and null fabrics. Objects hold only a weak fabric reference, avoiding an
ownership cycle with the object table. For an LPC object with a fabric-backed
class, the fabric must outlive the class and its constant pool, including when
the object is retained externally. Unused interned names remain until sweeping or
fabric destruction.

### Object containment

Objects can form a non-owning containment forest on the owning VM thread.
`lpcvm::move_object(object, environment)` inserts an object at the front of
the environment's inventory. It returns false for expired handles, objects
without the same live fabric, self-containment, or a move into a descendant;
rejection leaves the hierarchy unchanged. Moving into the current environment
is a successful no-op. Unregistered objects may participate. Allocation
failures propagate without changing the hierarchy.

On a retained object, `get_environment()`, `get_first_inventory()`, and
`get_next_inventory()` return weak handles, or empty handles at the ends of
the hierarchy. `lpcvm::eject_object(object)` makes an object a root while
preserving its inventory; ejecting a root or expired handle is a no-op.
Containment does not extend object lifetimes. Removing a matching object from
the table or replacing it with a different object detaches it and makes its
direct children roots, even if it remains alive elsewhere. Actual object
destruction does the same. Grandchildren remain with their parent. Fabric
destruction detaches its registered objects. Links exclusively between
surviving unregistered objects remain until detached or destroyed, but new
moves are rejected once their fabric expires.

## Applying fabric policies

`set_master(ObjectRef)` installs a policy object; `get_master()` retrieves it.
Set an empty reference to restore the default behavior.

Policy integrations use dedicated apply functions declared in `fabric_apply.hpp`.
These functions invoke policy hooks, validate results, and report status; callers
should not call policy hooks directly. New policy types should follow this pattern.
See [Fabric Apply Functions](vm-fabric-apply.md) for the function contracts and
behavior details.

## class `lpcvm::Sandbox`

Declared in [vm_sandbox.hpp](../src/vm_sandbox.hpp).

A concrete fabric implementation that extends `ManagedRuntime` with object loading and
cloning services. It loads and compiles source files into blueprint objects, finds registered
objects through the inherited object table, and creates clones that share a compiled `ObjectClass`
but have separate state.

The constructor accepts a mudlib root. File opening, searching, and object
loading resolve paths within that root, including symlink targets. Absolute
paths refer to the mudlib root. `file_search()` returns canonical mudlib-relative
paths suitable for `file_open()`; an existing candidate resolving outside the
root throws `std::filesystem::filesystem_error` with `permission_denied`.
The host must prevent concurrent filesystem changes between validation and
access; this is not an OS-level filesystem jail.

`load_object()` compiles an LPC source file and registers it as a blueprint object.
The compiler asks `resolve_inheritance()` to select each parent before binding
methods. `ManagedRuntime` resolves registered LPC objects by name; hosts may
override this hook for policy checks or substitution. `Sandbox` normalizes the
path under its mudlib root, adds `.lpc` when no extension is supplied, and loads
a missing parent. Recursive loading cycles and cyclic selected blueprint graphs
are rejected. Each compiled child retains the selected parent generations.

The inherited `ManagedRuntime::clone_object()` creates a new instance from an
existing LPC blueprint, sharing its `ObjectClass` but with separate state.
Hosts can override this service. Both operations register the object in the
inherited object table from `ManagedRuntime`.
These operations require a shared-owned sandbox, created with
`std::make_shared<lpcvm::Sandbox>(root)`. Calling object loading or cloning without
shared ownership throws `std::bad_weak_ptr` when creating an object. File and
string services remain usable with a stack-owned sandbox.

Shared-string allocation, accounting, and sweeping are inherited from
`ManagedRuntime` and remain available through the sandbox. The object table
inherited from `ManagedRuntime` holds strong references to all named objects
in this sandbox's filesystem domain.

## Execution Integration

A `lpcvm::Execution` accepts and retains a `std::shared_ptr<ManagedRuntime>`.
Copies of the execution share ownership; destruction or rebinding releases its
reference. `with_execution_context(fabric, bytecode, size, program)` replaces both the fabric
and bytecode binding.

`LpcObject` holds a weak fabric reference to avoid ownership cycles with the
runtime's object table. `retain_fabric()` locks that reference; an execution
constructed from an object acquires it even for objects without a program or state.
Stack-owned runtimes remain supported for file and string services, but cannot be
passed to the object factory.

Each LPC object uniquely owns its state and retains the class defining its
layout. Access to value and status slots goes through the object. An instance
creation attempt freezes its class and inherited class graph, even if a later
initializer fails; inheritance or class replacement then requires a new class
generation. The fabric's object table does not determine the class/state
association. Class graph mutation must not run concurrently with instantiation
or other class access. `ObjectClass::state_layout()` returns a class-owned
reference only after `freeze()`; it remains valid while the class lives. Copies
start unfrozen and build their own layouts when frozen.

`with_object(object)` binds and retains an LPC receiver without changing the
execution's fabric or the resolved variable base. Both variable and status
instructions require a receiver with a program. Status bits are stored on the
object, separately from its ordinary values.

String literals emit `F_CONST_STR`, which loads an owning string from the
constant pool without requiring an execution fabric. Storing a temporary string
in object state requires a live execution fabric to allocate an owning string.
Owning strings remain valid after the execution, program, or fabric is destroyed.

```cpp
auto fabric = std::make_shared<ManagedRuntime>(); // A shared Sandbox also works.
auto object = lpcvm::create_shared<LpcObject>(fabric, program);
lpcvm::Execution entry(fabric);
if (program->lookup_method("set_message", &entry))
    entry.with_object(object).execute(control, stack);
```
