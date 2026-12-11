#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_RETURN_ON_ERROR(x, tag, ...) do { esp_err_t __e = (x); if (__e != ESP_OK) return __e; } while(0)
