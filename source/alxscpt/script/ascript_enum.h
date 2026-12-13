/*****************************************************************/ /**
 * \file   ascript_enum.h
 * \brief  Script enums — op_enum + tk_enum
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************************/
#ifndef _ALEXIS_SCRIPT_ENUM_H_
#define _ALEXIS_SCRIPT_ENUM_H_

#include "abase.h"

namespace alx {
    namespace script {

        // Every AST node is a varvec whose first element is an OPTYPE; the walker dispatches on it
        using OPTYPE = uint_8;
        // Opcode values are serialized into compiled .axp products: append new ones, never renumber
        enum op_enum : OPTYPE {
            O_NOP = 0,

            O_PROGRAM,
            O_BLOCK,

            O_VAR,
            O_LOAD,
            // [O_ILOAD, expr] -- expr evaluates to the name of the variable to load
            O_ILOAD,
            O_STORE,
            O_REMOVE,

            O_DEF,
            O_CALL,
            // [O_NCALL, keys, args...] -- dot-chain callee, keys resolved at call time
            O_NCALL,
            // [O_ICALL, callee, args...] -- @f(...), callee is an expression naming the function
            O_ICALL,
            // return f(...) inside f itself -- falls back to O_CALL when the name resolves elsewhere
            O_TCALL,
            O_RETURN,
            // [O_UNPACK, arg] -- f(x[]): spreads a vec/lst into separate arguments
            O_UNPACK,

            O_IF,
            O_WHILE,
            O_FOR,
            O_FOREACH,
            O_BREAK,
            O_CONTINUE,
            O_SWITCH,
            O_CASE,
            O_DEFAULT,

            O_TRY,
            O_CATCH,
            O_THROW,

            O_IMPORT,
            O_LINK,
            O_ENV,
            // [O_EXCALL, name, args...] -- $f(...)
            O_EXCALL,
            // [O_ECONST, name] -- bare $f, checked against the host's definition table at parse time
            O_ECONST,

            // O_CURRENT / O_PARENT / O_ROOT / O_ACT are steps inside a dot chain, never values on their own
            O_CURRENT,
            O_PARENT,
            O_ROOT,
            O_ACT,
            O_DOT,
            O_INDEX,
            O_SLICE,

            O_INT,
            O_FLOAT,
            O_STRING,
            O_BOOL,
            O_BYTES,
            O_VEC,
            O_MAP,
            O_LST,
            O_TYPE,
            // [O_HERE, map] -- the map carries row / col / ofst / file as here() saw them
            O_HERE,
            // [O_TRAP, here, args?] or [O_TRAP, here, cond, args?] -- the hook fires when cond is absent or true
            O_TRAP,
            // [O_EVAL, code, params?] -- eval(): code is lexed and walked at run time in an anonymous frame
            O_EVAL,

            O_UPLUS,
            O_UMINUS,
            O_PRE_INC,
            O_PRE_DEC,
            O_POST_INC,
            O_POST_DEC,

            O_ADD,
            O_SUB,
            O_MUL,
            O_DIV,
            O_MOD,

            O_LSHIFT,
            O_RSHIFT,
            O_BIT_AND,
            O_BIT_OR,
            O_BIT_XOR,
            O_BIT_NEG,

            O_EQ,
            O_NE,
            O_LT,
            O_GT,
            O_LE,
            O_GE,

            O_AND,
            O_OR,
            O_NOT,

            O_TERNARY,
            O_COMMA,

            // Only the parse-time purity pass builds these; every other `a op= b` stays desugared into O_STORE
            O_ASS_ADD,
            O_ASS_SUB,
            O_ASS_MUL,
            O_ASS_DIV,
            O_ASS_MOD,
            O_ASS_LSHIFT,
            O_ASS_RSHIFT,
            O_ASS_BIT_AND,
            O_ASS_BIT_OR,
            O_ASS_BIT_XOR,

            // [O_DEBUG, row, col, ofst] -- not an instruction: no s_ops entry, dispatched before the hook checkpoint
            O_DEBUG,
            // [O_YIELD, time_ms?, maxcnt?] -- serve queued deliveries; returns the number served
            O_YIELD,

            // Bound for the s_ops table
            O_ENUMSIZE
        };

