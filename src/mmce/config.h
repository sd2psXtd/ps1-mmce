#ifndef MMCE_CONFIG_H
#define MMCE_CONFIG_H

#include <stdint.h>
#include "sio/transport.h"

/** @file
 * @brief Internal, bounded INI parser without allocation or hardware access.
 */
/** @brief Parse mutable NUL-terminated text; publish settings only on success. */
int mmce_config_parse(char *text, uint16_t *reload, sio_block_ack_t *ack);

#endif
/** @file config.h @brief Private configuration parsing contract. */
