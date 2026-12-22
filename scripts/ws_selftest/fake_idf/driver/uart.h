#pragma once
/* driver/uart shim — the API subset bus_client.c uses (p4_selftest).
 * Implemented in p4_selftest.c: TX bytes are CAPTURED for assertions
 * (no loopback — on real hardware the P4's TX wire goes to the C61's
 * RX, never back to itself), and the test injects RX bytes through
 * p4_uart_inject(). uart_read_bytes parks on a real cond var (NOT a
 * virtual sleeper) so the fs_pump virtual clock stays driven by the
 * alarm task's 1 s ticks alone. */
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

typedef enum {
    UART_NUM_0 = 0,
    UART_NUM_1,
    UART_NUM_2,
    UART_NUM_3,
    UART_NUM_4,
} uart_port_t;

typedef enum {
    UART_DATA_5_BITS = 5,
    UART_DATA_6_BITS = 6,
    UART_DATA_7_BITS = 7,
    UART_DATA_8_BITS = 8,
} uart_word_length_t;

typedef enum {
    UART_PARITY_DISABLE = 0,
    UART_PARITY_EVEN,
    UART_PARITY_ODD,
} uart_parity_mode_t;

typedef enum {
    UART_STOP_BITS_1 = 1,
    UART_STOP_BITS_1_5,
    UART_STOP_BITS_2,
} uart_stop_bits_t;

typedef enum {
    UART_HW_FLOWCTRL_DISABLE = 0,
} uart_hw_flow_control_t;

typedef enum {
    UART_SCLK_DEFAULT = 0,
} uart_sclk_t;

typedef enum {
    UART_MODE_UART = 0,
} uart_mode_t;

#define UART_PIN_NO_CHANGE (-1)

typedef struct {
    int baud_rate;
    uart_word_length_t data_bits;
    uart_parity_mode_t parity;
    uart_stop_bits_t stop_bits;
    uart_hw_flow_control_t flow_ctrl;
    uart_sclk_t source_clk;
} uart_config_t;

esp_err_t uart_driver_install(uart_port_t uart_num, int rx_buffer_size,
                              int tx_buffer_size, int queue_size, void *uart_queue,
                              int intr_alloc_flags);
esp_err_t uart_param_config(uart_port_t uart_num, const uart_config_t *cfg);
esp_err_t uart_set_pin(uart_port_t uart_num, int tx_io_num, int rx_io_num,
                       int rts_io_num, int cts_io_num);
esp_err_t uart_set_mode(uart_port_t uart_num, uart_mode_t mode);
int uart_read_bytes(uart_port_t uart_num, void *buf, uint32_t length,
                    uint32_t ticks_to_wait);
int uart_write_bytes(uart_port_t uart_num, const void *src, size_t size);

/* p4_selftest-only helpers (not part of any real IDF header). */
void p4_uart_inject(const uint8_t *bytes, size_t n);   /* feed the RX side */
/* Snapshot + reset the TX capture; returns the byte count copied out. */
size_t p4_uart_tx_drain(uint8_t *out, size_t cap);
