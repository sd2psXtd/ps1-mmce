/**
 * @file config.c
 * @brief Bounded parser for SDK read-policy configuration.
 */
#include "config.h"

static int equal(const char *a, const char *b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static char *trim(char *text) {
    char *end;

    while (*text == ' ' || *text == '\t') ++text;
    end = text;
    while (*end) ++end;
    while (end > text && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) --end;
    *end = 0;
    return text;
}

static unsigned number(const char *text) {
    unsigned value = 0;
    unsigned base = 10;
    unsigned digit;
    int valid = *text != 0;

    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        base = 16;
        text += 2;
        valid = *text != 0;
    }
    while (*text && valid) {
        digit = (unsigned)(*text - '0');
        if (*text >= 'a' && *text <= 'f') digit = (unsigned)(*text - 'a') + 10U;
        if (*text >= 'A' && *text <= 'F') digit = (unsigned)(*text - 'A') + 10U;
        valid = digit < base && value <= 0x88U;
        if (valid) value = value * base + digit;
        ++text;
    }
    return valid && value <= 0x88U ? value : 0;
}

int mmce_config_parse(char *text, uint16_t *reload, sio_block_ack_t *ack) {
    char *line;
    char *value;
    char *next;
    char *p;
    unsigned seen = 0;
    unsigned bit;
    unsigned rate = 0;
    sio_block_ack_t mode = SIO_BLOCK_ACK_EACH;
    int section = 0;
    int valid = text && reload && ack;

    while (valid && *text) {
        line = text;
        while (*text && *text != '\n') ++text;
        next = *text ? text + 1 : text;
        *text = 0;
        for (p = line; *p && *p != ';' && *p != '#'; ++p) {}
        *p = 0;
        line = trim(line);
        if (*line == '[') {
            section = equal(line, "[sio]");
        } else if (section && *line) {
            value = line;
            while (*value && *value != '=') ++value;
            if (*value) {
                *value++ = 0;
                line = trim(line);
                value = trim(value);
                bit = equal(line, "factor") ? 1U : equal(line, "reload") ? 2U :
                      equal(line, "read_mode") ? 4U : 0U;
                valid = !(seen & bit);
                seen |= bit;
                if (bit == 1U) valid = valid && number(value) == 1U;
                if (bit == 2U) {
                    rate = number(value);
                    valid = valid && rate >= 2U;
                }
                if (bit == 4U) {
                    if (equal(value, "pipeline")) mode = SIO_BLOCK_ACK_LAST;
                    else if (equal(value, "no_ack")) mode = SIO_BLOCK_ACK_NONE;
                    else valid = valid && equal(value, "ack_each");
                }
            } else {
                valid = 0;
            }
        }
        text = next;
    }
    valid = valid && seen == 7U;
    if (valid) {
        *reload = (uint16_t)(rate & ~1U);
        *ack = mode;
    }
    return valid;
}
