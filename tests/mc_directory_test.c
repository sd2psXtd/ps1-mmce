#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "card/mc_directory.h"

static void entry(uint8_t data[MC_SECTOR_SIZE], uint8_t state, unsigned next, uint32_t size) {
    memset(data, 0, MC_SECTOR_SIZE);
    data[0] = state;
    data[4] = (uint8_t)size;
    data[5] = (uint8_t)(size >> 8);
    data[6] = (uint8_t)(size >> 16);
    data[7] = (uint8_t)(size >> 24);
    if (next) {
        --next;
        data[8] = (uint8_t)next;
        data[9] = (uint8_t)(next >> 8);
    } else data[8] = data[9] = 0xff;
    mc_dir_update_checksum(data);
}

int main(void) {
    uint8_t entries[MC_USER_BLOCK_COUNT + 1][MC_SECTOR_SIZE];
    unsigned chain[MC_USER_BLOCK_COUNT], count;
    memset(entries, 0, sizeof(entries));
    entry(entries[1], MC_DIR_ACTIVE_START, 2, 16000);
    entry(entries[2], MC_DIR_ACTIVE_END, 0, 0);
    assert(mc_dir_chain(entries, 1, 0, chain, &count) == MC_DIR_OK);
    assert(count == 2 && chain[0] == 1 && chain[1] == 2);
    assert(mc_dir_delete_state(entries[1]) == MC_DIR_OK);
    assert(mc_dir_delete_state(entries[2]) == MC_DIR_OK);
    assert(mc_dir_chain(entries, 1, 1, chain, &count) == MC_DIR_OK);
    assert(mc_dir_undelete_state(entries[1]) == MC_DIR_OK);
    assert(mc_dir_undelete_state(entries[2]) == MC_DIR_OK);
    assert(mc_dir_checksum_valid(entries[1]) && mc_dir_checksum_valid(entries[2]));
    entries[2][127] ^= 1;
    assert(mc_dir_chain(entries, 1, 0, chain, &count) == MC_DIR_CHECKSUM);
    entry(entries[2], MC_DIR_ACTIVE_END, 1, 0);
    assert(mc_dir_chain(entries, 1, 0, chain, &count) == MC_DIR_STATE);
    entry(entries[1], MC_DIR_ACTIVE_START, 0, MC_BLOCK_SIZE + 1);
    assert(mc_dir_chain(entries, 1, 0, chain, &count) == MC_DIR_CHAIN);
    printf("mc directory tests passed: checksums, states, chains\n");
    return 0;
}
/* SPDX-License-Identifier: MIT */