        // Indexed by opcode value -- the static_assert below checks the count, not the order
        constexpr const char* s_op_names[] = {
            "NOP",
            "PROGRAM",
            "BLOCK",
            "VAR",
            "LOAD",
            "ILOAD",
            "STORE",
            "REMOVE",
            "DEF",
            "CALL",
            "NCALL",
            "ICALL",
            "TCALL",
            "RETURN",
            "UNPACK",
            "IF",
            "WHILE",
            "FOR",
            "FOREACH",
            "BREAK",
            "CONTINUE",
            "SWITCH",
            "CASE",
            "DEFAULT",
            "TRY",
            "CATCH",
            "THROW",
            "IMPORT",
            "LINK",
            "ENV",
            "EXCALL",
            "ECONST",
            "CURRENT",
            "PARENT",
            "ROOT",
            "ACT",
            "DOT",
            "INDEX",
            "SLICE",
            "INT",
            "FLOAT",
            "STRING",
            "BOOL",
            "BYTES",
            "VEC",
            "MAP",
            "LST",
            "TYPE",
            "HERE",
            "TRAP",
            "EVAL",
            "UPLUS",
            "UMINUS",
            "PRE_INC",
            "PRE_DEC",
            "POST_INC",
            "POST_DEC",
            "ADD",
            "SUB",
            "MUL",
            "DIV",
            "MOD",
            "LSHIFT",
            "RSHIFT",
            "BIT_AND",
            "BIT_OR",
            "BIT_XOR",
            "BIT_NEG",
            "EQ",
            "NE",
            "LT",
            "GT",
            "LE",
            "GE",
            "AND",
            "OR",
            "NOT",
            "TERNARY",
            "COMMA",
            "ASS_ADD",
            "ASS_SUB",
            "ASS_MUL",
            "ASS_DIV",
            "ASS_MOD",
            "ASS_LSHIFT",
            "ASS_RSHIFT",
            "ASS_BIT_AND",
            "ASS_BIT_OR",
            "ASS_BIT_XOR",
            "DEBUG",
            "YIELD",
        };
        static_assert(sizeof(s_op_names) / sizeof(s_op_names[0]) == O_ENUMSIZE,
                      "s_op_names must match op_enum count");

        using TKTYPE = uint_8;
        enum tk_enum : TKTYPE {

            T_INT_LITERAL,
            T_HEX_LITERAL,
            T_OCT_LITERAL,
            T_BIN_LITERAL,
            T_FLOAT_LITERAL,
            T_STRING_LITERAL,
            T_CHAR_LITERAL,
            T_BACKTICK_LITERAL,

            T_NAME,

            // T_VAR..T_EVAL stay contiguous -- the formatter's token-range heuristics test this span
            T_VAR,
            T_DEF,
            T_IF,
            T_ELSE,
            T_WHILE,
            T_FOR,
            T_BREAK,
            T_CONTINUE,
            T_RETURN,
            T_IMPORT,
            T_LINK,
            T_AS,
            T_TRY,
            T_CATCH,
            T_REMOVE,
            T_THROW,
            T_SWITCH,
            T_CASE,
            T_DEFAULT,

            T_TRUE,
            T_FALSE,
            T_NULL_,
            T_NAN,
            T_INF,

            T_INT,
            T_FLOAT,
            T_STRING,
            T_BOOL,
            T_BYTES,
            T_VEC,
            T_MAP,
            T_LST,
            T_TYPE,
            T_ENV,
            T_HERE,
            T_TRAP,
            T_EVAL,
            // outside the T_VAR..T_EVAL formatter span; $ names accept T_NAME only
            T_YIELD,

            T_PLUS,
            T_MINUS,
            T_STAR,
            T_SLASH,
            T_PERCENT,

            T_AUTO_INC,
            T_AUTO_DEC,

            T_LSHIFT,
            T_RSHIFT,

            T_LT,
            T_GT,
            T_LE,
            T_GE,
            T_EQ,
            T_NE,

            T_BIT_AND,
            T_BIT_OR,
            T_BIT_XOR,
            T_BIT_NEG,

            T_AND,
            T_OR,
            T_NOT,

            T_QUESTION,
            T_COLON,

