/**
 * @file engine.inc
 * @brief Private compile-time specialization of the bounded SIO transfer engine.
 * @note The default bus and diagnostic adapter share this implementation;
 *       instrumentation is compiled out in the SDK.
 */

/* Private, compile-time specialized SIO0 engine. Include after sio.h,
 * transport.h and util/time.h. SIO_ENGINE_PROFILE is 0 for the SDK bus,
 * 1 for loader counters, and 2 for MCTest tracing/timing. Keeping observation
 * compile-time optional avoids callback/NULL checks in the payload hot loop.
 * Both transports instantiate this one implementation; do not fork it. */

/* Compatibility names for the instrumented hot path. All accesses now pass
 * through SIO/Util; LTO folds these accessors into byte/halfword MMIO. */
#undef JOY_STAT
#undef JOY_BAUD
#undef JOY_DATA_READ
#undef JOY_DATA_WRITE
#undef JOY_CTRL_WRITE
#define JOY_STAT sio_status_read()
#define JOY_BAUD sio_reload_read()
#define JOY_DATA_READ() sio_data_read()
#define JOY_DATA_WRITE(value) sio_data_write(value)
#define JOY_CTRL_WRITE(value) sio_control_write(value)
#define TICKS util_ticks()

enum {
    /* Only queue the next reply. An eight-byte in-flight window caused
       malformed read frames on hardware, despite the nominal RX FIFO size. */
    SIO_PAYLOAD_WINDOW = 2,
};

static uint16_t control;
#if SIO_ENGINE_PROFILE > 1
static unsigned byte_index;
#endif
#if SIO_ENGINE_PROFILE > 0
static mc_link_profile_t profile;
#endif
#if SIO_ENGINE_PROFILE > 1
static uint16_t last_ack_release;
static int last_ack_valid;
static int sample_block_ack;
#endif
#if SIO_ENGINE_PROFILE > 0
unsigned mc_link_failure_byte;
int mc_link_failure_result;
uint8_t mc_link_trace_tx[260], mc_link_trace_rx[260];
unsigned mc_link_trace_count;
#endif

static uint32_t capture_ticks(void) {
    return util_ticks32();
}

static int __attribute__((noinline)) wait_stat_slow(uint32_t mask, uint32_t wanted, uint32_t* observed) {
    uint16_t start = TICKS;
    uint32_t status = JOY_STAT;
    while ((status & mask) != wanted) {
        if ((uint16_t)(TICKS - start) >= SIO_TIMEOUT_TICKS)
            return 0;
        status = JOY_STAT;
    }
    if (observed)
        *observed = status;
    return 1;
}

/* Keep normal fast-baud waits out of the timer-backed timeout path. Hardware
   measurements show that 16 uncached status polls are shorter than one byte. */
static inline int __attribute__((always_inline)) wait_stat_capture(uint32_t mask, uint32_t wanted, uint32_t* observed) {
    int ready;
    uint32_t status;

    for (unsigned i = 0; i < SIO_READY_SPINS; ++i) {
        status = JOY_STAT;
        if ((status & mask) == wanted) {
            if (observed)
                *observed = status;
            return 1;
        }
    }
#if SIO_ENGINE_PROFILE > 0
    if (mask == SIO_STAT_RX_READY)
        ++profile.rx_slow_waits;
#endif
    ready = wait_stat_slow(mask, wanted, observed);
#if SIO_ENGINE_PROFILE > 0
    if (!ready)
        mc_link_failure_result = mask == SIO_STAT_TX_READY ? -1 :
                                 mask == SIO_STAT_RX_READY ? -2 : -3;
#endif
    return ready;
}

static inline int __attribute__((always_inline)) wait_stat(uint32_t mask, uint32_t wanted) {
    return wait_stat_capture(mask, wanted, 0);
}

/* A single high sample after a fixed delay can precede a delayed ACK pulse.
   Require a short uninterrupted release window before clocking the footer. */
