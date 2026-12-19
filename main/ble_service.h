#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t ble_service_init(void);
const char *ble_service_get_device_name(void);
const char *ble_service_get_bt_mac(void);

#ifdef __cplusplus
}
#endif
