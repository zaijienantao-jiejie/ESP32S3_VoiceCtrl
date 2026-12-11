#ifndef __SPIFFS_H__
#define __SPIFFS_H__

#include "spiffs_config.h"
#include "esp_err.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>

esp_err_t spiffs_mount(void);
void spiffs_unmount(void);
esp_err_t spiffs_write_file(const char *filename, const uint8_t *buf, size_t size);
esp_err_t spiffs_read_file(const char *filename, uint8_t *buf, size_t buf_len, size_t *out_read_len);
bool spiffs_file_exist(const char *filename);
esp_err_t spiffs_delete_file(const char* filename);

#endif // __SPIFFS_H__