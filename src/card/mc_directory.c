/* SPDX-License-Identifier: MIT */
/**
 * @file mc_directory.c
 * @brief Memory-card directory checksums and chain validation.
 */
#include "card/mc_directory.h"

uint8_t mc_dir_checksum(const uint8_t entry[MC_SECTOR_SIZE]) {
    uint8_t checksum = 0;
    for (unsigned i = 0; i < MC_SECTOR_SIZE - 1; ++i)
        checksum ^= entry[i];
    return checksum;
}

int mc_dir_checksum_valid(const uint8_t entry[MC_SECTOR_SIZE]) {
    return entry && mc_dir_checksum(entry) == entry[MC_SECTOR_SIZE - 1];
}

void mc_dir_update_checksum(uint8_t entry[MC_SECTOR_SIZE]) {
    entry[MC_SECTOR_SIZE - 1] = mc_dir_checksum(entry);
}

uint32_t mc_dir_file_size(const uint8_t entry[MC_SECTOR_SIZE]) {
    return (uint32_t)entry[4] | ((uint32_t)entry[5] << 8) |
           ((uint32_t)entry[6] << 16) | ((uint32_t)entry[7] << 24);
}

int mc_dir_next_block(const uint8_t entry[MC_SECTOR_SIZE], unsigned *next_block) {
    unsigned raw;
    if (!entry || !next_block)
        return MC_DIR_ARGUMENT;
    raw = (unsigned)entry[8] | ((unsigned)entry[9] << 8);
    if (raw == 0xffffU) {
        *next_block = 0;
        return MC_DIR_OK;
    }
    if (raw >= MC_USER_BLOCK_COUNT)
        return MC_DIR_RANGE;
    *next_block = raw + 1U;
    return MC_DIR_OK;
}

int mc_dir_is_free(const uint8_t entry[MC_SECTOR_SIZE]) {
    return entry && entry[0] == MC_DIR_FREE;
}

int mc_dir_is_active_start(const uint8_t entry[MC_SECTOR_SIZE]) {
    return entry && entry[0] == MC_DIR_ACTIVE_START;
}

int mc_dir_is_deleted_start(const uint8_t entry[MC_SECTOR_SIZE]) {
    return entry && entry[0] == MC_DIR_DELETED_START;
}

int mc_dir_delete_state(uint8_t entry[MC_SECTOR_SIZE]) {
    if (!entry || entry[0] < MC_DIR_ACTIVE_START || entry[0] > MC_DIR_ACTIVE_END)
        return MC_DIR_STATE;
    entry[0] = (uint8_t)(entry[0] + 0x50U);
    mc_dir_update_checksum(entry);
    return MC_DIR_OK;
}

int mc_dir_undelete_state(uint8_t entry[MC_SECTOR_SIZE]) {
    if (!entry || entry[0] < MC_DIR_DELETED_START || entry[0] > MC_DIR_DELETED_END)
        return MC_DIR_STATE;
    entry[0] = (uint8_t)(entry[0] - 0x50U);
    mc_dir_update_checksum(entry);
    return MC_DIR_OK;
}

int mc_dir_chain(const uint8_t entries[MC_USER_BLOCK_COUNT + 1][MC_SECTOR_SIZE],
                 unsigned start_block, int deleted, unsigned chain[MC_USER_BLOCK_COUNT],
                 unsigned *chain_count) {
    uint8_t seen[MC_USER_BLOCK_COUNT + 1] = { 0 };
    unsigned current = start_block;
    unsigned count = 0;
    uint8_t start_state = deleted ? MC_DIR_DELETED_START : MC_DIR_ACTIVE_START;
    uint8_t middle_state = deleted ? MC_DIR_DELETED_MIDDLE : MC_DIR_ACTIVE_MIDDLE;
    uint8_t end_state = deleted ? MC_DIR_DELETED_END : MC_DIR_ACTIVE_END;

    if (!entries || !chain || !chain_count || current < 1 || current > MC_USER_BLOCK_COUNT)
        return MC_DIR_ARGUMENT;
    while (current) {
        const uint8_t *entry;
        unsigned next;
        int error;
        if (current > MC_USER_BLOCK_COUNT || seen[current] || count == MC_USER_BLOCK_COUNT)
            return MC_DIR_CHAIN;
        entry = entries[current];
        if (!mc_dir_checksum_valid(entry))
            return MC_DIR_CHECKSUM;
        if (!count) {
            if (entry[0] != start_state)
                return MC_DIR_STATE;
        } else if (entry[0] != middle_state && entry[0] != end_state) {
            return MC_DIR_STATE;
        }
        seen[current] = 1;
        chain[count++] = current;
        error = mc_dir_next_block(entry, &next);
        if (error)
            return error;
        if (!next) {
            if (count > 1 && entry[0] != end_state)
                return MC_DIR_STATE;
            if (mc_dir_file_size(entries[start_block]) > count * MC_BLOCK_SIZE)
                return MC_DIR_CHAIN;
            *chain_count = count;
            return MC_DIR_OK;
        }
        if (entry[0] == end_state)
            return MC_DIR_STATE;
        current = next;
    }
    return MC_DIR_CHAIN;
}
