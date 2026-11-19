#ifndef PSX_MMCE_H
#define PSX_MMCE_H

#include <stdint.h>
#include "sio/transport.h"
#include "mmce_fs.h"
#include "mcfs.h"

/**
 * @file
 * @brief MMCE controls, streaming card reads, and staged MFS1 filesystem client.
 * @note Pass sio_bus_default() or a borrowed custom bus. Initialize SIO/Util
 * first; calls require exclusive SIO ownership and are not reentrant.
 * Control/bulk commands select at standard speed and always release selection
 * after a successful select, including protocol/transport failure.
 */
typedef enum {
    MMCE_PING = 0x20, /**< Check MMCE presence. */
    MMCE_NEXT_CHANNEL = 0x22,
    MMCE_PREVIOUS_CHANNEL = 0x23,
    MMCE_NEXT_CARD = 0x24,
    MMCE_PREVIOUS_CARD = 0x25,
    MMCE_RESET = 0x27
} mmce_command_t;

/** @brief Control errors; filesystem APIs use their own MMCE_FS_* domain. */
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
 * @brief Send command 0x21 with a NUL-terminated game identifier and check echo.
 * @param id Required nonempty string, at most 253 bytes excluding NUL.
 * @return MMCE_OK or a negative control error; invalid inputs perform no I/O.
 */
int mmce_set_game_id(const sio_bus_t *bus, unsigned slot, const char *id);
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
 * @note Every stream byte is ACKed; deselection ends the stream. This command
 * has no payload checksum or terminal byte.
 */
int mmce_read_card(const sio_bus_t *bus, unsigned slot, unsigned sector,
                   uint8_t *data, unsigned size, uint16_t baud_reload,
                   uint32_t *payload_ticks);

/** @brief Zero-based failed byte index from the last started MMCE control/bulk command. */
extern unsigned mmce_failure_byte;

#endif
/* SPDX-License-Identifier: MIT */
