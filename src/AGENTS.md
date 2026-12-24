# Source Guidelines

## Design References

- Before adding classes or structs, check [lpcvm.md](../docs/lpcvm.md) for the object model and runtime types.
- Use [vm-architecture.md](../docs/vm-architecture.md) for stack execution and fabric boundaries, and [lpc-language.md](../docs/lpc-language.md) for the evolving language and compiler.
- Follow [development.md](../docs/development.md) for builds, unit tests, and benchmarks. Rebuild before running relevant tests for source changes.

## Naming and Source Layout

- For source filenames, use `lpc_` prefix for LPC language components and `vm_` prefix for VM components; no prefix for internal components.
- For identifiers, use `lpcvm` namespace for VM runtime components and `Lpc` prefix at global namespace for LPC abstraction classes.
  Existing runtime types also live in the global namespace; follow surrounding code without unrelated namespace migrations.
- Use PascalCase for class and struct names. Follow local conventions for members and functions.
- Edit Flex (`*.l`) and Bison (`*.yy`) sources, not their generated C++ files.

## Compiler

- Keep source-language rules in the compiler and lower them to the VM's bytecode semantics.
- `LpcCompiler` accepts a caller-supplied `FILE*` or source string. `preprocess()` returns text; `parse()` returns success and exposes the AST through `get_ast()`; `generate_code()` returns a `std::shared_ptr<ObjectClass>`.
- When implementing source loading, route filesystem access through the supplied fabric.
- Treat source text as untrusted. Route sensitive operations through the fabric contract in `ManagedRuntime`.

## Compiler performance

Use the [comparison workflow](../docs/development.md#evaluating-a-compiler-change) for changes that can affect compilation, emitted code, or resources held by compiled classes or the fabric. This includes changes to shared VM types and native imports. Skip performance runs for documentation-only changes.

- Before editing, capture a Release baseline for the affected fixtures. Preserve existing user edits and save baseline and candidate reports separately.
- Use focused benchmarks for local changes and the full compiler suite for shared compilation paths. Rebuild, run relevant correctness tests and repeat the same measurements.
- Compare end-to-end compile time, emitted size, heap usage and fabric costs. Report benefits and regressions together, including workloads, before and after values, variability and any unavailable measurements.
- Without a comparable baseline, report observations and avoid claiming a speedup or regression.

## Bytecode and Runtime Fabric

- Keep bytecode execution language-neutral. High-level policies, including possible LPC master-object hooks, belong at the fabric boundary.
- When changing `fabric_apply.hpp`, `fabric_apply.cpp`, or their callers, keep [vm-fabric-apply.md](../docs/vm-fabric-apply.md) aligned with the implemented behavior.
- Define opcodes in `vm_opcodes.hpp` and handlers in `vm_executor.cpp`; keep emission, decoding, stack effects, and tests consistent.
- Store literal constants in the constant pool and load them by index. Instruction arguments also encode slot indices, counts, operation selectors, and branch offsets.
- Address arguments and locals relative to the frame pointer in `DataStack`; address instance variables relative to the state offset in `ObjectState`.
- Keep program bytecode read-only during execution and mutable state separate. Preserve call-frame cleanup and return-value semantics.
- Treat bytecode as untrusted: validate operands, stack access, and control-flow bounds when adding handlers. Existing checks are not a complete bytecode verifier.
- Preserve thread confinement of stacks, mutable state, and reference counts. Route resource access through the fabric.
