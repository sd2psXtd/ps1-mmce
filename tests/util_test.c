#include <assert.h>
#include <stdio.h>
#include "util/calibration.h"

static void test_boundaries(void) {
    unsigned boundary;
    unsigned candidate;
    util_calibration_t state;

    /* Every possible stable edge, including all-pass and baseline failure. */
    for (boundary = 1U; boundary <= 137U; ++boundary) {
        assert(util_calibration_begin(&state, 1U, 136U));
        while (!state.done) {
            candidate = state.candidate;
            assert(candidate >= 1U && candidate <= 136U);
            util_calibration_record(&state, candidate >= boundary);
            assert(state.tested <= 10U);
        }
        assert(state.passing == (boundary <= 136U ? boundary : 0U));
        if (boundary > 1U && boundary <= 136U) {
            assert(state.failing == boundary - 1U);
        }
        candidate = state.tested;
        util_calibration_record(&state, true);
        assert(state.tested == candidate);
    }
}

int main(void) {
    util_calibration_t state;

    test_boundaries();
    assert(!util_calibration_begin(NULL, 1U, 136U));
    assert(!util_calibration_begin(&state, 0U, 136U) && state.done);
    assert(!util_calibration_begin(&state, 137U, 136U) && state.done);
    assert(util_calibration_begin(&state, 42U, 42U));
    util_calibration_record(&state, true);
    assert(state.done && state.passing == 42U && state.tested == 1U);
    util_calibration_record(NULL, true);
    puts("Util calibration tests passed: exhaustive boundaries and invalid inputs");
    return 0;
}
/* SPDX-License-Identifier: MIT */
