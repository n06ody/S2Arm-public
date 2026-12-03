// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once
#include <stdbool.h>

#define SPV_ENABLE_UTILITY_CODE
#define inline static inline // The generated C99 helpers have no external definition.
#include "../../../graphics/third_party/spirv_cross/spirv.h"
#undef inline
#undef SPV_ENABLE_UTILITY_CODE

static inline unsigned s2a_spv_result_word(unsigned opcode) {
    bool result, type;
    SpvHasResultAndType((SpvOp)opcode, &result, &type);
    return result ? 1u + type : 0;
}
