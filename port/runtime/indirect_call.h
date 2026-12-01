// indirect_call.h - included before the generated code (build.sh, -include): a call through a register (bctrl,
// bctr) to an address outside the recompiled code goes to missing_function, which says where it went and stops,
// instead of jumping through a slot past the end of the function table.
#pragma once
#include <cstdint>
#include "ppc_config.h"

struct PPCContext;
void missing_function(PPCContext& ctx, uint8_t* base);

#define PPC_CALL_INDIRECT_FUNC(x)                                                                          \
    ((uint32_t)(x) - (uint32_t)PPC_CODE_BASE < (uint32_t)PPC_CODE_SIZE ? PPC_LOOKUP_FUNC(base, x)           \
                                                                       : (PPCFunc*)missing_function)(ctx, base)
