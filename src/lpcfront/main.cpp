// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>
#include "config.hpp"
#include <argparse/argparse.hpp>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <spdlog/fmt/fmt.h>
#include "ast_node.hpp"
#include "const_pool.hpp"
#include "lpc_compiler.hpp"
#include "symbol_table.hpp"
#include "virtual_table.hpp"
#include "object_class.hpp"
#include "vm_svalue.hpp"

void write_vm_overheads();

static void ast_dump(const ASTNode* ast, bool newline, const SymbolTable* globals);

int main(int argc, char* argv[]) {
    int log_level = spdlog::level::warn;
    argparse::ArgumentParser program("lpcfront", VERSION);

    program.add_argument("source").default_value("").help("The source file to compile");
    program.add_argument("-E", "--preprocess").default_value(false).implicit_value(true).nargs(0)
        .help("Preprocess the source file only");
    program.add_argument("--vm-overheads").default_value(false).implicit_value(true).nargs(0)
        .help("Show LPCVM runtime overhead size");
    program.add_argument("-V", "--verbose").default_value(false).implicit_value(true).nargs(0)
        .action([&](const auto & /*unused*/) {
            if (log_level > spdlog::level::trace)
                log_level--;
        })
        .append() // -V: info, -VV: debug, -VVV: trace (debug/trace disabled in release builds)
        .help("increase verbosity of logging output");

    try {
        program.parse_args(argc, argv);
        spdlog::set_level(static_cast<spdlog::level::level_enum>(log_level));
        if (program.get<bool>("--vm-overheads")) {
            write_vm_overheads();
            return EXIT_SUCCESS;
        }
    } catch (const std::runtime_error& err) {
        std::cerr << err.what() << std::endl;
        std::cerr << program;
        return EXIT_FAILURE;
    }

    FILE* source_fp = nullptr;
    const std::string source_file = program.get<std::string>("source");
    if (source_file.empty()) {
        source_fp = stdin;
    }
    else {
        if (!std::filesystem::exists(source_file)) {
            std::cerr << "Source file does not exist: " << source_file << std::endl;
            return EXIT_FAILURE;
        }
        source_fp = std::fopen(source_file.c_str(), "rb");
        if (!source_fp) {
            std::cerr << "Failed to open source file: " << source_file << std::endl;
            return EXIT_FAILURE;
        }
    }

    int ret = EXIT_SUCCESS;
    LpcCompiler compiler(source_fp);
    compiler.set_filename(source_file);
    if (program.get<bool>("--preprocess")) {
        auto preprocessed = compiler.preprocess();
        if (preprocessed.empty()) {
            for (auto& msg : compiler.messages())
                std::cerr << msg.text << std::endl;
            ret = EXIT_FAILURE;
        }
        std::cout << preprocessed;
    } else {
        if (compiler.parse()) {
            if (compiler.get_ast()) {
                ast_dump(compiler.get_ast(), true, compiler.get_globals());
                std::cout << std::endl;
            }
        } else {
            for (auto& msg : compiler.messages())
                std::cerr << msg.text << std::endl;
            ret = EXIT_FAILURE;
        }
    }
    std::fclose(source_fp);
    return ret;
}

const char* no_sep = "";
const char* comma_sep = ",\n";

