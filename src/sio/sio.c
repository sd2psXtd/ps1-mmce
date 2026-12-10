/* SPDX-License-Identifier: MIT */
/**
 * @file sio.c
 * @brief SIO0 register configuration and synchronous exchanges.
 */
#include "sio.h"
#include "registers.h"
#include "util/time.h"

uint8_t sio_data_read(void) {
    return JOY_DATA_READ();
}

void sio_data_write(uint8_t value) {
    JOY_DATA_WRITE(value);
}

uint32_t sio_status_read(void) {
    return JOY_STAT;
}

uint16_t sio_mode_read(void) {
    return JOY_MODE;
}

void sio_mode_write(uint16_t value) {
    JOY_MODE = value;
}

uint16_t sio_control_read(void) {
    return JOY_CTRL;
}

void sio_control_write(uint16_t value) {
    JOY_CTRL_WRITE(value);
}

uint16_t sio_reload_read(void) {
    return JOY_BAUD;
}

void sio_reload_write(uint16_t value) {
    JOY_BAUD = value;
}

void sio_set_rate(sio_rate_t rate) {
    sio_reload_write((uint16_t)rate);
}

void sio_set_reload(uint8_t reload) {
    sio_reload_write(reload);
}

uint32_t sio_bit_rate(uint16_t mode, uint16_t reload) {
    uint32_t factor;
    uint32_t divisor;

    switch (mode & 3U) {
    case SIO_MODE_FACTOR_16:
        factor = 16U;
        break;
    case SIO_MODE_FACTOR_64:
        factor = 64U;
        break;
    default:
        factor = 1U;
        break;
    }
    divisor = ((uint32_t)reload * factor) & ~UINT32_C(1);
    if (divisor == 0U) {
        divisor = 1U;
    }
    return UTIL_CPU_HZ / divisor;
}

static bool wait_slow(uint32_t mask, uint32_t wanted) {
    uint16_t start;
    bool ready;

    start = util_ticks();
    ready = false;
    do {
        ready = (sio_status_read() & mask) == wanted;
    } while (!ready && (uint16_t)(util_ticks() - start) < SIO_TIMEOUT_TICKS);
    /* Preserve the extension even after a timer-backed timeout. */
    (void)util_ticks32();
    return ready;
}

bool sio_wait_status(uint32_t mask, uint32_t wanted) {
    uint32_t attempt;
    bool ready;

    ready = false;
    for (attempt = 0U; attempt < SIO_READY_SPINS && !ready; ++attempt) {
        ready = (sio_status_read() & mask) == wanted;
    }
    if (!ready) {
        ready = wait_slow(mask, wanted);
    }
    return ready;
}

void sio_configure(uint16_t mode, uint16_t reload) {
    sio_control_write(SIO_CTRL_RESET);
    sio_mode_write(mode);
    sio_reload_write(reload);
    sio_control_write(0U);
}

void sio_init(void) {
    sio_configure(SIO_MODE_STANDARD, SIO_RATE_STANDARD);
}

int sio_select_port(uint8_t port) {
    uint16_t control;
    int result;

    result = SIO_INVALID;
    if (port < 2U) {
        sio_init();
        util_delay_us(100U);
        control = SIO_CTRL_TX_ENABLE | SIO_CTRL_SELECT | SIO_CTRL_ACK_IRQ;
        if (port == 1U) {
            control |= SIO_CTRL_PORT2;
        }
        sio_control_write(control);
        util_delay_us(30U);
        result = SIO_OK;
    }
    return result;
}

void sio_deselect_port(void) {
    sio_control_write(0U);
    util_delay_us(100U);
}

static int exchange_data(uint8_t tx, uint8_t *rx) {
    int result;

    result = SIO_TX_TIMEOUT;
    if (sio_wait_status(SIO_STAT_TX_READY, SIO_STAT_TX_READY)) {
        sio_data_write(tx);
        result = SIO_RX_TIMEOUT;
        if (sio_wait_status(SIO_STAT_RX_READY, SIO_STAT_RX_READY)) {
            *rx = sio_data_read();
            result = (sio_status_read() & SIO_STAT_PARITY_ERROR) != 0U
                         ? SIO_PARITY_ERROR : SIO_OK;
        }
    }
    return result;
}

int sio_exchange_byte(uint8_t tx, uint8_t *rx, bool ack) {
    uint16_t control;
    int result;

    result = SIO_INVALID;
    if (rx != NULL) {
        *rx = 0xffU;
        result = SIO_ACK_TIMEOUT;
        if (sio_wait_status(SIO_STAT_ACK_LOW, 0U)) {
            control = sio_control_read();
            /* CPU IRQ ownership stays with the caller; this clears SIO's latch. */
            sio_control_write(control | SIO_CTRL_ACKNOWLEDGE);
            result = exchange_data(tx, rx);
        }
        if (result == SIO_OK && ack) {
            if (!sio_wait_status(SIO_STAT_ACK_IRQ, SIO_STAT_ACK_IRQ) ||
                !sio_wait_status(SIO_STAT_ACK_LOW, 0U)) {
                result = SIO_ACK_TIMEOUT;
            }
        }
        if (result == SIO_OK && sio_reload_read() == SIO_RATE_STANDARD) {
            util_delay_us(3U);
        }
    }
    return result;
}

int sio_read_byte(uint8_t *value, bool ack) {
    return sio_exchange_byte(0U, value, ack);
}

int sio_write_byte(uint8_t value, bool ack) {
    uint8_t reply;

    return sio_exchange_byte(value, &reply, ack);
}

int sio_exchange(const uint8_t *tx, uint8_t *rx, size_t length,
                 sio_ack_t ack, size_t *completed) {
    size_t count;
    uint8_t reply;
    uint8_t value;
    bool wait_ack;
    int result;

    count = 0U;
    result = ack >= SIO_ACK_NONE && ack <= SIO_ACK_EXCEPT_LAST ? SIO_OK : SIO_INVALID;
    if (result == SIO_OK && length != 0U) {
        (void)util_ticks32();
    }
    while (result == SIO_OK && count < length) {
        value = tx != NULL ? tx[count] : 0U;
        wait_ack = ack == SIO_ACK_EACH || (ack == SIO_ACK_EXCEPT_LAST && count + 1U < length);
        result = sio_exchange_byte(value, &reply, wait_ack);
        if (result == SIO_OK) {
            if (rx != NULL) {
                rx[count] = reply;
            }
            ++count;
            /* Extend timer during arbitrarily long buffers at any clock rate. */
            (void)util_ticks32();
        }
    }
    if (completed != NULL) {
        *completed = count;
    }
    return result;
}

int sio_read(uint8_t *data, size_t length, sio_ack_t ack, size_t *completed) {
    int result;

    result = SIO_INVALID;
    if (completed != NULL) {
        *completed = 0U;
    }
    if (data != NULL || length == 0U) {
        result = sio_exchange(NULL, data, length, ack, completed);
    }
    return result;
}

int sio_write(const uint8_t *data, size_t length, sio_ack_t ack, size_t *completed) {
    int result;

    result = SIO_INVALID;
    if (completed != NULL) {
        *completed = 0U;
    }
    if (data != NULL || length == 0U) {
        result = sio_exchange(data, NULL, length, ack, completed);
    }
    return result;
}
