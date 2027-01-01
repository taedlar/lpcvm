// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

#include "config.hpp"
#include "fabric_apply.hpp"
#include "const_pool.hpp"
#include "lpc_compiler.hpp"
#include "lpc_parser.hpp"
#include "lpc_lexer.hpp"
#include "native_module.hpp"
#include "preprocessor.hpp"
#include "object_class.hpp"
#include <algorithm>
#include <cstdio>
#include <limits>
#include <stdexcept>

struct LpcCompiler::internal_s {
    LpcCompiler::Context ctx;
    yyscan_t ppscanner{nullptr}; // preprocessor scanner handle
    yyscan_t scanner{nullptr}; // LPC lexical scanner handle
    yy::LpcParser* parser{nullptr}; // LPC parser instance
};

LpcCompiler::LpcCompiler(FILE* source_file)
    : source_file_(source_file), filename_("<unknown>"), impl_(nullptr)
{
    if (source_file_) {
        impl_ = new internal_s;
        pplex_init_extra(&impl_->ctx, &impl_->ppscanner); // create preprocessor scanner
        impl_->ctx.ppscanner = impl_->ppscanner;
        pprestart(source_file_, impl_->ppscanner); // the preprocessor reads the source file
        yylex_init_extra(&impl_->ctx, &impl_->scanner); // create lexial scanner
        yyrestart(nullptr, impl_->scanner); // the lexer reads from the preprocessor via YY_INPUT
        impl_->parser = new yy::LpcParser{impl_->scanner}; // create parser with the scanner
    }
    else {
        messages_.push_back({-1, -1, "No source file provided"});
    }
}

LpcCompiler::~LpcCompiler() {
    if (impl_) {
        if (impl_->ppscanner)
            pplex_destroy(impl_->ppscanner); // destroy the preprocessor scanner
        if (impl_->scanner)
            yylex_destroy(impl_->scanner); // destroy the lexical scanner
        if (impl_->parser)
            delete impl_->parser; // destroy the parser instance
        delete impl_;
    }
}

void LpcCompiler::use_fabric(std::shared_ptr<FabricType> sb) {
    if (sb == fabric_)
        return;
    if (impl_)
        impl_->ctx.consts.reset();
    consts_.reset();
    fabric_ = std::move(sb);
    if (impl_)
        impl_->ctx.fabric = fabric_;
    parsed_source_file_ = ConstPool::INVALID_INDEX;
    ast_.reset();
    globals_.reset();
}

void LpcCompiler::use_predefines(std::shared_ptr<SymbolTable> predefines) {
    predefines_ = std::move(predefines);
    if (predefines_ && impl_) {
        impl_->ctx.defines = predefines_;
        impl_->ctx.defines->new_subscope(SymbolTable::ScopeType::PREPROCESSOR, 0);
    }
}

void LpcCompiler::use_include_directories(std::vector<PathType> directories) {
    include_directories_ = std::move(directories);
}

bool LpcCompiler::init() {
    if (!impl_)
        return false;
    messages_.clear();
    if (!fabric_)
        fabric_ = std::make_shared<FabricType>();
    impl_->ctx.fabric = fabric_;
    impl_->ctx.include_directories = include_directories_;
    impl_->ctx.active_includes.clear();
    impl_->ctx.source_path = filename_ == "<unknown>" ? "" : filename_;
    consts_ = std::make_shared<ConstTable>(*fabric_);
    impl_->ctx.consts = consts_;
    if (!impl_->ctx.defines)
        impl_->ctx.defines = std::make_shared<SymbolTable>(SymbolTable::ScopeType::PREPROCESSOR, 0, nullptr);
    globals_ = std::make_shared<SymbolTable>(SymbolTable::ScopeType::GLOBAL, 0, nullptr);
    impl_->ctx.location.initialize(&filename_);
    impl_->ctx.pp_location.initialize(&filename_);
    impl_->ctx.pp_eof = false;
    impl_->ctx.current_scope = globals_;
    impl_->ctx.switch_depth = 0;
    impl_->ctx.next_mount = 1;
    impl_->ctx.next_inheriting = 0;
    impl_->ctx.next_local_mount = 0;
    impl_->ctx.max_local_mounts = 0;
    impl_->ctx.initializer_mounts = 0;
    num_mounts_ = 1;
    initializer_mounts_ = 0;
    impl_->ctx.current_file = ConstPool::INVALID_INDEX;
    if (!filename_.empty() && filename_ != "<unknown>") {
        impl_->ctx.current_file = consts_->find_or_add(filename_); // make an interned copy of current filename
    }
    parsed_source_file_ = impl_->ctx.current_file; // preserve identity before #line/include processing
    ast_.reset();
    return true;
}

