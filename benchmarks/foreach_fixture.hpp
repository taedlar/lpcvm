// SPDX-License-Identifier: MIT
#pragma once

#include "container_fixtures.hpp"
#include "lpc_compiler.hpp"
#include "object_class.hpp"
#include "vm_executor.hpp"

namespace container_bench {

template<class Ref, bool pairs>
class Foreach {
    std::shared_ptr<ManagedRuntime> runtime = std::make_shared<ManagedRuntime>();
    Ref input;
    std::shared_ptr<ObjectClass> program;
    lpcvm::Execution code{runtime};
    lpcvm::ReturnStack control;
    lpcvm::DataStack stack;
    int64_t expected;

public:
    explicit Foreach(int32_t n)
        : input(build<Ref, true>(*runtime, n)),
          expected(int64_t{n} * (n - 1) / 2 * (pairs ? 2 : 1)) {
        LpcCompiler compiler;
        const char* source = pairs ? R"(
            int run(mixed items) {
                int sum = 0;
                foreach (int k, int v in items) sum += k + v;
                return sum;
            }
        )" : R"(
            int run(mixed items) {
                int sum = 0;
                foreach (int v in items) sum += v;
                return sum;
            }
        )";
        if (!compiler.parse(source))
            throw std::runtime_error("Cannot parse foreach benchmark");
        program = compiler.generate_code();
        if (!program || !program->lookup_method("run", &code))
            throw std::runtime_error("Cannot compile foreach benchmark");
        run(); // Validate the bytecode and warm the VM stacks before measurement.
    }

    void run() {
        stack.push(input);
        if (code.execute(control, stack, 1) != 1 || stack.size() != 1 || !control.empty())
            throw std::runtime_error("Unbalanced foreach execution");
        // Array indices can promote the sum to an unsigned integer.
        const bool correct = std::visit([&](const auto& value) {
            if constexpr (std::is_integral_v<std::decay_t<decltype(value)>>)
                return std::cmp_equal(value, expected);
            return false;
        }, stack.top());
        stack.pop();
        if (!correct)
            throw std::runtime_error("Incorrect foreach sum");
    }
};

} // namespace container_bench
