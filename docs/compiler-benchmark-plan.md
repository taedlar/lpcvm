# LPC compiler benchmark plan

The primary comparison is the cost of turning one in-memory LPC source into a
usable `ObjectClass` with default code generation options. Track the cost of
keeping that class and the cost left in a long-lived fabric after unloading it.
Exclude VM execution, object instantiation and command-line startup.

## Workloads

Generate deterministic sources before measurement. Record source bytes, function
count and workload parameters alongside each result. Start with 1, 16 and 128
functions of fixed complexity and validate each scale against compiler limits.

| Case | What varies | Question |
| --- | --- | --- |
| Mixed program | Functions with locals, arithmetic, branches, loops and calls | How does ordinary compile cost scale? |
| Macro heavy | Repeated expansions versus equivalent expanded code | How much work does preprocessing add? |
| String literals | Identical versus unique equal-length literals at the same sites | How much does interning save? |
| Includes | Fixed local headers versus equivalent inline declarations | How many fabric searches and opens does compilation require? |

Use a trivial single-function program to expose fixed costs. Start with mixed
and string cases. Add macros and includes once the measurement harness is stable.
Keep include paths and file contents fixed, record header bytes separately and
label filesystem results as warm OS cache. Treat the inline comparison as a
whole-workload difference since it also changes preprocessing.

Run each case with a **fresh fabric** per compile and a **reused fabric**
primed once with the same input. Release the priming compiler and class without
sweeping. Use a new compiler each iteration in both modes. Fresh refers to
`ManagedRuntime` state only. Use independent fixtures for validation, timing and
instrumentation so one pass cannot prime another.

## Measurements

### Speed

Extend `benchmarks/run_bench` with a `BM_LpcCompiler` family. Time from compiler
construction and `use_fabric()` through successful `parse(source)` and
`generate_code()`. Exclude fabric creation, source preparation, verification,
compiler and class destruction, and sweeping. Report wall and CPU time per
compile and input bytes per second. Use wall time for throughput and count
only top-level source bytes.

Add diagnostic timings for `preprocess(source)`, `parse(source)` and
`generate_code()` separately. Prepare a fresh parsed compiler outside the
code generation timer for every sample. Parsing already includes preprocessing,
so these timings overlap and must not be summed. Keep the existing macro
expansion microbenchmarks for focused investigations.

### Memory consumption

Use a separate profiling run with the same fixtures and lifetime boundaries.
On Linux, start with a heap allocation trace covering C and C++ allocations
and frees, including reallocations. Mark measurement boundaries in the trace.
Report peak live heap bytes above the pre-compile baseline, total bytes
allocated during compilation, allocation count and live-byte deltas at the
checkpoints below. Verify the profiler on a known allocation and release
before using the results. If only process peak RSS is available, report it
separately in a fresh process per case with a setup-only control. RSS includes
startup and allocator effects and cannot isolate compiler heap usage.

### Compiled code size

Add a read-only `ObjectClass::bytecode_size()` accessor for `bytecode_.size()`
and test it against a known emitted program. Report bytecode bytes per program,
per function and per input byte. Separately record `ConstPool::slot_count()`,
numeric slot bytes and `string_count()`. Keep shared string storage in the
fabric measurements. Bytecode length excludes vector spare capacity, constant
storage, debug maps and method metadata. The retained heap measurement captures
the broader cost of keeping the compiled class alive.

### Fabric overhead

Use a counting `ManagedRuntime` subclass in the instrumentation pass. Delegate
to the real implementation and count string creation requests, string lookups,
file searches, opens and object lookups per compile. Count requests separately
from new allocations. Measure sweep duration separately from compile time.

Record live heap and `shared_string_allocation_size()` at these checkpoints,
reporting deltas from the first reading.

| Checkpoint | State | Interpretation |
| --- | --- | --- |
| A | Fabric prepared, source ready | Baseline |
| B | Compilation complete | Compiler and class live |
| C | Compiler destroyed, class retained | Cost while the program is loaded |
| D | Class released, before sweep | Residual cost without maintenance |
| E | After `sweep_shared_strings()` | Residual cost after maintenance |

Record the sweep's returned byte count and check it equals D minus E for
shared strings. The string metric excludes table buckets and allocator
overhead and overlaps heap usage. Never add it to heap totals. A reused
fabric may sweep priming strings, so E minus A can be negative. Run a matching
primed, no-compile control to interpret that delta.

For sustained use, compile and release 100 programs on one fabric with either
identical or changing equal-length literals. Sample after 1, 10 and 100
compiles, then sweep. Compare growth before and after maintenance and flag
unexplained retention for investigation.

## Rollout and acceptance

1. Add deterministic fixtures, bytecode length access and timing cases to
   `benchmarks/CMakeLists.txt`. Validate expected methods, successful compilation,
   clean diagnostics, nonempty code and stable sizes across repeated runs.
   Fail erroneous cases with `SkipWithError` and reject incomplete reports.
2. Add untimed size and fabric measurements, the repeated-load experiment and
   the isolated memory profiling driver. Join reports by case, scale, fabric
   mode and revision. Check that instrumentation preserves output sizes.
3. Document commands in `docs/development.md` and capture a baseline. Follow
   the existing Release build workflow with `BUILD_TESTING=ON`. Proposed run
   after implementation follows.

   ```sh
   cmake --build build --target run_bench
   ./build/benchmarks/run_bench --benchmark_filter=BM_LpcCompiler \
     --benchmark_min_time=0.1s --benchmark_repetitions=7 \
     --benchmark_out=build/lpc_compiler.json --benchmark_out_format=json
   ```

Compare base and candidate revisions on the same idle machine with identical
fixtures, compiler flags, allocator and profiler settings. Record commit, CPU,
OS and toolchain. Report median and interquartile range across repetitions,
absolute differences and percentage changes for nonzero baselines. Review
deterministic size and count changes directly. Establish timing and memory
noise across repeated baseline runs before setting CI thresholds.