static int wait_ack_quiet(void) {
    uint16_t started = TICKS;
    uint16_t released = started;
    uint16_t now;
    uint32_t status;
    int ready = 0;

    do {
        status = JOY_STAT;
        now = TICKS;
        if (status & SIO_STAT_ACK_LOW)
            released = now;
        else
            ready = (uint16_t)(now - released) >= 13U; /* ceil(3 us at CPU/8). */
    } while (!ready && (uint16_t)(now - started) < SIO_TIMEOUT_TICKS);
#if SIO_ENGINE_PROFILE > 0
    if (!ready)
        mc_link_failure_result = -3;
#endif
    return ready;
}

static int sio_select(void* ctx, unsigned slot) {
    int result;

    (void)ctx;
    result = slot < 2U ? sio_select_port((uint8_t)slot) : SIO_INVALID;
    control = (uint16_t)(SIO_CTRL_TX_ENABLE | SIO_CTRL_SELECT | SIO_CTRL_ACK_IRQ |
                         (slot == 1U ? SIO_CTRL_PORT2 : 0U));
#if SIO_ENGINE_PROFILE > 1
    last_ack_valid = sample_block_ack = 0;
    byte_index = 0;
    mc_link_failure_byte = 0;
    mc_link_failure_result = 0;
    mc_link_trace_count = 0;
#endif
    return result;
}

static int sio_xfer(void* ctx, uint8_t tx, uint8_t* rx, int ack) {
#if SIO_ENGINE_PROFILE > 0
    uint16_t started, received, acknowledged, finished, wire_started = 0;
    int sample_standard_wire;
#endif
    (void)ctx;
    if (!rx)
        return SIO_INVALID;
    capture_ticks();
#if SIO_ENGINE_PROFILE > 0
    started = TICKS;
#endif
    *rx = 0xff;
#if SIO_ENGINE_PROFILE > 1
    mc_link_failure_byte = byte_index;
#endif
#if SIO_ENGINE_PROFILE > 1
    ++byte_index;
#endif
    /* DSR IRQ is latched even while CPU interrupts are masked. */
    if (!wait_stat(SIO_STAT_ACK_LOW, 0))
        return -3;
    sio_control_write(control | SIO_CTRL_ACKNOWLEDGE);
    if (!wait_stat(SIO_STAT_TX_READY, SIO_STAT_TX_READY))
        return -1;
#if SIO_ENGINE_PROFILE > 0
    sample_standard_wire = JOY_BAUD == 0x88 && !profile.standard_wire_samples;
    if (sample_standard_wire)
        wire_started = TICKS;
#endif
    JOY_DATA_WRITE(tx);
    if (!wait_stat(SIO_STAT_RX_READY, SIO_STAT_RX_READY))
        return -2;
#if SIO_ENGINE_PROFILE > 0
    if (sample_standard_wire) {
        profile.standard_wire_ticks += (uint16_t)(TICKS - wire_started);
        ++profile.standard_wire_samples;
    }
#endif
    *rx = JOY_DATA_READ();
#if SIO_ENGINE_PROFILE > 0
    received = TICKS;
#else
    if (JOY_STAT & SIO_STAT_PARITY_ERROR)
        return SIO_PARITY_ERROR;
#endif
    if (ack && !wait_stat(SIO_STAT_ACK_IRQ, SIO_STAT_ACK_IRQ))
        return -3;
    if (ack && !wait_stat(SIO_STAT_ACK_LOW, 0))
        return -3;
#if SIO_ENGINE_PROFILE > 0
    acknowledged = TICKS;
#endif
#if SIO_ENGINE_PROFILE > 1
    if (ack) {
        last_ack_release = acknowledged;
        last_ack_valid = 1;
    } else {
        last_ack_valid = 0;
    }
    if (sample_block_ack) {
        if (ack) {
            profile.block_ack_ticks += (uint16_t)(acknowledged - received);
            ++profile.block_ack_samples;
        }
        sample_block_ack = 0;
    }
#endif
    /* Standard-speed card/controller traffic retains the conservative guard.
       Accelerated transfers already waited for ACK release above; another
       busy wait per byte only throttles the stream. */
    if (JOY_BAUD == 0x88)
        util_delay_us(3);
#if SIO_ENGINE_PROFILE > 0
    finished = TICKS;
    ++profile.exchanges;
    profile.transfer_ticks += (uint16_t)(received - started);
    profile.ack_ticks += (uint16_t)(acknowledged - received);
    profile.guard_ticks += (uint16_t)(finished - acknowledged);
    profile.baud_reload = JOY_BAUD;
#endif
#if SIO_ENGINE_PROFILE > 1
    if (mc_link_trace_count < sizeof(mc_link_trace_rx)) {
        mc_link_trace_tx[mc_link_trace_count] = tx;
        mc_link_trace_rx[mc_link_trace_count] = *rx;
        ++mc_link_trace_count;
    }
#endif
    capture_ticks();
    return 0;
}

