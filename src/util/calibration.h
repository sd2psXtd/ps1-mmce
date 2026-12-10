/* SPDX-License-Identifier: MIT */
/**
 * @file calibration.h
 * @brief Device-independent search for the smallest passing byte-valued setting.
 * The caller probes actual traffic at candidate and records pass/fail. The
 * search tests baseline, then minimum, then bisects a passing/failing bracket.
 * @pre Results have a stable monotonic boundary: larger settings pass if a
 * smaller one passes. Repeat and compare traffic in the caller's probe.
 * @note This module performs no hardware access, protocol I/O, or allocation.
 */
#ifndef PSX_UTIL_CALIBRATION_H
#define PSX_UTIL_CALIBRATION_H

#include <stdbool.h>
#include <stdint.h>

/** @brief Caller-owned search state; fields are read-only between API calls. */
typedef struct {
    uint8_t minimum; /**< Inclusive lower bound requested at begin. */
    uint8_t candidate; /**< Next setting to probe while done is false. */
    uint8_t passing; /**< Smallest confirmed passing setting, or 0 if none. */
    uint8_t failing; /**< Largest confirmed failing setting, or 0 if none. */
    uint16_t tested; /**< Number of recorded probes. */
    bool done; /**< Search finished, baseline failed, or begin was invalid. */
} util_calibration_t;

/**
 * @brief Initialize a search with baseline as its first candidate.
 * @param[out] state Required state storage; no retained external pointers.
 * @param minimum Inclusive lower bound, at least 1.
 * @param baseline Inclusive upper bound, at least minimum; tested first.
 * @return true for valid bounds/storage; false otherwise. Invalid bounds mark
 * a non-NULL state done, with no confirmed passing setting.
 */
bool util_calibration_begin(util_calibration_t *state, uint8_t minimum, uint8_t baseline);
/**
 * @brief Record the current probe and choose the next candidate or finish.
 * @param[in,out] state State initialized by util_calibration_begin(). NULL/done is a no-op.
 * @param passed Whether the current candidate passed the caller's validation.
 * @note A failed baseline ends the search. On completion passing is the best
 * confirmed setting, or zero if none passed. The caller applies it explicitly.
 */
void util_calibration_record(util_calibration_t *state, bool passed);

#endif
