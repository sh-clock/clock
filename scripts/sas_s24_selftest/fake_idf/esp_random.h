#pragma once
#include <stdint.h>
#include <stddef.h>
/* deterministic xorshift (values are never asserted — only shape). */
uint32_t esp_random(void);
void esp_fill_random(void *buf, size_t len);
