/* driver/uart.h — ld6003 host syntax gate fake. The real ESP-IDF UART
 * API surface ld6003.c touches, reduced to what a -fsyntax-only pass
 * needs: uart_num enum, uart_config_t initializer fields, the pin
 * macros, and the three calls (install/param/set_pin) plus
 * uart_read_bytes from the nonblocking poll drain. Mirrors the
 * fake_idf pattern of scripts/stress_s20 (esp_err/esp_log/esp_timer
 * printf-and-typedef shims).
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef int uart_port_t;
typedef enum {
    UART_NUM_0 = 0,
    UART_NUM_1 = 1,
    UART_NUM_2 = 2,
    UART_NUM_3 = 3,
} uart_port_num_t;

#define UART_PIN_NO_CHANGE   (-1)

typedef enum {
    UART_DATA_5_BITS = 0,
    UART_DATA_6_BITS,
    UART_DATA_7_BITS,
    UART_DATA_8_BITS,
} uart_word_length_t;

typedef enum {
    UART_PARITY_DISABLE = 0,
    UART_PARITY_EVEN,
    UART_PARITY_ODD,
} uart_parity_t;

typedef enum {
    UART_STOP_BITS_1 = 0,
    UART_STOP_BITS_1_5,
    UART_STOP_BITS_2,
} uart_stop_bits_t;

typedef enum {
    UART_HW_FLOWCTRL_DISABLE = 0,
    UART_HW_FLOWCTRL_RTS,
    UART_HW_FLOWCTRL_CTS,
    UART_HW_FLOWCTRL_MAX,
} uart_hw_flowcontrol_t;

typedef enum {
    UART_SCLK_DEFAULT = 0,
} uart_sclk_t;

typedef struct {
    int baud_rate;
    uart_word_length_t data_bits;
    uart_parity_t parity;
    uart_stop_bits_t stop_bits;
    uart_hw_flowcontrol_t flow_ctrl;
    uart_sclk_t source_clk;
} uart_config_t;

esp_err_t uart_driver_install(uart_port_t uart_num, int rx_buffer_size,
                              int tx_buffer_size, int queue_size,
                              void *uart_queue, int intr_flags);
esp_err_t uart_param_config(uart_port_t uart_num, const uart_config_t *cfg);
esp_err_t uart_set_pin(uart_port_t uart_num, int tx_io_num, int rx_io_num,
                       int rts_io_num, int cts_io_num);
int uart_read_bytes(uart_port_t uart_num, void *buf, uint32_t length,
                    TickType_t ticks_to_wait);
esp_err_t uart_flush_input(uart_port_t uart_num);   /* S38 boot-garbage flush */

#ifdef __cplusplus
}
#endif
