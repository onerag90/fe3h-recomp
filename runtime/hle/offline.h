#pragma once
#include <stdint.h>

// FE3H 1.2.0 patch4/common/common/msgdata.bin. File data stays on disk unchanged.
#define OFFLINE_MSG_SIZE 9586308u
void offline_messages_init(uint64_t off, const uint8_t *data);
void offline_messages_read(uint8_t *dst, uint64_t off, uint64_t size);