extern int preprocessor_feed (char* buf, int max_len, YY_EXTRA_TYPE lpcc);

std::string LpcCompiler::preprocess() noexcept {
    std::string result;
    try {
        if (!init())
            return result;
        char buffer[4096];
        int read;
        while ((read = preprocessor_feed(buffer, sizeof(buffer), &impl_->ctx)) > 0) {
            result.append(buffer, read);
        }
    }
    catch (const yy::LpcParser::syntax_error& e) {
        const auto& pos = e.location.begin;
        auto text = fmt::format("{}:{}:{}: {}", pos.filename ? *pos.filename : filename_, pos.line, pos.column, e.what());
        SPDLOG_DEBUG("preprocessing failed: {}", text);
        messages_.push_back({pos.line, pos.column, std::move(text)});
        return "";
    }
    catch (const std::exception& e) {
        SPDLOG_DEBUG("preprocessing failed: {}", e.what());
        messages_.push_back({-1, -1, e.what()});
        return "";
    }
    return result;
}

std::string LpcCompiler::preprocess(const std::string& source) noexcept {
    std::string result;
    auto saved_impl = impl_;
    struct internal_s tmp;
    try {
        if (!fabric_)
            fabric_ = std::make_shared<FabricType>();
        tmp.ctx.fabric = fabric_;
        if (predefines_) {
            tmp.ctx.defines = predefines_;
            tmp.ctx.defines->new_subscope(SymbolTable::ScopeType::PREPROCESSOR, 0);
        }
        else
            tmp.ctx.defines = std::make_shared<SymbolTable>(SymbolTable::ScopeType::PREPROCESSOR, 0, nullptr);
        pplex_init_extra(&tmp.ctx, &tmp.ppscanner); // create preprocessor scanner
        tmp.ctx.ppscanner = tmp.ppscanner;
        pp_scan_bytes(source.data(), source.size(), tmp.ppscanner); // feed the source string to the preprocessor
        impl_ = &tmp;
        result = preprocess();
    }
    catch (const std::exception& e) {
        SPDLOG_DEBUG("preprocessing failed: {}", e.what());
        messages_.push_back({-1, -1, e.what()});
    }
    if (tmp.ppscanner)
        pplex_destroy(tmp.ppscanner);
    impl_ = saved_impl;
    return result;
}

bool LpcCompiler::parse() noexcept {
    bool result = false;
    try {
        if (!init())
            return false;
        impl_->parser->parse();
        ast_ = impl_->ctx.root;
        num_mounts_ = impl_->ctx.next_mount;
        initializer_mounts_ = impl_->ctx.initializer_mounts;
        SPDLOG_DEBUG("parsing succeeded: consts={}, global_scope={}", consts_->size(), globals_->size());
        messages_.push_back({-1, -1, "parsing succeeded"});
        result = true;
    }
    catch (const yy::parse_error& e) {
        // Handle parsing errors
        if (e.filename.empty()) {
            SPDLOG_DEBUG("parsing error at line {}, column {}: {}", e.lineno, e.column, e.what());
            messages_.push_back({e.lineno, e.column, e.what()});
        } else {
            auto text = fmt::format("{}:{}:{}: {}", e.filename, e.lineno, e.column, e.what());
            SPDLOG_DEBUG("parsing error: {}", text);
            messages_.push_back({e.lineno, e.column, std::move(text)});
        }
    }
    catch (const std::exception& e) {
        // Handle other exceptions
        SPDLOG_DEBUG("parse failed: {}", e.what());
        messages_.push_back({-1, -1, e.what()});
    }
    return result;
}

/**
 * @brief Parses the given source code string.
 *
 * @param source The source code to parse.
 * @return true if parsing succeeded, false otherwise.
 */
