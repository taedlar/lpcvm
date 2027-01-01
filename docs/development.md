# LPCVM Development

This document covers building, unit tests, and benchmark workflows. Run the
commands below from the repository root.

See [lpcvm.md](lpcvm.md) for the object and value model and runtime class reference,
and [vm-architecture.md](vm-architecture.md) for the stack machine, bytecode, and
sandbox architecture. See [lpc-language.md](lpc-language.md) for the language
and compiler outline currently under development. For host extensions, see
[Native Modules](native-modules.md). The complete documentation map is in
[docs/README.md](README.md).

## Build

Install a C++20 compiler, CMake 3.28 or newer, Bison 3.2 or newer, Flex 2.5 or
newer, Git, and a build tool such as Make or Ninja. CMake fetches the third-party
dependencies from GitHub during configuration, so the first configure requires
network access.

Configure a debug build with tests enabled, then compile:

~~~bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build --parallel
~~~

This builds the VM library, `lpcfront`, unit tests, and benchmarks. To omit tests
and benchmarks, configure with `-DBUILD_TESTING=OFF`. After editing source files,
rerun the build command to compile the changes.

## Unit Tests

After building with `BUILD_TESTING=ON`, run the test suite through CTest:

~~~bash
ctest --test-dir build --output-on-failure
~~~

CTest runs the GoogleTest unit tests and the `lpcfront` command-line tests.
`--output-on-failure` displays diagnostics for failed tests. To list available
tests or run only the constant-pool tests:

~~~bash
ctest --test-dir build --show-only
ctest --test-dir build --output-on-failure -R '^ConstTableTest\.'
~~~

Rebuild before rerunning tests; CTest does not compile source changes. For a
multi-configuration generator such as Visual Studio, add `--config Debug` to the
build command and `-C Debug` to the CTest commands.

## Benchmarks

Benchmarks need `BUILD_TESTING=ON`. Use an optimized `Release` configuration for comparisons.

### Status storage

`run_bench --benchmark_filter='status_(construct|write|read)'` measures object
construction at 0, 1, 64, 120, 121, 130, and 256 statuses, status writes, and
local and external VM status reads compared with method calls. On Linux with
allocator hooks, build and run `profile_status` to report object/state sizes,
retained bytes, and allocation counts for the same construction cases. Compare
timing and allocation profiles separately. Both drivers freeze the class before
measurement, so class-layout construction is excluded from per-instance costs.

`run_bench --benchmark_filter='object_call_method'` measures direct
`LpcObject::call_method` hits and misses with 1, 16, and 128 methods, using
identities from the object's fabric. `object_call_inherited_method` measures
calls at inheritance depths 0, 1, 4, and 8, with depth 0 as the local-method
control. Hit cases include executing a trivial method and consuming its result.

### Evaluating a compiler change

1. Identify the expected benefit and likely costs. Select the affected cases
   below plus a general control such as `Mixed`. If the fixtures miss the
   changed path, add a representative case and use it on both versions.
