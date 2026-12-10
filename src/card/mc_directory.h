/* SPDX-License-Identifier: MIT */
/**
 * @file mc_directory.h
 * @brief Sony card geometry and in-memory directory-sector utilities.
 * @note No SIO I/O is performed. Sector buffers contain 128 bytes; directory
 * entries occupy sectors 1..15 and refer to physical save-data blocks 1..15.
 */
#ifndef PSX_CARD_MC_DIRECTORY_H
#define PSX_CARD_MC_DIRECTORY_H

#include <stdint.h>

enum {
    MC_SECTOR_SIZE = 128,
    MC_SECTOR_COUNT = 1024,
    MC_BLOCK_SIZE = 8192,
    MC_BLOCK_COUNT = 16,
    MC_USER_BLOCK_COUNT = 15,
    MC_SECTORS_PER_BLOCK = 64
};

enum {
    MC_DIR_FREE = 0xa0,
    MC_DIR_ACTIVE_START = 0x51,
    MC_DIR_ACTIVE_MIDDLE = 0x52,
    MC_DIR_ACTIVE_END = 0x53,
    MC_DIR_DELETED_START = 0xa1,
    MC_DIR_DELETED_MIDDLE = 0xa2,
    MC_DIR_DELETED_END = 0xa3
};

enum {
    MC_DIR_OK = 0,
    MC_DIR_ARGUMENT = -1,
    MC_DIR_CHECKSUM = -2,
    MC_DIR_STATE = -3,
    MC_DIR_CHAIN = -4,
    MC_DIR_RANGE = -5
};

/** @brief XOR bytes 0..126; entry must point to a complete sector. */
uint8_t mc_dir_checksum(const uint8_t entry[MC_SECTOR_SIZE]);
/** @brief Check byte 127 against the computed XOR; NULL returns false. */
int mc_dir_checksum_valid(const uint8_t entry[MC_SECTOR_SIZE]);
/** @brief Recompute checksum byte 127 in a required writable sector. */
void mc_dir_update_checksum(uint8_t entry[MC_SECTOR_SIZE]);
/** @brief Decode little-endian file size at bytes 4..7; entry is required. */
uint32_t mc_dir_file_size(const uint8_t entry[MC_SECTOR_SIZE]);
/** @brief Decode next physical block (1..15), or zero at end; returns MC_DIR_*. */
int mc_dir_next_block(const uint8_t entry[MC_SECTOR_SIZE], unsigned *next_block);
/** @brief Test free state; NULL returns false. */
int mc_dir_is_free(const uint8_t entry[MC_SECTOR_SIZE]);
/** @brief Test active first-block state; NULL returns false. */
int mc_dir_is_active_start(const uint8_t entry[MC_SECTOR_SIZE]);
/** @brief Test deleted first-block state; NULL returns false. */
int mc_dir_is_deleted_start(const uint8_t entry[MC_SECTOR_SIZE]);
/** @brief Change active to deleted state and update XOR; invalid state/NULL returns MC_DIR_STATE. */
int mc_dir_delete_state(uint8_t entry[MC_SECTOR_SIZE]);
/** @brief Change deleted to active state and update XOR; invalid state/NULL returns MC_DIR_STATE. */
int mc_dir_undelete_state(uint8_t entry[MC_SECTOR_SIZE]);

/**
 * @brief Validate a save chain's checksums, states, links, cycles and capacity.
 * @param entries Sectors indexed by physical block 1..15; entry zero is unused.
 * @param start_block First physical block, 1..15.
 * @param deleted Nonzero selects deleted chains, zero selects active chains.
 * @param[out] chain Required 15-element storage; may be partial on failure.
 * @param[out] chain_count Required count, assigned only on success.
 * @return MC_DIR_OK or a negative MC_DIR_* error.
 */
int mc_dir_chain(const uint8_t entries[MC_USER_BLOCK_COUNT + 1][MC_SECTOR_SIZE],
                 unsigned start_block, int deleted, unsigned chain[MC_USER_BLOCK_COUNT],
                 unsigned *chain_count);

#endif