bool LpcCompiler::parse (const std::string& source) noexcept {
    bool result = false;
    auto saved_impl = impl_;
    struct internal_s tmp;
    try {
        if (!fabric_)
            fabric_ = std::make_shared<FabricType>();
        tmp.ctx.fabric = fabric_;
        if (predefines_) {
            tmp.ctx.defines = predefines_;
            tmp.ctx.defines->new_subscope(SymbolTable::ScopeType::PREPROCESSOR, 0);
        }
        else
            tmp.ctx.defines = std::make_shared<SymbolTable>(SymbolTable::ScopeType::PREPROCESSOR, 0, nullptr);
        pplex_init_extra(&tmp.ctx, &tmp.ppscanner); // create preprocessor scanner
        tmp.ctx.ppscanner = tmp.ppscanner;
        pp_scan_bytes(source.data(), source.size(), tmp.ppscanner); // preprocessor reads the string
        yylex_init_extra(&tmp.ctx, &tmp.scanner); // create lexial scanner
        yyrestart(nullptr, tmp.scanner); // the lexer reads from the preprocessor via YY_INPUT
        yy::LpcParser parser{tmp.scanner};
        tmp.parser = &parser; // use local parser instance (unwinding safe)
        impl_ = &tmp;
        result = parse(); // route the parsing through the main parse function
    }
    catch (const std::exception& e) {
        SPDLOG_ERROR("parse failed: {}", e.what());
        messages_.push_back({-1, -1, e.what()});
    }
    if (tmp.ppscanner)
        pplex_destroy(tmp.ppscanner);
    if (tmp.scanner)
        yylex_destroy(tmp.scanner); // ensure the lexical scanner is destroyed even if an exception occurs
    impl_ = saved_impl; // restore the original impl_ to avoid dangling pointer
    return result;
}

