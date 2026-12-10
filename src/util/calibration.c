/* SPDX-License-Identifier: MIT */
/**
 * @file calibration.c
 * @brief Protocol-independent monotonic reload search.
 */
#include "calibration.h"
#include <stddef.h>

bool util_calibration_begin(util_calibration_t *state, uint8_t minimum, uint8_t baseline) {
    bool valid;

    valid = state != NULL && minimum != 0U && minimum <= baseline;
    if (state != NULL) {
        state->minimum = minimum;
        state->candidate = baseline;
        state->passing = 0U;
        state->failing = 0U;
        state->tested = 0U;
        state->done = !valid;
    }
    return valid;
}

void util_calibration_record(util_calibration_t *state, bool passed) {
    if (state != NULL && !state->done) {
        ++state->tested;
        if (passed) {
            state->passing = state->candidate;
        } else {
            state->failing = state->candidate;
        }
        state->done = state->passing == 0U || state->passing == state->minimum ||
                      (state->failing != 0U && state->passing == state->failing + 1U);
        if (!state->done) {
            state->candidate = state->failing == 0U ? state->minimum :
                               (uint8_t)(((uint16_t)state->passing + state->failing) / 2U);
        }
    }
}