static void ast_dump(const ASTNode* ast, bool newline, const SymbolTable* globals) {
    static int indent_level = 0;
    const char* sep = no_sep;
    if (!ast)
        return;
    if (newline)
        std::cout << std::string(indent_level * 2, ' ');
    std::visit (overloaded {
        [&](const AST::Program& program) {
            std::cout << "AST::Program([";
            indent_level++; sep = "\n";
            for (auto& def : program.defs) {
                std::cout << sep;
                ast_dump(&def, true, globals);
                sep = comma_sep;
            }
            indent_level--;
            std::cout << "])";
        },
        [&](const AST::ResourceDecl& resource) {
            std::cout << "AST::ResourceDecl(alias = \"" << resource.entry->name << "\"";
            if (resource.entry->value)
                std::cout << ", slot = " << std::get<uint32_t>(*resource.entry->value);
            if (resource.path) {
                std::cout << ", path = ";
                ast_dump(resource.path.get(), false, globals);
            }
            std::cout << ")";
        },
        [&](const AST::Inheritance& inh) {
            std::cout << "AST::Inheritance(" << std::endl;
            indent_level++;
            if (inh.res_decl) {
                std::cout << std::string(indent_level * 2, ' ') << "resource = ";
                ast_dump(inh.res_decl.get(), false, globals);
            }
            indent_level--;
            std::cout << ")";
        },
        [&](const AST::FunctionDef& func) {
            std::cout << "AST::FunctionDef(" << std::endl;
            indent_level++;
            if (func.decl) {
                std::cout << std::string(indent_level * 2, ' ') << "decl = ";
                ast_dump(func.decl.get(), false, globals);
            }
            if (func.body) {
                std::cout << comma_sep << std::string(indent_level * 2, ' ') << "body = ";
                ast_dump(func.body.get(), false, globals);
            }
            indent_level--;
            std::cout << ")";
        },
        [&](const AST::FunctionDecl& func_decl) {
            std::cout << "AST::FunctionDecl(" << std::endl;
            indent_level++;
            if (func_decl.entry) {
                std::cout << std::string(indent_level * 2, ' ') << "name = \"" << func_decl.entry->name << "\"";
            }
            if (func_decl.param_list) {
                std::cout << comma_sep << std::string(indent_level * 2, ' ') << "param_list = ";
                ast_dump(func_decl.param_list.get(), false, globals);
            }
            indent_level--;
            std::cout << ")";
        },
        [&](const AST::ParameterList& param_list) {
            std::cout << "AST::ParameterList([";
            indent_level++; sep = "\n";
            for (auto& param : param_list.parameters) {
                std::cout << sep;
                //ast_dump(&param, true, globals);
                std::cout << std::string(indent_level * 2, ' ') << "data_type = " << static_cast<int>(param->signature.b.data_type);
                sep = comma_sep;
            }
            indent_level--;
            std::cout << "])";
        },
        [&](const AST::Block& block) {
            std::cout << "AST::Block(" << std::endl;
            indent_level++;
            std::cout << std::string(indent_level * 2, ' ') << "num_locals = " << block.num_locals;
            if (block.stmts) {
                std::cout << comma_sep << std::string(indent_level * 2, ' ') << "stmts = [";
                indent_level++; sep = "\n";
                auto& stmts = std::get<AST::List>(block.stmts->node).elts;
                for (auto& stmt : stmts) {
                    std::cout << sep;
                    ast_dump(&stmt, true, globals);
                    sep = comma_sep;
                }
                indent_level--;
                std::cout << "]";
            }
            indent_level--;
            std::cout << ")";
        },
        [&](const AST::PreTestedLoop& pre_tested_loop) {
            std::cout << "AST::PreTestedLoop(" << std::endl;
            indent_level++;
            if (pre_tested_loop.condition) {
                std::cout << std::string(indent_level * 2, ' ') << "condition = ";
                ast_dump(pre_tested_loop.condition.get(), false, globals);
            }
            if (pre_tested_loop.step) {
                std::cout << comma_sep << std::string(indent_level * 2, ' ') << "step = ";
                ast_dump(pre_tested_loop.step.get(), false, globals);
            }
            if (pre_tested_loop.body) {
                std::cout << comma_sep << std::string(indent_level * 2, ' ') << "body = ";
                ast_dump(pre_tested_loop.body.get(), false, globals);
            }
            indent_level--;
            std::cout << ")";
        },
        [&](const AST::PostTestedLoop& post_tested_loop) {
            std::cout << "AST::PostTestedLoop(" << std::endl;
            indent_level++;
            if (post_tested_loop.body) {
                std::cout << std::string(indent_level * 2, ' ') << "body = ";
                ast_dump(post_tested_loop.body.get(), false, globals);
            }
            if (post_tested_loop.condition) {
                std::cout << comma_sep << std::string(indent_level * 2, ' ') << "condition = ";
                ast_dump(post_tested_loop.condition.get(), false, globals);
            }
            indent_level--;
            std::cout << ")";
        },
        [&](const AST::Switch& switch_stmt) {
            std::cout << "AST::Switch(" << std::endl;
            indent_level++;
            std::cout << std::string(indent_level * 2, ' ') << "condition = ";
            ast_dump(switch_stmt.condition.get(), false, globals);
            std::cout << comma_sep << std::string(indent_level * 2, ' ') << "body = ";
            ast_dump(switch_stmt.body.get(), false, globals);
            indent_level--;
            std::cout << ")";
        },
        [&](const AST::SwitchLabel& label) {
            std::cout << "AST::SwitchLabel(" << std::endl;
            indent_level++;
            std::cout << std::string(indent_level * 2, ' ') << "value = ";
            if (label.value)
                ast_dump(label.value.get(), false, globals);
            else
                std::cout << "default";
            std::cout << comma_sep << std::string(indent_level * 2, ' ') << "statement = ";
            ast_dump(label.statement.get(), false, globals);
            indent_level--;
            std::cout << ")";
        },
        [&](const AST::Break&) {
            std::cout << "AST::Break()";
        },
        [&](const AST::StringLiteral& literal) {
            std::cout << "AST::StringLiteral(index = " << literal.idx << ")";
        },
        [&](const AST::Return& ret_stmt) {
            std::cout << "AST::Return(";
            if (ret_stmt.expr) {
                ast_dump(ret_stmt.expr.get(), false, globals);
            }
            std::cout << ")";
        },
        [&](const AST::ArrayLiteral& array) {
            std::cout << "AST::ArrayLiteral(" << std::endl;
            for (const auto& element : array.elts)
                ast_dump(&element, false, globals);
            std::cout << ")";
        },
        [&](const AST::ArrayComprehension& array) {
            std::cout << "AST::ArrayComprehension(";
            if (array.clause->targets.key)
                std::cout << "key_target = \"" << array.clause->targets.key->name << "\", ";
            std::cout << "target = \"" << array.clause->targets.value->name << "\", value = ";
            ast_dump(array.clause->value.get(), false, globals);
            std::cout << ", collection = ";
            ast_dump(array.clause->collection.get(), false, globals);
            if (!std::holds_alternative<std::monostate>(array.clause->condition->node)) {
                std::cout << ", condition = ";
                ast_dump(array.clause->condition.get(), false, globals);
            }
            std::cout << ")";
        },
        [&](const AST::MappingComprehension& mapping) {
            std::cout << "AST::MappingComprehension(";
            if (mapping.clause->targets.key)
                std::cout << "key_target = \"" << mapping.clause->targets.key->name << "\", ";
            std::cout << "target = \"" << mapping.clause->targets.value->name << "\", key = ";
            ast_dump(mapping.clause->key.get(), false, globals);
            std::cout << ", value = ";
            ast_dump(mapping.clause->value.get(), false, globals);
            std::cout << ", collection = ";
            ast_dump(mapping.clause->collection.get(), false, globals);
            if (!std::holds_alternative<std::monostate>(mapping.clause->condition->node)) {
                std::cout << ", condition = ";
                ast_dump(mapping.clause->condition.get(), false, globals);
            }
            std::cout << ")";
        },
        [&](const AST::Index& index) {
            std::cout << "AST::Index(" << std::endl;
            ast_dump(index.container.get(), false, globals);
            ast_dump(index.index.get(), false, globals);
            std::cout << ")";
        },
        [&](const AST::Assign& assign) {
            std::cout << "AST::Assign(" << std::endl;
            indent_level++;
            std::cout << std::string(indent_level * 2, ' ') << "lhs = ";
            ast_dump(assign.lhs.get(), false, globals);
            std::cout << comma_sep << std::string(indent_level * 2, ' ') << "rhs = ";
            ast_dump(assign.rhs.get(), false, globals);
            indent_level--;
            std::cout << ")";
        },
        [&](const AST::BinaryOp& bin_op) {
            std::cout << "AST::BinaryOp(" << std::endl;
            indent_level++;
            std::cout << std::string(indent_level * 2, ' ') << "oparg = " << bin_op.arg << std::endl;
            std::cout << std::string(indent_level * 2, ' ') << "lhs = ";
            ast_dump(bin_op.lhs.get(), false, globals);
            std::cout << comma_sep << std::string(indent_level * 2, ' ') << "rhs = ";
            ast_dump(bin_op.rhs.get(), false, globals);
            indent_level--;
            std::cout << ")";
        },
        [&](const AST::NumericConst& constant) {
            std::cout << "AST::NumericConst(";
            std::cout << "variant = " << constant.value.index() << ", ";
            std::cout << "value = ";
            std::visit( overloaded {
                [&](auto& value) { std::cout << value; }
            }, constant.value);
            std::cout << ", index = " << constant.index;
            std::cout << ")";
        },
        [&](const AST::FunctionCall& func_call) {
            std::cout << "AST::FunctionCall(" << std::endl;
            indent_level++;
            std::cout << std::string(indent_level * 2, ' ') << "name = \"" << func_call.entry->name << "\"";
            indent_level--;
            std::cout << ")";
        },
        [&](const AST::Variable& var) {
            std::cout << "AST::Variable(";
            std::cout << "name = \"" << var.entry->name << "\", ";
            std::cout << "is_local = " << var.entry->signature.b.is_local << ", ";
            std::cout << "index = " << std::get<uint32_t>(*var.entry->value);
            std::cout << ")";
        },
        [&](const AST::Self& self_node) {
            std::cout << "AST::Self()";
        },
        [&](auto& node) {
            std::cout << "<NotImplemented: " << ast->node.index() << ">";
        }
    }, ast->node);
}