std::shared_ptr<ObjectClass> LpcCompiler::generate_code(lpcvm::CodeGenerationOptions options) noexcept {
    // the AST must contain a valid program node
    if (!ast_ || std::holds_alternative<AST::Program>(ast_->node) == false) {
        messages_.push_back({-1, -1, "No valid AST available"});
        return nullptr;
    }
    AST::Program& prog_node = std::get<AST::Program>(ast_->node);

    std::shared_ptr<ObjectClass> prog; // the object representing the compiled program
    try {
        std::vector<const ASTNode*> initializers;
        const auto collect_initializers = [&](const auto& visit, const ASTNode& node) -> void {
            if (const auto* binary = std::get_if<AST::BinaryOp>(&node.node);
                binary && binary->arg == oparg::COMMA) {
                visit(visit, *binary->lhs);
                visit(visit, *binary->rhs);
            } else if (const auto* assign = std::get_if<AST::Assign>(&node.node)) {
                const auto* variable = assign->lhs ? std::get_if<AST::Variable>(&assign->lhs->node) : nullptr;
                if (variable && !variable->entry->signature.b.is_local)
                    initializers.push_back(&node);
            }
        };
        for (const auto& elt : prog_node.defs)
            collect_initializers(collect_initializers, elt);

        const auto create_symbol = globals_->lookup("create");
        if (!initializers.empty()) {
            if (create_symbol && !create_symbol->signature.b.is_function)
                throw std::runtime_error("Global variable conflicts with implicit create method");
            consts_->find_or_add(std::string_view("create"));
            consts_->find_or_add(VirtualTable::initializer_name);
        }
        const auto num_inherits = std::count_if(prog_node.defs.begin(), prog_node.defs.end(),
            [](const auto& def) { return std::holds_alternative<AST::Inheritance>(def.node); });
        if (static_cast<std::size_t>(num_inherits) >
            static_cast<std::size_t>(
                std::numeric_limits<decltype(VirtualTable::Binding::inheriting)>::max()) + 1)
            throw std::length_error("Too many direct inheritances");
        std::size_t num_global_vars = 0;
        std::size_t num_functions = 0;
        for (const auto& [key, entry] : globals_->symbols()) {
            if (entry->signature.b.is_function) {
                if (entry->signature.b.is_const)
                    ++num_functions;
            } else if (entry->signature.b.data_type != T_RESOURCE &&
                       entry->signature.b.data_type != T_INHERITANCE) {
                num_global_vars = std::max(num_global_vars,
                    static_cast<std::size_t>(std::get<uint32_t>(*entry->value)) + 1);
            }
        }
        prog = std::make_shared<ObjectClass>(num_global_vars, consts_.get(), globals_.get(),
                                             num_functions, !initializers.empty());
        prog->source_file_ = parsed_source_file_;
        prog->global_mounts_.resize(num_mounts_);

        // Collect global resources before emitting functions, regardless of declaration order.
        std::vector<std::string> unaliased_mounts;
        lpcvm::SharedPtr<NativeModule> implicit_mount;
        for(auto& elt: prog_node.defs) {
            std::visit (overloaded {
                [&](AST::Inheritance& inh) {
                    if (inh.inheriting_slot != prog->num_inherits())
                        throw std::runtime_error("Inheritance slot out of order");
                    const auto* resource = std::get_if<AST::ResourceDecl>(&inh.res_decl->node);
                    std::string path;
                    std::function<void(const ASTNode&)> append_path = [&](const ASTNode& node) {
                        if (const auto* literal = std::get_if<AST::StringLiteral>(&node.node))
                            path.append(prog->const_pool_->fetch_string(literal->idx)->view());
                        else if (const auto* binary = std::get_if<AST::BinaryOp>(&node.node);
                                 binary && binary->arg == oparg::ADD) {
                            append_path(*binary->lhs);
                            append_path(*binary->rhs);
                        } else
                            throw std::runtime_error("Inheritance requires a compile-time string path");
                    };
                    append_path(resource ? *resource->path : *inh.res_decl);
                    prog->inherit_from(fabric_->resolve_inheritance(path), inh.signature);
                },
                [&](AST::Mount& mount) {
                    for (const auto& declaration : std::get<AST::List>(mount.res_decl->node).elts) {
                        const auto* resource = std::get_if<AST::ResourceDecl>(&declaration.node);
                        if (!std::holds_alternative<std::monostate>(mount.body->node) ||
                            !std::holds_alternative<std::monostate>(mount.else_body->node))
                            throw std::runtime_error("Global native mounts do not support a body or else clause");
                        const auto& literal = std::get<AST::StringLiteral>(
                            resource ? resource->path->node : declaration.node);
                        LpcStringRef resolved;
                        if (lpcvm::apply_resource_mount(*fabric_, resolved,
                                prog->const_pool_->fetch_string(literal.idx)->view(),
                                prog->source_file(), {}) != LPCVM_APPLY_SUCCESS)
                            throw std::runtime_error("Global resource mount denied");
                        const auto name = resolved->view();
                        const auto object = fabric_->find_object(name).lock();
                        if (resource && !name.empty() && (!object || dynamic_cast<LpcObject*>(&**object))) {
                            prog->global_mounts_.at(std::get<uint32_t>(*resource->entry->value)) = resolved;
                            continue;
                        }
                        if (!object)
                            throw std::runtime_error("Global native module not found: " + std::string(name));
                        if (!dynamic_cast<NativeModule*>(&**object))
                            throw std::runtime_error("Global resource is not a native module: " + std::string(name));
                        if (resource) {
                            prog->global_mounts_.at(std::get<uint32_t>(*resource->entry->value)) = *object;
                        } else {
                            unaliased_mounts.emplace_back(name);
                            if (!implicit_mount) {
                                implicit_mount = lpcvm::create_shared<NativeModule>(fabric_);
                                prog->global_mounts_[0] = lpcvm::ObjectRef(implicit_mount);
                            }
                        }
                    }
                },
                [&](auto&) { /* ignore other node types */ }
            }, elt.node);
        }
        std::set<std::string> imported_methods;
        const auto import_method = [&](ConstPool::IndexType index) {
            const auto name = prog->const_pool_->fetch_string(index)->view();
            if (imported_methods.count(std::string(name)))
                return;
            bool found = false;
            for (const auto& resource_name : unaliased_mounts) {
                const auto object = fabric_->find_object(resource_name).lock();
                auto* module = object ? dynamic_cast<NativeModule*>(&**object) : nullptr;
                if (!module)
                    throw std::runtime_error("Global native module unavailable: " + resource_name);
                const auto exported = module->export_methods();
                if (std::any_of(exported.begin(), exported.end(), [name](const auto& method) {
                        return method.name->view() == name;
                    })) {
                    // A second matching resource triggers the duplicate-name diagnostic.
                    implicit_mount->import_method(object->dynamic_pointer_cast<NativeModule>(), name);
                    found = true;
                }
            }
            if (!found)
                throw std::runtime_error("Method not found in unaliased global mounts: " + std::string(name));
            imported_methods.emplace(name);
        };
        // Assign call slots while emitting, then bind after all local definitions exist.
        // The same resolver supplies the public virtual interface at runtime.
        std::map<std::pair<std::string, std::string>, uint32_t> calls;
        const auto bind_method = [&](std::string_view name, std::string_view alias) {
            const auto key = std::make_pair(std::string(name), std::string(alias));
            auto found = calls.find(key);
            if (found != calls.end())
                return found->second;
            const auto index = prog->virtual_table_->static_bindings_.size();
            if (index > UINT32_MAX)
                throw std::length_error("Too many method bindings");
            prog->virtual_table_->static_bindings_.emplace_back();
            calls.emplace(key, static_cast<uint32_t>(index));
            return static_cast<uint32_t>(index);
        };
        lpcvm::Bytecode codegen(prog->bytecode_, prog.get(), options, import_method, bind_method);
        for (const auto& elt : prog_node.defs) {
            if (const auto* func_def = std::get_if<AST::FunctionDef>(&elt.node); func_def && func_def->body) {
                LpcCompiler::FunctionBuilder func(*this, codegen, *prog->virtual_table_);
                func.build(*func_def);
            }
        }
        if (!initializers.empty()) {
            ObjectClass::ResolvedMethod create;
            if (!prog->resolve_method("create", create, true)) {
                VirtualTable::Binding binding{};
                if (create_symbol)
                    binding.signature = create_symbol->signature;
                else {
                    binding.signature.b.data_type = T_VOID;
                    binding.signature.b.is_function = 1;
                    binding.signature.b.is_public = 1;
                }
                binding.signature.b.is_const = 1;
                binding.inheriting = -1;
                if (codegen.position() > std::numeric_limits<decltype(binding.bytecode_offset)>::max())
                    throw std::length_error("Create method bytecode offset exceeds binding limit");
                binding.bytecode_offset = static_cast<decltype(binding.bytecode_offset)>(codegen.position());
                std::size_t parameters = 0;
                bool vararg = false;
                for (const auto& elt : prog_node.defs) {
                    const auto* decl = std::get_if<AST::FunctionDecl>(&elt.node);
                    if (decl && decl->entry == create_symbol) {
                        const auto& args = std::get<AST::ParameterList>(decl->param_list->node).parameters;
                        parameters = args.size();
                        vararg = !args.empty() && args.back()->signature.b.data_type == T_VARARG;
                    }
                }
                binding.signature.b.num_formal_params = parameters;
                codegen.emit(F_ADJUST_ARGS, static_cast<uint32_t>(parameters) |
                             (vararg ? oparg::ARGS_VARARG : 0));
                codegen.emit(F_RETURN, 0);
                binding.bytecode_length = static_cast<uint32_t>(codegen.position() - binding.bytecode_offset);
                const auto slot = prog->virtual_table_->static_bindings_.size();
                prog->virtual_table_->static_bindings_.push_back(binding);
                prog->virtual_table_->emplace(consts_->find("create"), slot);
            }

            VirtualTable::Binding binding{};
            binding.signature.b.is_function = 1;
            binding.signature.b.is_const = 1;
            binding.inheriting = -1;
            if (initializer_mounts_ > std::numeric_limits<decltype(binding.num_mounts)>::max())
                throw std::length_error("Too many declaration initializer mounts");
            binding.num_mounts = static_cast<decltype(binding.num_mounts)>(initializer_mounts_);
            if (codegen.position() > std::numeric_limits<decltype(binding.bytecode_offset)>::max())
                throw std::length_error("Initializer bytecode offset exceeds binding limit");
            binding.bytecode_offset = static_cast<decltype(binding.bytecode_offset)>(codegen.position());
            for (const auto* initializer : initializers) {
                codegen.emit_expression(*initializer);
                codegen.emit(F_POP_N, 1);
            }
            codegen.emit(F_RETURN, 0);
            const auto length = codegen.position() - binding.bytecode_offset;
            if (length > std::numeric_limits<decltype(binding.bytecode_length)>::max())
                throw std::length_error("Initializer bytecode length exceeds binding limit");
            binding.bytecode_length = static_cast<decltype(binding.bytecode_length)>(length);
            prog->virtual_table_->add_initializer(consts_->find(VirtualTable::initializer_name), binding);
        }
        for (const auto& [key, index] : calls) {
            const auto& [name, alias] = key;
            std::optional<std::size_t> slot;
            if (!alias.empty()) {
                const auto entry = globals_->lookup(alias);
                if (!entry || entry->resource_kind != SymbolTable::Entry::ResourceKind::INHERITANCE)
                    throw std::runtime_error("Unknown inheritance alias: " + alias);
                slot = std::get<uint32_t>(*entry->value);
            } else if (const auto entry = globals_->lookup(name);
                       entry && !entry->signature.b.is_function) {
                throw std::runtime_error("Expected a method: " + name);
            }
            ObjectClass::ResolvedMethod result;
            std::vector<std::size_t> path;
            if (!prog->resolve_method(name, result, true, slot, &path))
                throw std::runtime_error("Method not found: " + (alias.empty() ? name : alias + "." + name));
            result.binding.set_inheriting(prog->register_inheritance_path(path));
            prog->virtual_table_->bind(index, result.binding);
        }
        // A private local declaration cannot hide any inherited public interface,
        // even if another parent would win the ordinary precedence search.
        for (const auto& [name, entry] : globals_->symbols()) {
            if (entry->signature.b.data_type == T_STATUS && !entry->signature.b.is_public) {
                for (std::size_t slot = 0; slot < prog->num_inherits(); ++slot) {
                    const auto& edge = prog->get_inherit(slot);
                    if (edge.signature.b.is_public && edge.parent->lookup_status(name))
                        throw std::runtime_error("Private status hides inherited public status: " + name);
                }
            }
            if (!entry->signature.b.is_function || entry->signature.b.is_public)
                continue;
            for (std::size_t slot = 0; slot < prog->num_inherits(); ++slot) {
                ObjectClass::ResolvedMethod result;
                if (prog->resolve_method(name, result, false, slot))
                    throw std::runtime_error("Private method hides inherited public method: " + name);
            }
        }
        if (implicit_mount)
            implicit_mount->finalize_methods();
    }
    catch (const std::exception& e) {
        SPDLOG_ERROR("code generation failed: {}", e.what());
        messages_.push_back({-1, -1, e.what()});
        return nullptr;
    }
    return prog;
}

