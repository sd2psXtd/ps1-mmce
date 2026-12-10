/* SPDX-License-Identifier: MIT */
/**
 * @file mc_card.h
 * @brief Synchronous Sony memory-card commands over a borrowed SIO bus.
 * @note Pass sio_bus_default() for hardware, or a custom bus for tracing/testing.
 * Initialize SIO/Util first. Slots are zero-based connectors 0/1. Commands
 * select at the standard rate and deselect after success or transfer failure.
 * No allocation, retries, BIOS event handling, or asynchronous state is used.
 */
#ifndef PSX_CARD_MC_CARD_H
#define PSX_CARD_MC_CARD_H

#include <stdint.h>
#include "sio/transport.h"
#include "mc_directory.h"

enum {
    MC_OK = 0, MC_TX = -1, MC_RX = -2, MC_ACK = -3, MC_REPLY = -4,
    MC_CHECKSUM = -5, MC_ADDRESS = -6, MC_VERIFY = -7, MC_ARGUMENT = -8,
    MC_TRANSPORT = -9
};

/**
 * @brief Read one sector with command 0x52; validate address, checksum and terminal.
 * @param bus Required SIO transport with select/xfer/deselect callbacks.
 * @param slot Connector 0 or 1.
 * @param sector Sector 0..1023.
 * @param[out] data Required 128-byte destination; may contain partial data on error.
 * @return MC_OK or a negative MC error; invalid arguments perform no I/O.
 */
int mc_card_read(const sio_bus_t *bus, unsigned slot, unsigned sector, uint8_t data[128]);
/**
 * @brief Read with a payload-rate change after the standard address handshake.
 * @param baud_reload Nonzero BAUD reload; bus must supply set_baud.
 * @param[out] payload_ticks Optional CPU/8 payload ticks, including ACK waits;
 * initialized to zero, partial on failure, zero if bus lacks ticks.
 * @return MC_OK or a negative MC error. @see mc_card_read
 */
int mc_card_read_baud(const sio_bus_t *bus, unsigned slot, unsigned sector,
                      uint8_t data[128], uint16_t baud_reload, uint32_t *payload_ticks);
/**
 * @brief Write one sector with command 0x57 and validate the device result.
 * @param data Required 128-byte source.
 * @param sector Sector 1..1023; sector zero requires mc_card_write_raw().
 * @return MC_OK or a negative MC error; no readback verification is performed.
 * @note An error does not prove the card was unmodified. @see mc_card_read
 */
int mc_card_write(const sio_bus_t *bus, unsigned slot, unsigned sector, const uint8_t data[128]);
/** @brief Write sector 0..1023, including the system header. @see mc_card_write */
int mc_card_write_raw(const sio_bus_t *bus, unsigned slot, unsigned sector, const uint8_t data[128]);
/**
 * @brief Execute Sony Get ID command 0x53.
 * @param[out] id Required four raw ID bytes, copied only on success.
 * @return MC_OK or a negative MC error.
 * @note Original Sony cards return 04 00 00 80; some compatible cards omit this
 * command. Values are returned raw without assuming a geometry encoding.
 */
int mc_card_get_id(const sio_bus_t *bus, unsigned slot, uint8_t id[4]);

/** @brief Zero-based failed wire-byte index from the last started Card command. */
extern unsigned mc_card_failure_byte;

#endif