static void sio_deselect(void* ctx) {
    (void)ctx;
    sio_deselect_port();
}

static int sio_set_baud(void* ctx, uint16_t baud_reload) {
    (void)ctx;
    if (!baud_reload)
        return SIO_INVALID;
    sio_reload_write(baud_reload);
    return 0;
}

static void sio_wait_us(void* ctx, uint32_t us) {
    (void)ctx;
    /* The tick counter is 16-bit, so keep each wait below one wrap. */
    while (us >= 1000U) {
        util_delay_us(1000U);
        us -= 1000U;
    }
    if (us)
        util_delay_us(us);
}

static uint16_t sio_ticks(void* ctx) {
    (void)ctx;
    return TICKS;
}

static uint32_t sio_ticks32(void* ctx) {
    (void)ctx;
    return capture_ticks();
}

static int sio_receive_block(void* ctx, uint8_t* data, uint32_t length, mc_link_block_ack_t ack_policy) {
#if SIO_ENGINE_PROFILE > 0
    uint16_t started, finished;
#endif
    uint32_t completed = 0;
    uint32_t submitted = 0;
    int error = 0;
    int standard = JOY_BAUD == 0x88;

    if ((!data && length) || ack_policy < SIO_BLOCK_ACK_EACH || ack_policy > SIO_BLOCK_ACK_NONE)
        return SIO_INVALID;

    /* Standard ACK-EACH payloads retain individual exchanges and the normal
       inter-byte guard. LAST explicitly requests the experimental pipeline,
       even at standard speed; NONE requests serial RX without byte ACK waits. */
    if (standard && ack_policy == MC_LINK_BLOCK_ACK_EACH) {
        for (uint32_t i = 0; i < length; ++i) {
            int ack = ack_policy == MC_LINK_BLOCK_ACK_EACH || i + 1U == length;
            error = sio_xfer(ctx, 0, &data[i], ack);
            if (error)
                return error;
        }
        return 0;
    }

    capture_ticks();
#if SIO_ENGINE_PROFILE > 0
    started = TICKS;
#endif
    uint16_t acknowledge_control = control | 0x10;
#if SIO_ENGINE_PROFILE > 0
    uint16_t wire_started = 0;
#endif
#if SIO_ENGINE_PROFILE > 1
    uint16_t wait_started = 0;
    uint16_t reply_at_four = 0;
    uint16_t last_reply_at = 0;
    uint16_t header_ack_release = last_ack_release;
    int sample_ack_to_reply = last_ack_valid && ack_policy == MC_LINK_BLOCK_ACK_LAST;
    last_ack_valid = 0;
#endif
    int pipelined = ack_policy == MC_LINK_BLOCK_ACK_LAST && length;
    if (pipelined) {
        uint32_t status;
        /* Refill only AFTER a reply is ready. TX_READY describes the local
           holding register, not device readiness; pre-queuing before RX_READY
           could start the next byte immediately at the previous shift's end.
           Send before consuming the ready RX when TX is free, overlapping RX
           bookkeeping with the next shift. If TX is busy, drain RX FIRST and
           then wait for TX, never holding a ready reply through a timeout. */
        JOY_CTRL_WRITE(acknowledge_control);
        if (!wait_stat(SIO_STAT_TX_READY, SIO_STAT_TX_READY)) {
            error = -1;
        } else {
#if SIO_ENGINE_PROFILE > 0
            wire_started = TICKS;
#endif
            JOY_DATA_WRITE(0);
            ++submitted;
        }
        while (!error && completed < length) {
#if SIO_ENGINE_PROFILE > 1
            if (completed == 4)
                wait_started = TICKS;
#endif
            if (!wait_stat_capture(SIO_STAT_RX_READY, SIO_STAT_RX_READY, &status)) {
                error = -2;
                break;
            }
#if SIO_ENGINE_PROFILE > 1
            if (completed == 4) {
                profile.rx_wait_ticks += (uint16_t)(TICKS - wait_started);
                ++profile.wait_samples;
            }
#endif
#if SIO_ENGINE_PROFILE > 0
            if (completed == 0) {
                profile.wire_ticks += (uint16_t)(TICKS - wire_started);
                ++profile.wire_samples;
#if SIO_ENGINE_PROFILE > 1
                if (sample_ack_to_reply) {
                    profile.ack_to_reply_ticks += (uint16_t)(TICKS - header_ack_release);
                    ++profile.ack_to_reply_samples;
                }
#endif
            }
#endif
#if SIO_ENGINE_PROFILE > 1
            if (completed == 4)
                reply_at_four = TICKS;
            if (completed == 5) {
                profile.reply_interval_ticks += (uint16_t)(TICKS - reply_at_four);
                ++profile.reply_interval_samples;
            }
#endif
            if (submitted < length && (status & SIO_STAT_TX_READY)) {
                JOY_DATA_WRITE(0);
                ++submitted;
            }
            data[completed++] = JOY_DATA_READ();
#if SIO_ENGINE_PROFILE > 1
            if (completed == length)
                last_reply_at = TICKS;
#endif
            if (submitted < length && submitted == completed) {
#if SIO_ENGINE_PROFILE > 1
                if (completed == 5)
                    wait_started = TICKS;
#endif
                if (!wait_stat(SIO_STAT_TX_READY, SIO_STAT_TX_READY)) {
                    error = -1;
                    break;
                }
#if SIO_ENGINE_PROFILE > 1
                if (completed == 5)
                    profile.tx_wait_ticks += (uint16_t)(TICKS - wait_started);
#endif
                JOY_DATA_WRITE(0);
                ++submitted;
            }
        }
    } else {
        while (!error && completed < length) {
            /* EACH checked the preceding ACK. NONE deliberately clocks only
               after RX, without testing ACK between payload bytes. */
            JOY_CTRL_WRITE(acknowledge_control);
            if (!wait_stat(SIO_STAT_TX_READY, SIO_STAT_TX_READY)) {
                error = -1;
                break;
            }
#if SIO_ENGINE_PROFILE > 0
            if (completed == 0)
                wire_started = TICKS;
#endif
            JOY_DATA_WRITE(0);
            if (!wait_stat(SIO_STAT_RX_READY, SIO_STAT_RX_READY)) {
                error = -2;
                break;
            }
#if SIO_ENGINE_PROFILE > 0
            if (completed == 0) {
                profile.wire_ticks += (uint16_t)(TICKS - wire_started);
                ++profile.wire_samples;
            }
#endif
            uint8_t value = JOY_DATA_READ();
            if (ack_policy == MC_LINK_BLOCK_ACK_EACH &&
                (!wait_stat(SIO_STAT_ACK_IRQ, SIO_STAT_ACK_IRQ) || !wait_stat(SIO_STAT_ACK_LOW, 0))) {
                error = -3;
                break;
            }
#if SIO_ENGINE_PROFILE > 1
            if (ack_policy == MC_LINK_BLOCK_ACK_EACH && completed + 1U == length) {
                last_ack_release = TICKS;
                last_ack_valid = 1;
            }
#endif
            data[completed++] = value;
#if SIO_ENGINE_PROFILE > 1
            if (completed == length)
                last_reply_at = TICKS;
#endif
            if (standard)
                util_delay_us(3);
        }
    }
    if (!error && length && (pipelined || ack_policy == MC_LINK_BLOCK_ACK_NONE)) {
        /* At accelerated rates the device's ACK pulses can coalesce: an IRQ
           latched during an intermediate byte does not identify the last one.
           Clearing it after the final RX can also erase the final IRQ. Give
           the last ACK pulse time to finish before clocking availability. */
        util_delay_us(8);
        if (!wait_ack_quiet())
            error = -3;
#if SIO_ENGINE_PROFILE > 1
        if (!error) {
            profile.last_ack_settle_ticks += (uint16_t)(TICKS - last_reply_at);
            ++profile.last_ack_settle_samples;
        }
#endif
    }
#if SIO_ENGINE_PROFILE > 0
    finished = TICKS;
    profile.exchanges += completed;
    profile.transfer_ticks += (uint16_t)(finished - started);
    profile.baud_reload = JOY_BAUD;
#endif
    capture_ticks();

    /* Publish diagnostics once per block instead of touching globals in the
       byte loop. The fixed-size loader has no diagnostic display. */
#if SIO_ENGINE_PROFILE > 1
    uint32_t attempted = pipelined ? submitted : completed + (error != 0 && completed < length);
    if (pipelined && error == -1 && submitted < length)
        ++attempted;
    if (attempted)
        mc_link_failure_byte = byte_index + attempted - 1U;
    byte_index += attempted;
    uint32_t traced = sizeof(mc_link_trace_rx) - mc_link_trace_count;
    if (traced > completed)
        traced = completed;
    for (uint32_t i = 0; i < traced; ++i) {
        mc_link_trace_tx[mc_link_trace_count + i] = 0;
        mc_link_trace_rx[mc_link_trace_count + i] = data[i];
    }
    mc_link_trace_count += traced;
#endif
    return error;
}

