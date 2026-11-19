/**
 * @file transport.c
 * @brief Uninstrumented hardware transport specialization.
 */
#include "transport.h"
#include "sio.h"
#include "util/time.h"

/* The SDK specialization has no tracing, timer samples for profiling, or
 * runtime observer checks. MCTest includes the same engine with observation
 * enabled. Protocol clients still use the ordinary borrowed bus interface. */
#define SIO_ENGINE_PROFILE 0
#include "engine.inc"

const sio_bus_t *sio_bus_default(void) {
    static const sio_bus_t bus = {
        0, sio_select, sio_xfer, sio_deselect, sio_wait_us, sio_set_baud,
        sio_ticks, sio_ticks32, sio_receive_block, 0
    };
    return &bus;
}
