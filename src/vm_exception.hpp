// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#pragma once

#include <cstddef>
#include <exception>
#include <string>
#include <type_traits>
#include <spdlog/fmt/fmt.h>
#include "lpc_types.hpp"
#include "object_class.hpp"

namespace lpcvm {

// Shared by all decorated exceptions, regardless of the underlying C++ type.
class ExceptionContext {
public:
    virtual ~ExceptionContext() = default;
    virtual const ObjectRef& party() const noexcept = 0;
    virtual ObjectClass::SourceLocation source_location() const noexcept = 0;
};

template <typename E>
class Exception : public E, public ExceptionContext {
    static_assert(std::is_base_of_v<std::exception, E>,
        "lpcvm::Exception requires a standard exception type");

public:
    Exception(const E& exception, const ObjectClass* prog, const uint8_t* pc,
        const ObjectRef& party = {})
        : Exception(exception, prog ? prog->lookup_source_location(pc) : std::nullopt, party) {}

    const std::string& source_file() const noexcept { return source_file_; }
    const std::string& func_name() const noexcept { return func_name_; }
    int lineno() const noexcept { return lineno_; }
    int column() const noexcept { return column_; }
    const ObjectRef& party() const noexcept override { return party_; }
    ObjectClass::SourceLocation source_location() const noexcept override {
        return {source_file_, func_name_, lineno_, column_};
    }

    const char* what() const noexcept override { return message_.c_str(); }

private:
    Exception(const E& exception, const std::optional<ObjectClass::SourceLocation>& location,
        const ObjectRef& party)
        : E(exception), party_(party) {
        if (!location) {
            source_file_ = "<unknown-file>";
            func_name_ = "";
            lineno_ = 0; // a valid line number is 1-based
            column_ = 0; // a valid column is 1-based
            message_ = exception.what();
            return;
        }
        source_file_ = location->file_name;
        func_name_ = location->func_name;
        lineno_ = location->lineno;
        column_ = location->column;
        // format in GNU standard layout: "file:line:column: In function `func': message"
        message_ = fmt::format("{}:{}:{}: {}", source_file_, lineno_, column_,
            func_name_.empty() ? exception.what() : "In function `" + func_name_ + "()': " + exception.what());
    }

    std::string source_file_;
    std::string func_name_;
    int lineno_;
    int column_;
    std::string message_;
    ObjectRef party_; // Retain the raising object while the exception is alive.
};

} // namespace lpcvm