            T_ASS,
            T_ASS_ADD,
            T_ASS_MINUS,
            T_ASS_MUL,
            T_ASS_DIV,
            T_ASS_MOD,
            T_ASS_LSHIFT,
            T_ASS_RSHIFT,
            T_ASS_BIT_AND,
            T_ASS_BIT_OR,
            T_ASS_BIT_XOR,

            T_COMMA,
            T_LP,
            T_RP,
            T_LC,
            T_RC,
            T_LB,
            T_RB,
            T_SEMICOLON,
            T_DOT,
            T_DOTDOT,
            T_COLONCOLON,
            T_AT,
            T_DOLLAR,

            // Kept with its delimiters so prtfmt can re-emit it; the parser's lookahead skips it and T_ERROR
            T_COMMENT,

            T_END_OF_FILE,
            // The lexer recovers and keeps lexing; parse() rejects the source once any T_ERROR was emitted
            T_ERROR
        };

        // Append new bytecode opcodes only; serialized in .axp "bc" payloads
        enum bc_op : uint_8 {
            BC_NOP = 0,

            // Data movement & constants
            BC_MOV,
            BC_LOADK,
            BC_LOADNULL,
            BC_LOADBOOL,
            BC_LOADI,

            // Lexical scope & named variables
            BC_PUSH_SCOPE,
            BC_POP_SCOPE,
            BC_PROT_SCOPE,
            BC_RESET_SCOPE,
            BC_VAR,
            BC_GET_VAR,
            BC_SET_VAR,
            BC_GET_IVAR,
            BC_REMOVE_VAR,
            BC_REMOVE_IVAR,
            BC_ASS_VAR,
            BC_STORE_TARGET,
            BC_GET_UPVAL,
            BC_SET_UPVAL,
            BC_ASS_UPVAL,
            BC_INC_UPVAL,

            // Arithmetic, bitwise & unary
            BC_ADD,
            BC_SUB,
            BC_MUL,
            BC_DIV,
            BC_MOD,
            BC_LSHIFT,
            BC_RSHIFT,
            BC_BIT_AND,
            BC_BIT_OR,
            BC_BIT_XOR,
            BC_UPLUS,
            BC_UMINUS,
            BC_BIT_NEG,
            BC_NOT,
            BC_PRE_INC_VAR,
            BC_PRE_DEC_VAR,
            BC_POST_INC_VAR,
            BC_POST_DEC_VAR,
            BC_ASS_REG,
            BC_PRE_INC_REG,
            BC_PRE_DEC_REG,
            BC_POST_INC_REG,
            BC_POST_DEC_REG,

            // Comparison
            BC_EQ,
            BC_NE,
            BC_LT,
            BC_GT,
            BC_LE,
            BC_GE,

            // Control flow & iteration
            BC_JMP,
            BC_JMP_IF,
            BC_JMP_IF_NOT,
            BC_ITER_INIT,
            BC_ITER_NEXT,

            // Containers, indexing & slicing
            BC_NEW_VEC,
            BC_NEW_LST,
            BC_NEW_MAP,
            BC_INDEX_GET,
            BC_INDEX_SET,
            BC_GET_INDEX_VAR,
            BC_SET_INDEX_VAR,
            BC_INDEX_ASS,
            BC_INDEX_INC,
            BC_SLICE_GET,

            // Dot-chain delegation (ascript_dot.cpp)
            BC_DOT_GET,
            BC_NCALL,

            // Functions, calls & returns
            BC_DEF,
            BC_INIT_DEF,
            BC_CALL,
            BC_TCALL,
            BC_ICALL,
            BC_EXCALL,
            BC_ECONST,
            BC_UNPACK,
            BC_RET,

            // Exceptions, modules & builtins
            BC_THROW,
            BC_IMPORT,
            BC_LINK,
            BC_ENV,
            BC_TYPE_CAST,
            BC_HERE,
            BC_TRAP,
            BC_EVAL,
            BC_YIELD,

            // Fused / immediate ops (emitted by ascript_opt)
            BC_ADDI,
            BC_JMP_CMP,
            BC_JMP_CMPI,

            // Reference parameter ops
            BC_GET_REF,
            BC_SET_REF,
            BC_ASS_REF,
            BC_INC_REF,

