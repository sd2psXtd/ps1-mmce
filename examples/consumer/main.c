/* SPDX-License-Identifier: MIT */
/* Installed-package smoke test; no hardware access. */
#include "card/card.h"
#include "mmce/mmce.h"
#include "sio/sio.h"
#include "util/calibration.h"

int main(void) {
    uint8_t entry[MC_SECTOR_SIZE] = {0};
    util_calibration_t calibration;

    mc_dir_update_checksum(entry);
    if (!mc_dir_checksum_valid(entry))
        return 1;
    if (!util_calibration_begin(&calibration, 1, SIO_RATE_STANDARD))
        return 2;
    return mmce_fs_get_baud(0) == SIO_RATE_STANDARD ? 0 : 3;
}