void LpcCompiler::FunctionBuilder::build(const AST::FunctionDef& func_def) {
    // AST::FunctionDef contains the function declaration and body.
    // - The function index (assigned when parsing) is retrieved from the function name's
    //   symbol table entry associated with the function declaration.
    // - The number of formal parameters is determined from the function declaration's
    //   parameter list.
    const AST::FunctionDecl& func_decl = std::get<AST::FunctionDecl>(func_def.decl->node);
    auto name_idx = compiler_.get_consts()->find(func_decl.entry->name);
    if (name_idx == ConstPool::INVALID_INDEX)
        throw std::runtime_error("Failed to find function name in constant pool");
    auto func_idx = std::get<uint32_t>(*func_decl.entry->value);
    if (func_idx >= vtable_.static_bindings_.size())
        throw std::runtime_error("Function index out of bounds");
    const auto& parameters = std::get<AST::ParameterList>(func_decl.param_list->node).parameters;
    std::size_t num_formal_params = parameters.size();
    const bool vararg = !parameters.empty() && parameters.back()->signature.b.data_type == T_VARARG;

    VirtualTable::Binding func_binding;
    func_binding.signature = func_decl.entry->signature;
    if (func_def.num_mounts > std::numeric_limits<decltype(func_binding.num_mounts)>::max())
        throw std::length_error("Too many function-local mounts");
    func_binding.num_mounts = static_cast<decltype(func_binding.num_mounts)>(func_def.num_mounts);
    func_binding.signature.b.num_formal_params = num_formal_params;
    func_binding.inheriting = -1; // local implementation
    func_binding.bytecode_offset = codegen_.position(); // entry point of the function's bytecode

    // generate bytecode for the function body
    const AST::Block& body = std::get<AST::Block>(func_def.body->node);
    codegen_.emit_block(body, num_formal_params, vararg);
    func_binding.bytecode_length = codegen_.position() - func_binding.bytecode_offset;

    // register function bindings
    vtable_.bind(func_idx, func_binding);
    if (name_idx != ConstPool::INVALID_INDEX) {
        vtable_.emplace(name_idx, func_idx);
    }
}
