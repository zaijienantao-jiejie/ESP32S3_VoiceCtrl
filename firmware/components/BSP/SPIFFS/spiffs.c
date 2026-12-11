#include "spiffs.h"
#include "esp_spiffs.h"
#include "esp_log.h"
#include "esp_err.h"
#include <errno.h>   /* 文件头补上 */

#define TAG "SPIFFS"
#define PARTITION_LABEL "storage"
#define MOUNT_PATH "/spiffs"

/**
 * @brief SPIFFS 初始化挂载, 程序启动调用一次
 * @retval ESP_OK 成功, 其他失败
 */
esp_err_t spiffs_mount(void)
{
    /*1. spiffs配置 */
    esp_vfs_spiffs_conf_t conf = {
        .base_path = MOUNT_PATH,                 // 根目录
        .partition_label = PARTITION_LABEL,           // 分区名称
        .max_files = 5,                         // 最大文件数
        .format_if_mount_failed = true          // 挂载失败是否格式化
    };
    
    /*2. spiffs 挂载*/
    esp_err_t ret = esp_vfs_spiffs_register(&conf);
    if (ret != ESP_OK) {
        if (ret == ESP_FAIL) {
            ESP_LOGE(TAG, "Failed to mount or format filesystem");
        } else {
            ESP_LOGE(TAG, "Failed to initialize SPIFFS (%s)", esp_err_to_name(ret));
        }
    }

    /*3. 打印spiffs信息 */
    size_t total = 0, used = 0;
    ret = esp_spiffs_info(conf.partition_label, &total, &used);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "SPIFFS mounted, Total space: %d bytes, used: %d bytes", total, used);
    }

    return ESP_OK;
}

/**
 * @brief SPIFFS 卸载(一般只有程序结束才调用)
 * @retval ESP_OK 成功, 其他失败
 */
void spiffs_unmount(void)
{
    //1. 卸载spiffs
    esp_vfs_spiffs_unregister(PARTITION_LABEL);
    ESP_LOGI(TAG, "SPIFFS unmounted");
}

/**
 * @brief SPIFFS 写文件(覆盖写, w模式)
 * @param path 文件路径
 * @param buf 写入数据
 * @param size 写入数据大小
 * @retval ESP_OK 成功, 其他失败
 */
esp_err_t spiffs_write_file(const char *filename, const uint8_t *buf, size_t size)
{
    char path[64];
    snprintf(path, sizeof(path), "%s/%s", MOUNT_PATH, filename);

    /*1. 打开文件("wb"显式二进制写) */
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        ESP_LOGE(TAG, "Failed to open file for writing, errno=%d", errno);
        return ESP_FAIL;
    }
    /*2. 分块写入: 避免单次超长写, 失败时能精确定位写到了哪里 */
    size_t offset = 0;
    while (offset < size) {
        size_t chunk = (size - offset > 8192) ? 8192 : (size - offset);
        size_t written = fwrite(buf + offset, 1, chunk, fp);
        if (written != chunk) {
            ESP_LOGE(TAG, "write failed at %u/%u, errno=%d",
                     (unsigned)(offset + written), (unsigned)size, errno);
            /*3. 打印剩余空间, 一眼判断是不是空间不够 */
            size_t total = 0, used = 0;
            if (esp_spiffs_info(PARTITION_LABEL, &total, &used) == ESP_OK) {
                ESP_LOGE(TAG, "spiffs total=%u used=%u free=%u",
                         (unsigned)total, (unsigned)used, (unsigned)(total - used));
            }
            fclose(fp);
            return ESP_FAIL;
        }
        offset += chunk;
    }
    fclose(fp);
    ESP_LOGI(TAG, "File written %s ok, %u bytes", filename, (unsigned)size);
    return ESP_OK;
}

/**
 * @brief SPIFFS 读文件
 * @param path 文件路径
 * @param buf 读取数据
 * @param buf_len 读取数据大小
 * @param out_read_len 实际读取数据大小
 */
esp_err_t spiffs_read_file(const char *filename, uint8_t *buf, size_t buf_len, size_t *out_read_len)
{
    char path[64];
    snprintf(path, sizeof(path), "%s/%s", MOUNT_PATH, filename);            // 拼接文件路径

    //1. 打开文件
    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        ESP_LOGE(TAG, "Failed to open file for reading");
        return ESP_FAIL;
    }
    //2. 读取数据
    *out_read_len = fread(buf, 1, buf_len, fp);
    fclose(fp);
    if (*out_read_len == 0) {
        ESP_LOGE(TAG, "Failed to read from file");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "File %s read ok lenth: %d",filename, *out_read_len);
    return ESP_OK;
}

/**
 * @brief SPIFFS 判断文件是否存在
 * @param filename 文件路径
 * @retval true 存在, false 不存在
 */
bool spiffs_file_exist(const char *filename)
{
    char path[64];
    snprintf(path, sizeof(path), "%s/%s", MOUNT_PATH, filename);            // 拼接文件路径
    struct stat st;
    return stat(path, &st) == 0;
}

/**
 * @brief SPIFFS 删除文件
 * @param filename 文件路径
 * @retval ESP_OK 成功, 其他失败
 */
esp_err_t spiffs_delete_file(const char* filename)
{
    char path[64];
    snprintf(path, sizeof(path), "%s/%s", MOUNT_PATH, filename);
    if(remove(path) == 0){
        printf("Delete %s ok\n", path);
        return ESP_OK;
    }else{
        printf("Delete %s fail\n", path);
        return ESP_FAIL;
    }
}