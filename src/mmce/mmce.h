/* SPDX-License-Identifier: MIT */
/**
 * @file mmce.h
 * @brief MMCE library: control commands and fast card reads.
 *
 * Also includes the filesystem API (mmce_fs.h and mcfs.h). The experimental
 * disc commands are opt-in through mmce_disc.h.
 *
 * Pass sio_bus_default() or your own bus; initialize Util and SIO first.
 * Calls are synchronous, not reentrant, and need exclusive use of the bus.
 * Commands run at the standard rate and always deselect, also on failure.
 */
#ifndef PSX_MMCE_H
#define PSX_MMCE_H

#include <stdint.h>

#include "mcfs.h"
#include "mmce_fs.h"
#include "sio/transport.h"

/**
 * @brief Memory-card-bus control commands (address 0x81), as specified by the PS1
 * game ID transmission protocol (https://gitlab.com/chriz2600/ps1-game-id-transmission)
 * and implemented by sd2psXtd and MemCard PRO devices.
 */
typedef enum {
    MMCE_PING = 0x20,             /**< Presence check; the device answers 0x27. */
    MMCE_SET_GAME_ID = 0x21,      /**< Game ID transmission; see mmce_set_game_id(). */
    MMCE_PREVIOUS_CHANNEL = 0x22, /**< Switch to the previous channel of the current card. */
    MMCE_NEXT_CHANNEL = 0x23,     /**< Switch to the next channel. */
    MMCE_PREVIOUS_CARD = 0x24,    /**< Switch to the previous card (index). */
    MMCE_NEXT_CARD = 0x25,        /**< Switch to the next card (index). */
    MMCE_GET_CARD_NAME = 0x26,    /**< Name of the current card; see mmce_get_card_name(). */
    MMCE_RESET = 0x27             /**< Console reset signal (e.g. back to the boot card). */
} mmce_command_t;

/** @brief Longest game ID mmce_set_game_id() sends, excluding the NUL: a
 * game ID frame is at most 256 bytes (4 header bytes + length incl. NUL). */
#define MMCE_GAME_ID_MAX 251U

/** @brief Errors of the control commands; the filesystem uses MMCE_FS_*. */
enum {
    MMCE_OK = 0, MMCE_TX = -1, MMCE_RX = -2, MMCE_ACK = -3,
    MMCE_REPLY = -4, MMCE_ADDRESS = -6, MMCE_ARGUMENT = -8,
    MMCE_TRANSPORT = -9
};

/**
 * @brief Issue a named MMCE control command; supports published/sd2psXtd framing.
 * @param bus Required transport with select/xfer/deselect callbacks.
 * @param slot Connector 0 or 1.
 * @param command One of mmce_command_t; reset requires wait_us for extended reply.
 * @return MMCE_OK or a negative MMCE control error.
 * @note Switching/reset completion may require device-specific settling time
 * before later requests; existing filesystem handles may become invalid.
 */
int mmce_control_command(const sio_bus_t *bus, unsigned slot, uint8_t command);
/**
 * @brief Transmit the running game's ID (command 0x21) and check the echo.
 * @param id The full boot path from SYSTEM.CNF including the mount prefix,
 * e.g. "cdrom:\\SLUS_000.03;1" (mmce_game_id_from_cnf() extracts it). Devices
 * derive the title ID themselves and may switch to that game's card.
 * At most MMCE_GAME_ID_MAX characters, nonempty.
 * @return MMCE_OK or a negative control error; invalid inputs perform no I/O.
 * @note Wire format: 81 21 00 len data..., len = strlen + 1 (the NUL is sent);
 * the device answers each data byte with the previous one. Bus sniffers
 * (e.g. PS1Digital) read the same frame without answering; a sender that also
 * targets them should ignore the MMCE_REPLY/MMCE_ACK result.
 */
int mmce_set_game_id(const sio_bus_t *bus, unsigned slot, const char *id);
/**
 * @brief Extract the game ID (the BOOT value) from SYSTEM.CNF text.
 * @param cnf NUL-terminated SYSTEM.CNF contents.
 * @param[out] out Receives the value as written, e.g. "cdrom:\\SLUS_000.03;1".
 * @param capacity Size of out; MMCE_GAME_ID_MAX + 1 always suffices.
 * @return MMCE_OK, or MMCE_ARGUMENT when there is no BOOT line or the value is
 * empty or does not fit (out is then an empty string).
 */
int mmce_game_id_from_cnf(const char *cnf, char *out, unsigned capacity);
/**
 * @brief Read current card name with command 0x26.
 * @param[out] out Required 64-byte buffer; terminated even on partial failure.
 * @return MMCE_OK or a negative control error.
 * @note Consumes the whole reply, retains at most 63 characters, and replaces
 * non-printable non-NUL bytes with '?'. Truncation does not indicate failure.
 */
int mmce_get_card_name(const sio_bus_t *bus, unsigned slot, char out[64]);
/**
 * @brief Read contiguous card sectors using MMCE's command-0x42 stream.
 * @param sector First sector 0..1023.
 * @param[out] data Required destination of size bytes, partial on failure.
 * @param size Nonzero multiple of 128, bounded by the remaining card capacity.
 * @param baud_reload Nonzero reload; a nonstandard rate requires set_baud.
 * @param[out] payload_ticks Optional CPU/8 ticks including ACKs, zero initially,
 * partial on failure; zero if the bus lacks ticks.
 * @return MMCE_OK or a negative control error.
 * @note Every stream byte but the last is ACKed (the device does not ACK
 * the final byte of the card); deselection ends the stream. This command
 * has no payload checksum or terminal byte.
 */
int mmce_read_card(const sio_bus_t *bus, unsigned slot, unsigned sector,
                   uint8_t *data, unsigned size, uint16_t baud_reload,
                   uint32_t *payload_ticks);

/** @brief Zero-based failed byte index from the last started MMCE control/bulk command. */
extern unsigned mmce_failure_byte;

#endif