            BC_OP_COUNT
        };

        // Sub-opcode for BC_ASS_VAR (operand F)
        enum bc_ass_op : uint_8 {
            BC_ASS_ADD = 0,
            BC_ASS_SUB,
            BC_ASS_MUL,
            BC_ASS_DIV,
            BC_ASS_MOD,
            BC_ASS_LSHIFT,
            BC_ASS_RSHIFT,
            BC_ASS_BIT_AND,
            BC_ASS_BIT_OR,
            BC_ASS_BIT_XOR,
        };

        // Sub-opcode for BC_TYPE_CAST (operand F)
        enum bc_cast_type : uint_8 {
            BC_CAST_INT = 0,
            BC_CAST_FLOAT,
            BC_CAST_STRING,
            BC_CAST_BOOL,
            BC_CAST_BYTES,
            BC_CAST_VEC,
            BC_CAST_MAP,
            BC_CAST_LST,
            BC_CAST_TYPE,
        };

        enum bc_proto_flag : uint_8 {
            BCF_NONE = 0,
            BCF_CLEAN = 1 << 0,
            BCF_HAS_DEFAULTS = 1 << 1,
            BCF_HAS_REF = 1 << 2,
            BCF_HAS_HANDLES = 1 << 3,
        };

        enum bc_param_flag : uint_8 {
            BCPF_NONE = 0,
            BCPF_HAS_DEF = 1 << 0,
            BCPF_IS_REF = 1 << 1,
        };

        constexpr const char* s_bc_op_names[] = {
            "NOP",
            "MOV",
            "LOADK",
            "LOADNULL",
            "LOADBOOL",
            "LOADI",
            "PUSH_SCOPE",
            "POP_SCOPE",
            "PROT_SCOPE",
            "RESET_SCOPE",
            "VAR",
            "GET_VAR",
            "SET_VAR",
            "GET_IVAR",
            "REMOVE_VAR",
            "REMOVE_IVAR",
            "ASS_VAR",
            "STORE_TARGET",
            "GET_UPVAL",
            "SET_UPVAL",
            "ASS_UPVAL",
            "INC_UPVAL",
            "ADD",
            "SUB",
            "MUL",
            "DIV",
            "MOD",
            "LSHIFT",
            "RSHIFT",
            "BIT_AND",
            "BIT_OR",
            "BIT_XOR",
            "UPLUS",
            "UMINUS",
            "BIT_NEG",
            "NOT",
            "PRE_INC_VAR",
            "PRE_DEC_VAR",
            "POST_INC_VAR",
            "POST_DEC_VAR",
            "ASS_REG",
            "PRE_INC_REG",
            "PRE_DEC_REG",
            "POST_INC_REG",
            "POST_DEC_REG",
            "EQ",
            "NE",
            "LT",
            "GT",
            "LE",
            "GE",
            "JMP",
            "JMP_IF",
            "JMP_IF_NOT",
            "ITER_INIT",
            "ITER_NEXT",
            "NEW_VEC",
            "NEW_LST",
            "NEW_MAP",
            "INDEX_GET",
            "INDEX_SET",
            "GET_INDEX_VAR",
            "SET_INDEX_VAR",
            "INDEX_ASS",
            "INDEX_INC",
            "SLICE_GET",
            "DOT_GET",
            "NCALL",
            "DEF",
            "INIT_DEF",
            "CALL",
            "TCALL",
            "ICALL",
            "EXCALL",
            "ECONST",
            "UNPACK",
            "RET",
            "THROW",
            "IMPORT",
            "LINK",
            "ENV",
            "TYPE_CAST",
            "HERE",
            "TRAP",
            "EVAL",
            "YIELD",
            "ADDI",
            "JMP_CMP",
            "JMP_CMPI",
            "GET_REF",
            "SET_REF",
            "ASS_REF",
            "INC_REF",
        };
        static_assert(sizeof(s_bc_op_names) / sizeof(s_bc_op_names[0]) == BC_OP_COUNT,
                      "s_bc_op_names must match bc_op count");

        inline const char* bc_op_name(uint_8 _op) {
            return _op < BC_OP_COUNT ? s_bc_op_names[_op] : "???";
        }

    }
}

#endif
