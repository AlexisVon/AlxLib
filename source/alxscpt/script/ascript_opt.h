/*****************************************************************/ /**
 * \file   ascript_opt.h
 * \brief  Bytecode optimization passes for AlxScpt VM
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 *********************************************************************/
#ifndef _ALEXIS_SCRIPT_OPT_H_
#define _ALEXIS_SCRIPT_OPT_H_

#include "ascript_bc.h"

namespace alx {
    namespace script {

        void opt_proto(bc_proto& _proto);
        void opt_module(bc_module& _mod);

    }
}

#endif