2. Before editing, run the [compiler benchmarks](#lpc-compiler) and
   [profiles](#compiler-heap-and-fabric-profiles) on the starting tree.
   Record the revision, existing local changes, hardware, toolchain and build
   flags. Save the JSON and CSV files under a separate baseline directory in
   the build tree. If edits already exist, use an isolated copy of the
   intended baseline when available to keep local edits intact.
3. Rebuild, run relevant correctness tests and repeat on the same idle host
   with identical flags, fixtures, filters and profiler settings. Run timing
   and profiling separately. Save candidate reports separately. Check for
   errors, skipped cases and missing rows before comparing results.

| Changed path | Cases to compare | Additional evidence |
| --- | --- | --- |
| General compiler or shared data structures | Full suite, including Minimal and Mixed | Fixed costs and scaling across copy counts |
| Preprocessor or source loading | Macros vs Expanded, Includes vs Mixed | Preprocess time, file searches and opens |
| Parsing or emission | Mixed and affected language features | Parse and Generate times, bytecode and constant pool sizes |
| Inheritance | Inheritance vs Includes | Child and combined bytecode, retained heap |
| Native imports | NativeUnaliased vs NativeAliased and both Distinct variants | Import count, object lookups, allocation traffic and retained heap |
| Interning or resource lifetime | RepeatedStrings vs UniqueStrings, Same vs Changing | Peak heap, growth after unload and residual bytes after sweep |

Compare each case to **itself across versions**. Paired fixtures help explain
differences. For example, use
`--benchmark_filter='BM_LpcCompiler/(Compile|Generate)/(Mixed|Native[^/]*)/'`
for native import changes. Keep both Fresh and Reused and all applicable scales.
When emitted instructions change, also run relevant [VM benchmarks](#bytecode)
to assess execution cost.

Report median Compile wall time and the interquartile range across seven
repetitions. Use individual JSON repetitions for quartiles. Rerun noisy or
borderline results before drawing conclusions. Match profile rows by
`case,copies,mode,loads` and compare Reused against its Control when interpreting
sweeps. Report before and after values with units, absolute changes and
percentages for positive baselines. Include tradeoffs such as faster compilation
with higher retained memory. State which measurements were unavailable and why.

### LPC compiler

Build and run the compiler suite in Release mode. For end-to-end timings and
code sizes alone, narrow the filter to `BM_LpcCompiler/Compile/`.

~~~bash
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build-release --target run_bench
./build-release/benchmarks/run_bench --benchmark_filter=BM_LpcCompiler \
    --benchmark_min_time=0.1s --benchmark_repetitions=7 \
    --benchmark_out=build-release/compiler.json --benchmark_out_format=json
~~~

The [LPC fixtures](../benchmarks/fixtures) accept LF or CRLF line endings.
CMake prepares copies with LF in the build directory, including headers.
Rebuild after editing fixtures. Source and header byte counts describe the
copies used by the compiler. Keep `work000` as the final function, starting on
its own line. The harness copies that function 1, 16 or 128 times with
distinct names. Minimal always uses one copy. Mixed and Includes each add
one shared helper, defined inline or in `score.h`. Macros and Expanded use
equivalent expressions. UniqueStrings varies `room000` per copy while
RepeatedStrings keeps it fixed. At one copy these two inputs are identical.

The [Inheritance fixture](../benchmarks/fixtures/inheritance.lpc) calls
`score()` using the same loop as Includes. The harness compiles `score.h`
as a separate parent and registers it as `score` before measuring the child.
Use `--benchmark_filter='BM_LpcCompiler/Compile/(Inheritance|Includes)/'`
to compare them. For Inheritance, `bytecode_bytes`, function counts, constant
pool counters and ratios cover only the child. `parent_bytecode_bytes` counts
the shared helper once and `combined_bytecode_bytes` sums both programs.
These counters exclude inheritance metadata.

- `Compile` measures compiler construction, configuration, parsing and default
  code generation. Fabric construction and teardown of the compiler, class
  and fabric are outside timing. No LPC code executes.
- `Preprocess` returns text. `Parse` includes preprocessing. `Generate` starts
  with a newly parsed AST on each iteration. These times overlap.
- `Fresh` supplies a new runtime for each iteration. `Reused` keeps the
  runtime from a validation compile. Both use a new compiler each time.
  Includes measures header access with a warm filesystem cache.

Use the wall-time column for latency. Throughput uses top-level source bytes
and wall time. Header bytes appear separately. Compile and Generate report
bytecode length, bytes per function, the bytecode/source ratio, numeric
constant slots and bytes, and the number of constant pool string references.
These sizes exclude string payloads, metadata and unused capacity. The harness
checks expected methods before timing and compares sizes after each emission.

#### Native module mounts

Use `--benchmark_filter=BM_LpcCompiler/Compile/Native` to compare
[unaliased](../benchmarks/fixtures/native_unaliased.lpc) and
[aliased](../benchmarks/fixtures/native_aliased.lpc) global mounts. Both
start with the same registered module exporting 129 one-argument methods.
The default pair calls `echo000` in every function. The `Distinct` pair
references one different method per function, leaving at least one unused.

`native_methods` counts distinct references. `native_imports` counts the
methods imported into the class-owned module in slot 0. Preflight checks its
exported names and verifies that the aliased case binds the original module
in slot 1 with slot 0 empty. Inspection runs outside profiling because
`export_methods()` allocates a copy.

The import table contributes to retained heap, separate from emitted LPC
bytecode. Compare `retained_bytes` between paired rows for the net difference
in loaded footprint, including differences in mount slots and constants.
Compare `allocated_bytes` for temporary and persistent allocation traffic
and `find_object` for module resolution. Setup and registration are excluded.

#### Compiler heap and fabric profiles

Use the same Release build and fixtures as the speed benchmarks. The two
drivers write CSV to standard output and return a failure status on validation
errors. Discard incomplete output. CTest runs both drivers when available.

~~~bash
cmake --build build-release --target profile_fabric
./build-release/benchmarks/profile_fabric > build-release/fabric.csv
# Linux with GCC or Clang and AddressSanitizer allocator hooks
cmake --build build-release --target profile_heap
./build-release/benchmarks/profile_heap > build-release/heap.csv
~~~

Join rows from the same revision by `case,copies,mode,loads`. Each driver emits
108 rows. Fresh starts with only the required dependencies. For Inheritance,
the parent stays registered across all checkpoints, including the final
sweep. Native cases likewise keep the registered source module in the baseline.
Reused and Control first compile and unload the same program without sweeping.
Control skips the measured compile to show what sweeping the primed fabric
alone releases. Same and Changing use independent
sequences of 1, 10 and 100 compiles on one initially empty fabric. Changing
updates a fixed-width room name between compiles. Counts and allocation
totals span the sequence. Program size and the first two checkpoints describe
the last compile.

| Checkpoint | Live resources |
| --- | --- |
| Baseline | Source prepared, runtime prepared and any priming complete |
| `compiled` | Compiler and compiled class |
| `retained` | Class after compiler destruction |
| `unloaded` | Fabric after class release |
| `clean` | Fabric after one shared-string sweep |

Checkpoint suffixes `_bytes` and `_strings` are signed changes from baseline
in live heap bytes and interned string allocation bytes, respectively.
`baseline_strings` gives the absolute starting string bytes. A negative clean
delta can reflect priming strings reclaimed by the sweep. String bytes overlap
the heap and exclude table buckets, which can remain after sweeping.

- `profile_fabric` delegates to the normal runtime and counts calls to
  `make_shared_string`, `find_shared_string`, `file_search`, `file_open` and
  `find_object`. Interning requests include cache hits. Internal map probes
  do not call `find_shared_string`. Each row times one sweep in nanoseconds.
  Repeat the driver and compare medians for timing.
- `profile_heap` links the AddressSanitizer allocator runtime only into this
  executable. A startup test checks C allocation, resizing, C++ allocation
  and releases. The profiler counts successful allocation events, cumulative
  requested bytes and peak live bytes above baseline on the compiling thread,
  excluding the sweep. A resize counts its new size. The measurements exclude
  stack, allocator overhead and unobserved allocations such as direct memory
  mappings. They do not estimate process RSS. The exit leak scan defaults to
  off. Neither speed nor native sweep timings use this allocator.

### LPC arrays and mappings

~~~bash
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build-release --target run_bench
./build-release/benchmarks/run_bench --benchmark_filter='BM_Lpc(Array|Mapping)/' \
    --benchmark_min_time=0.1s --benchmark_repetitions=5 \
    --benchmark_out=build-release/containers.json --benchmark_out_format=json
~~~

The build and access cases call the runtime container APIs directly. Each iteration processes
all N entries in ascending order with 32-bit integer keys or indices and values.
Use `items_per_second` for entry throughput. The sizes include 128/129 and
32768/32769 to expose changes in mapping bucket index width and entry capacity.

- `Build` creates, fills and releases a sized array or an initially empty mapping.
  `BuildReserved` reserves mapping entry storage up front. Buckets still grow.
- `Read` sums existing values and `Update` overwrites them. Both reuse a populated
  container. Mapping `Miss` probes absent keys N through 2N − 1 without inserting.

On Linux with supported GCC or Clang sanitizer allocator hooks, run the heap
profile separately from timing.

~~~bash
cmake --build build-release --target profile_containers
./build-release/benchmarks/profile_containers > build-release/containers.csv
~~~

Each CSV row covers one build with a pre-existing runtime. Live bytes include
the managed container and its storage after filling. Peak bytes include temporary
storage during growth. Allocated bytes and allocation count are cumulative.
These metrics measure requested heap space and exclude allocator overhead and
process RSS. The profiler verifies contents and checks that live bytes return
to baseline on release.

#### Compiled LPC foreach

Run the VM cases alone with the following filter. The separate heap driver
has the same platform requirements as `profile_containers`.

~~~bash
./build-release/benchmarks/run_bench --benchmark_filter='BM_Lpc(Array|Mapping)/Foreach' \
    --benchmark_min_time=0.1s --benchmark_repetitions=5 \
    --benchmark_out=build-release/foreach.json --benchmark_out_format=json
cmake --build build-release --target profile_foreach
./build-release/benchmarks/profile_foreach > build-release/foreach.csv
~~~

Each case compiles an LPC function taking a prebuilt container as a `mixed`
argument. `ForeachValue` sums values with `foreach (int v in items) sum += v;`.
`ForeachIndexValue` (array) and `ForeachKeyValue` (mapping) use
`foreach (int k, int v in items) sum += k + v;`. Pair cases include the
extra addition. Compare the same loop form across containers.

One iteration includes the VM call, a full traversal, and checks of the sum
and stack balance. Compilation, input construction and one warmup call happen
before measurement. The CSV reports temporary heap usage during one warmed
call, including the VM's visited-key mapping for mapping traversal. The driver
checks that the call releases all additional heap storage.

### Bytecode

~~~bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build --target run_bench
./build/benchmarks/run_bench --benchmark_min_time=0.1s --benchmark_repetitions=5
./build/benchmarks/run_bench --benchmark_filter=BM_Dispatch --benchmark_min_time=0.1s
./build/benchmarks/run_bench --benchmark_filter=BM_StringLocalConcat --benchmark_min_time=0.1s --benchmark_repetitions=5
~~~

- `BM_ReturnOnly` measures the execution entry/return baseline.
- `BM_Dispatch` varies stream size, zero to three extended-argument prefixes,
  and starting offsets from a known 64-byte-aligned address. Zero-valued prefixes
  keep the workload identical while isolating decoding overhead; they are
  intentionally redundant and are not emitted by the compiler.
- `BM_IntegerAdd` measures constant loads and integer addition.
- `BM_LocalAccess` measures repeated local loads, stores, and stack pops.
- `BM_StringLocalConcat` and `BM_StringLocalConcatAccumulator` compare ordinary
    stack addition against the explicit string accumulator for the same local
    assignment: `result = left + right + ...`. Both vary assignment count, each
    operand's byte length, and chain length (2, 8, or 32 terms). Operands remain
    fixed-size shared strings; each completed temporary replaces the previous
    result local, so results do not grow across assignments. Timings include local
    loads, concatenation, local stores, temporary-string cleanup, and returning
    and popping the final result. Accumulator timings also include begin/finish
    instructions and copying the completed result into the stack buffer. Its
    capacity is reused within each execution, but not across executions.
    `concats/s` counts binary concatenations (assignments times terms minus one).
    Compare elapsed time or `concats/s`, not instruction throughput: the two paths
    execute different instruction counts. Both use the same tail-release shortcut.
- `BM_StringLocalConcatBuffer` and `BM_StringLocalConcatAccumulatorBuffer` repeat
    both modes with `use_local_string_buffer` enabled: string locals, including
    `left` and `right`, are stored as fabric-pooled `LpcBuffer`s via
    `F_STORE_LOCAL_BUFFER`. Each result store overwrites the unshared buffer in
    place and releases the completed temporary from the stack-buffer tail,
    instead of replacing a non-tail temporary local. With the accumulator, each
    assignment finishes with `F_STR_FINISH_LOCAL`, swapping the result into the
    local's buffer without copying it. The execution binds a
    `ManagedRuntime`, so buffers are recycled across executions.

Both string benchmarks parse identical LPC source and generate the complete
function through `LpcCompiler::generate_code(options)`, setting
`lpcvm::CodeGenerationOptions::use_string_accumulator` to `false` or `true`.
The accumulator option defaults to `true`, as does `use_local_string_buffer`.
They verify that the emitted bytecode uses the requested mode. Parsing and code
generation are outside the timed loop; only repeated VM execution is measured.
Assignments are unrolled, so the comparison does not include LPC loop overhead.
To save a Release comparison with interleaved repetitions:

~~~bash
./build/benchmarks/run_bench --benchmark_filter=BM_StringLocalConcat \
    --benchmark_min_time=0.05s --benchmark_repetitions=5 \
    --benchmark_enable_random_interleaving=true \
    --benchmark_out=build/string_concat_release.json --benchmark_out_format=json
~~~

Compare median CPU time for matching parameters, dividing by `assignments` for
time per assignment. Every assignment includes `terms - 1` binary concatenations.

Bytecode construction, constant-pool setup, and a validating stack warm-up are
outside the timed loop. Arithmetic, local-access, and string timings include
popping one returned value per execution so stack capacity can be reused. These
are repeated execution benchmarks, not cold-cache or isolated memory-bandwidth
measurements.

`items_per_second` counts decoded two-byte words, including extended-argument
prefixes. `logical_ops/s` excludes prefixes, and `bytes_per_second` reports
bytecode bytes traversed, not physical memory traffic.

### String assignment and release

~~~bash
./build/benchmarks/run_bench --benchmark_filter='BM_String(Assign|TempRelease)' \
    --benchmark_min_time=0.05s --benchmark_repetitions=5 \
    --benchmark_out=build/string_assignment_release.json --benchmark_out_format=json
~~~

`BM_StringAssign*` measures the runtime primitives used by string stores, without
bytecode dispatch or compilation. Payload sizes are 0, 16, 128, and 4096 bytes.
The cases correspond to the [assignment cost model](string-handling.md#svalue-variant-assignment-costs):

| Suffix | Timed work |
|--------|------------|
| `SharedRef`, `BufferRef` | Copy a reference and release the old destination; the old buffer has a sole owner. |
| `SharedToBuffer` | Replace a sole-owner buffer with a shared-string reference. |
| `TempInit`, `TempUpgrade` | Copy a temporary into a new buffer, replacing an empty slot or an older temporary. |
| `TempReuse`, `TempCow` | Copy into an existing sole-owner buffer or allocate another buffer while the old one is retained. |
| `BufferInternHit/Miss`, `TempInternHit/Miss` | Intern source bytes and replace a shared-string destination. |
| `TempCopy` | Copy a temporary into an older temporary slot with `assign_copy()`. |
| `TempMerge` | Merge two contiguous temporary descriptors with `concat_top_strings()`. |

Stores include popping the source expression; merging leaves the combined result
on the stack. Setup, validation, and fixture destruction are outside timing.
Each timed iteration processes 32 independent fixtures; **divide reported time
by 32** for time per operation, or compare `assignments/s` (`items_per_second`
also counts operations). Each fixture has its own fabric, so misses remain
misses, and upgrade/COW cases cannot turn into reuse on subsequent iterations.
Intern hits are prepopulated; misses insert into a table containing only the old
destination. New-buffer cases use a fresh pool, while `TempReuse` starts with
sufficient destination capacity. These are controlled small-table measurements,
not estimates of a large application's intern table or warmed buffer pool.

`BM_StringTempRelease` replaces a temporary with an integer, independently
varying released bytes, trailing bytes, and unrelated stack slots. Zero released
bytes exercises empty cleanup; zero trailing bytes exercises tail truncation;
nonzero values for both exercise byte movement and offset repair. It also batches
32 operations per iteration and validates the surviving temporary after cleanup.

### Macro expansion

~~~bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build --target run_bench
./build/benchmarks/run_bench --benchmark_min_time=0.1s --benchmark_repetitions=5
./build/benchmarks/run_bench --benchmark_filter=BM_ObjectMacroChain
~~~

The suite covers plain-text scanning, object-like macros, function arguments,
nested function invocations, object-macro chains, and recursion guards. Workloads
vary the number of input lines and, for nested expansion, the depth.

Source construction, macro definition parsing, and an exact-output validation
are outside the timed loop. Each iteration calls `LpcCompiler::preprocess` on
the same input with prepared definitions; timings include scanner and compiler
context setup, input copying, expansion, and output allocation and destruction.
No LPC parsing or code generation is performed. `items_per_second` counts input
lines (not recursive macro expansions), and `bytes_per_second` counts input bytes.