/* Only the instrumented adapter exposes profiling and trace storage. */
#if SIO_ENGINE_PROFILE > 0
void mc_link_profile_reset(void) {
    profile.exchanges = 0;
    profile.transfer_ticks = 0;
    profile.ack_ticks = 0;
    profile.guard_ticks = 0;
    profile.wire_ticks = 0;
    profile.wire_samples = 0;
    profile.standard_wire_ticks = 0;
    profile.standard_wire_samples = 0;
    profile.rx_slow_waits = 0;
    profile.tx_wait_ticks = 0;
    profile.rx_wait_ticks = 0;
    profile.wait_samples = 0;
#if SIO_ENGINE_PROFILE > 1
    profile.block_ack_ticks = 0;
    profile.block_ack_samples = 0;
    profile.last_ack_settle_ticks = 0;
    profile.last_ack_settle_samples = 0;
    profile.ack_to_reply_ticks = 0;
    profile.ack_to_reply_samples = 0;
    profile.reply_interval_ticks = 0;
    profile.reply_interval_samples = 0;
    sample_block_ack = last_ack_valid = 0;
#endif
    profile.baud_reload = JOY_BAUD;
}

void mc_link_profile_get(mc_link_profile_t* out) {
    if (out)
        *out = profile;
}
#endif

#if SIO_ENGINE_PROFILE > 1
static void sio_mark_block_ack(void* ctx) {
    (void)ctx;
    sample_block_ack = 1;
}
#define SIO_MARK_BLOCK_ACK sio_mark_block_ack
#else
#define SIO_MARK_BLOCK_ACK 0
#endif
