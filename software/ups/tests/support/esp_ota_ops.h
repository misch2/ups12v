#pragma once
#include <cstddef>
#include <cstdint>

#include "nvs.h"

using esp_ota_handle_t = uint32_t;
constexpr size_t OTA_WITH_SEQUENTIAL_WRITES = 0xfffffffe;
constexpr esp_err_t ESP_ERR_INVALID_STATE = 0x103;
constexpr esp_err_t ESP_ERR_INVALID_SIZE = 0x104;
struct esp_partition_t {
  uint32_t size;
  uint32_t address;
};
const esp_partition_t* esp_ota_get_next_update_partition(const esp_partition_t* partition);
const esp_partition_t* esp_ota_get_running_partition();
esp_err_t esp_ota_begin(const esp_partition_t* partition, size_t mode, esp_ota_handle_t* handle);
esp_err_t esp_ota_write(esp_ota_handle_t handle, const void* data, size_t size);
esp_err_t esp_ota_end(esp_ota_handle_t handle);
esp_err_t esp_ota_abort(esp_ota_handle_t handle);
esp_err_t esp_ota_set_boot_partition(const esp_partition_t* partition);
