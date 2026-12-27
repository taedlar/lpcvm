# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 Ted Chang <taedlar@gmail.com>

bison_target(LPC_PARSER
    lpc_parser.yy
    ${CMAKE_CURRENT_BINARY_DIR}/lpc_parser.cpp
    DEFINES_FILE ${CMAKE_CURRENT_BINARY_DIR}/lpc_parser.hpp
)

if(MSVC)
    flex_target(LPC_LEXER
        lpc_lexer.l
        ${CMAKE_CURRENT_BINARY_DIR}/lpc_lexer.cpp
        DEFINES_FILE ${CMAKE_CURRENT_BINARY_DIR}/lpc_lexer.hpp
        OPTIONS --wincompat
    )

    flex_target(PREPROCESSOR
        preprocessor.l
        ${CMAKE_CURRENT_BINARY_DIR}/preprocessor.cpp
        DEFINES_FILE ${CMAKE_CURRENT_BINARY_DIR}/preprocessor.hpp
        OPTIONS --wincompat
    )
else()
    flex_target(LPC_LEXER
        lpc_lexer.l
        ${CMAKE_CURRENT_BINARY_DIR}/lpc_lexer.cpp
        DEFINES_FILE ${CMAKE_CURRENT_BINARY_DIR}/lpc_lexer.hpp
    )

    flex_target(PREPROCESSOR
        preprocessor.l
        ${CMAKE_CURRENT_BINARY_DIR}/preprocessor.cpp
        DEFINES_FILE ${CMAKE_CURRENT_BINARY_DIR}/preprocessor.hpp
    )
endif()

add_library(lpcvm_obj OBJECT
    ${BISON_LPC_PARSER_OUTPUTS}
    ${FLEX_LPC_LEXER_OUTPUTS}
    ${FLEX_PREPROCESSOR_OUTPUTS}
    lpc_compiler.cpp
    lpc_compiler.hpp
    preprocess.hpp
    vm_executor.hpp
    vm_executor.cpp
    vm_opcodes.hpp
    vm_exception.hpp
    ast_node.hpp
    symbol_table.hpp
    symbol_table.cpp
    const_pool.hpp
    const_pool.cpp
    object_class.hpp
    object_class.cpp
    virtual_table.hpp
    virtual_table.cpp
    vm_svalue.hpp
    vm_svalue.cpp
    lpc_types.hpp
    fabric.hpp
    vm_file_utils.hpp
    vm_file_utils.cpp
    lpc_string.cpp
    lpc_buffer.cpp
    lpc_object.cpp
    code_generator.hpp
    code_generator.cpp
    object_state.hpp
    vm_sandbox.hpp
    vm_sandbox.cpp
    lpc_buffer.cpp
    lpc_array.cpp
    lpc_container.cpp
    lpc_mapping.cpp
    vm_object.hpp
    vm_containment.hpp
    fabric.cpp
    native_module.hpp
    native_module.cpp
    fabric_apply.cpp
    fabric_apply.hpp
    vm_containment.cpp
    vm_object.cpp
)

if(WIN32)
    # Concurrent win_flex processes can collide on their temporary files.
    add_custom_target(lpcvm_lexer_generated DEPENDS ${FLEX_LPC_LEXER_OUTPUTS})
    add_dependencies(lpcvm_obj lpcvm_lexer_generated)
endif()

if(MSVC)
    target_compile_options(lpcvm_obj PRIVATE /Zc:__cplusplus)
endif()

target_include_directories(lpcvm_obj PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
)

target_link_libraries(lpcvm_obj PUBLIC spdlog)

add_library(lpcvm STATIC $<TARGET_OBJECTS:lpcvm_obj>)

target_include_directories(lpcvm PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
)

add_subdirectory(lpcfront)
add_subdirectory(lpcshell)
