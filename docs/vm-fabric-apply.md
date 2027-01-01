# Fabric Apply Functions

This document defines the contract for the apply functions declared
in [`fabric_apply.hpp`](../src/fabric_apply.hpp) and implemented in
[`fabric_apply.cpp`](../src/fabric_apply.cpp). Mount and load applies mediate
fabric policy; the status apply dispatches reads without a policy hook.

## Policy hook behavior

The mount and load applies receive a `ManagedRuntime`, consult its installed
master policy, and invoke hooks on isolated data and return stacks. The hook method name is
interned in the policy object's fabric. The policy object is retained while its
hook runs. `source_file` is a host-supplied source identity, independent of debug
locations or `#line` directives; it may be empty when unknown. `requester` is
passed to LPC as an object handle and retained for the duration of the call.
Mount and load policy exceptions propagate to the caller. When LPC `catch` intercepts an
exception from an LPC hook, the mapping preserves the source location recorded
by the hook's execution. For exceptions without LPC context, the VM uses the
calling instruction's location.

The result codes are `LPCVM_APPLY_SUCCESS`, `LPCVM_APPLY_DENIED`, and
`LPCVM_APPLY_RESOURCE_NOT_FOUND`. For mount and load, a missing hook or
unavailable policy fabric does not fall back to an unguarded operation.

## `apply_resource_mount`

```cpp
int apply_resource_mount(
    ManagedRuntime& fabric,
    LpcStringRef& resource,
    std::string_view request,
    std::string_view source_file,
    ObjectRef requester,
    const PathType* load_path = nullptr);
```

This resolves a requested resource name; it does not check whether that resource
exists.

- Before returning, it clears `resource`. If no master is installed, it interns
  `request` in `fabric`, stores it in `resource`, and returns success.
- With a master installed, it calls
  `resource_mount(request, source_file, requester)`. The hook must exist and
  return exactly one string value. Immutable strings, mutable buffers, and
  temporary strings are accepted; the resulting bytes are interned in
  `fabric`.
- A missing hook, expired policy fabric, invalid result count, or non-string
  result returns denied, leaving `resource` empty. An empty string is still a
  valid successful result; callers may impose additional constraints.

Global mounts run the policy during compilation, including unaliased imports.
Local mounts run it when bound and keep the resolved name for later resource
calls. Later policy changes do not rewrite names already bound. Source identity
comes from the defining program, and local calls pass the current object (or an
empty handle when there is no object).

## `apply_object_load`

```cpp
int apply_object_load(
    ManagedRuntime& fabric,
    ObjectRef& object,
    std::string_view name,
    std::string_view source_file,
    ObjectRef requester);
```

This obtains a named object, invoking the fabric's load service only when the
object is not already registered.

- It first looks up `name` in the fabric. A found object is assigned to `object`
  and returns success without consulting master policy.
- For a missing object, it calls the master's
  `object_load(name, source_file, requester)` hook when a master is installed.
  Exactly one integral, nonzero result permits loading. A missing hook,
  unavailable policy fabric, invalid result count, or any other result denies
  the request.
- Without a master, loading is permitted. After permission, it calls
  `fabric.load_object(PathType(name))`, or `fabric.load_object(*load_path)`
  if a source path is supplied. The supplied path does not change lookup or
  the name presented to policy. A newly returned object receives its
  `call_create` lifecycle method, which may resolve a private LPC `create`;
  an absent method is allowed. Existing registered objects are not initialized
  again. A successful object is assigned to `object` and returns success; an
  empty result returns `LPCVM_APPLY_RESOURCE_NOT_FOUND`.
- On denied and not-found results, `object` is empty. Exceptions from the policy
  or load service propagate. If lifecycle initialization throws or returns an
  invalid stack result, the newly loaded registration is removed and the error
  propagates.

Resource-name mapping and object loading are separate decisions:
`resource_mount` resolves a mount name, while `object_load` controls whether a
missing object may be loaded. Existing objects bypass only the load policy, not
resource-name resolution performed by the caller.

## `apply_object_status`

```cpp
int apply_object_status(bool& value, const ObjectRef& object, void* member_identity);
```

This dispatches a public status read without consulting a master policy hook.
The identity is a borrowed `LpcString` pointer; it is re-interned in the
receiver's fabric, so it may originate in another fabric. The fabric's virtual
`query_object_status` is called first; either boolean result takes precedence
over an object status, while `std::nullopt` falls back to the object. The default
provider returns `std::nullopt`. The provider is consulted on every external
read, including when an LPC fallback location is cached. A provider must not
re-enter this apply for the same query.

A null or unknown identity reads false. On success, the function writes `value`
and returns `LPCVM_APPLY_SUCCESS`. A null object or expired receiver fabric
throws, leaving `value` false; provider and other exceptions propagate.

Local status reads use an internal resolved-index variant. It preserves lexical
access to private and inherited slots and does not consult the fabric provider.
The receiving LPC object translates slots using its class-owned layout.
Status writes do not use this apply.

## `apply_uncaught_exception`

```cpp
void apply_uncaught_exception(ManagedRuntime& fabric, const LpcMappingRef& error,
    ObjectRef party) noexcept;
```

When an exception escapes the outermost bytecode execution on a thread, the
executor calls the current fabric's master hook `uncaught_exception(error, party)`.
Nested executions, including policy calls on isolated stacks, first propagate to
their caller so an enclosing LPC `catch` can handle the failure without a report.

The hook receives the same diagnostic mapping as LPC `catch` with `message`,
`file`, `function`, `line` and `column`. The second argument is a handle to the
raising object, empty for objectless execution. A nested VM exception retains
its original location and raising object.

Reporting is best effort. Missing hooks, unavailable masters, hook return values
and reporting failures are ignored. The original exception continues to the
host with its existing type and context. Allocation failures (`std::bad_alloc`)
bypass both LPC handlers and reporting.
