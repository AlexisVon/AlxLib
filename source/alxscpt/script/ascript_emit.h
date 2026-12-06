/*****************************************************************/ /**
 * \file   ascript_emit.h
 * \brief  AST to 64-bit bytecode emitter
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************************/
#ifndef _ALEXIS_SCRIPT_EMIT_H_
#define _ALEXIS_SCRIPT_EMIT_H_

#include "ascript_bc.h"
#include <string>

namespace alx {
    namespace script {

        struct emit_error {
            std::string message;
        };

        bool emit_module(const varvec& _ast, bc_module& _out, emit_error* _err = nullptr,
                         bool _optimize = true);

    }
}

#endif
