#include "ft6336u.h"
#include "i2c.h"
#include "esp_log.h"
#include "esp_check.h"

static const char *TAG = "ft6336u";

// 屏幕坐标最大边界, 由外部传入, 用来限制坐标不超过屏幕分辨率
static uint16_t touch_max_x = 0;
static uint16_t touch_max_y = 0;

// i2c设备句柄 (挂在 bsp_i2c 管理的触摸专用总线上, 不自己建控制器)
static i2c_master_dev_handle_t ft6336u_i2c_device = NULL;

/**
 * @brief       初始化FT6336U触摸屏
 * @param       cfg:配置结构体，包含屏幕坐标上限
 * @return      ESP_OK:检测到触摸芯片; 其他:失败
 * @note        复位不需要在这里做: TP_RST 挂在 XL9555 上,
 *              board_lcd_init 复位 LCD 时已经连带复位了触摸
 */
esp_err_t ft6336u_init(const ft6336u_cfg_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    // 保存屏幕X/Y最大限制，后续坐标裁剪用
    touch_max_x = cfg->max_x;
    touch_max_y = cfg->max_y;

    // 1. 初始化触摸专用 I2C 总线 (幂等; I2C_NUM_0, SCL=12/SDA=13, 与 XL9555 的扩展总线相互独立)
    ESP_RETURN_ON_ERROR(bsp_i2c_init(BSP_I2C_BUS_TOUCH), TAG, "bsp i2c touch bus init failed");

    // 2. 在触摸总线上挂载 FT6336U 从机设备 (0x38)
    i2c_device_config_t dev_config =
    {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,  // 7位I2C地址
        .device_address = FT6336U_I2C_ADDRESS,  // FT6336U 从地址 0x38
        .scl_speed_hz = BSP_I2C_FREQ_HZ,        // 跟随总线速率 400kHz
    };
    // 将FT6336U设备添加到触摸总线
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bsp_i2c_get_handle(BSP_I2C_BUS_TOUCH), &dev_config, &ft6336u_i2c_device),
                        TAG, "add ft6336u device failed");

    uint8_t read_data_buf[1] = {0};
    uint8_t write_data_buf[1];
    esp_err_t ret;
    bool touch_detected = false;

    // ===== 读取芯片ID寄存器 0xA3 =====
    write_data_buf[0] = 0xA3;   // 寄存器地址：Chip ID
    // I2C 写寄存器地址，然后读1字节
    ret = i2c_master_transmit_receive(ft6336u_i2c_device, &write_data_buf[0], 1, read_data_buf, 1, 200);
    if (ret == ESP_OK) touch_detected = true;
    ESP_LOGI(TAG, "\tChip ID: 0x%02x", read_data_buf[0]);

    // ===== 读取固件版本 0xA6 =====
    write_data_buf[0] = 0xA6;
    ret = i2c_master_transmit_receive(ft6336u_i2c_device, &write_data_buf[0], 1, read_data_buf, 1, 200);
    if (ret == ESP_OK) touch_detected = true;
    ESP_LOGI(TAG, "\tFirmware version: 0x%02x", read_data_buf[0]);

    // ===== 读取厂商ID 0xA8 =====
    write_data_buf[0] = 0xA8;
    ret = i2c_master_transmit_receive(ft6336u_i2c_device, &write_data_buf[0], 1, read_data_buf, 1, 200);
    if (ret == ESP_OK) touch_detected = true;
    ESP_LOGI(TAG, "\tCTPM Vendor ID: 0x%02x", read_data_buf[0]);

    // 只要一次I2C通信成功，就判定触摸芯片存在；返回结果
    return touch_detected ? ESP_OK : ESP_FAIL;
}

/**
 * @brief       读取FT6336U触摸屏数据(坐标与触摸状态)
 * @param       x: X坐标指针
 * @param       y: Y坐标指针
 * @param       state: 触摸状态指针, 0=未触摸, 1=触摸
 * @note        读取到的坐标会被限制在屏幕分辨率范围内
 *              只支持单点触摸, 多点触摸直接判定为无触摸
 */
void ft6336u_read(int16_t *x, int16_t *y, int *state)
{
    uint8_t data_x[2];          // X坐标2字节缓存
    uint8_t data_y[2];          // Y坐标2字节缓存
    static int16_t last_x = 0;  // 静态变量：保存上一次有效触摸X
    static int16_t last_y = 0;  // 静态变量：保存上一次有效触摸Y

    uint8_t write_buf[1];
    uint8_t touch_pnt_cnt[1] = {0};  // 触摸点数量寄存器缓存

    // 步骤1：读取寄存器0x02 → 获取触摸点数
    write_buf[0] = 0x02;
    i2c_master_transmit_receive(ft6336u_i2c_device, &write_buf[0], 1, &touch_pnt_cnt[0], 1, 500);

    // touch_pnt_cnt[0]低4bit代表触摸点数；!=1 代表无触摸 或者 两点触摸，直接返回松手
    if ((touch_pnt_cnt[0] & 0x0f) != 1) {
        *x = last_x;
        *y = last_y;
        *state = 0;
        return;
    }

    // 步骤2：读取X坐标，寄存器0x03开始，连续2字节
    write_buf[0] = 0x03;
    i2c_master_transmit_receive(ft6336u_i2c_device, &write_buf[0], 1, &data_x[0], 2, 500);

    // 步骤3：读取Y坐标，寄存器0x05开始，连续2字节
    write_buf[0] = 0x05;
    i2c_master_transmit_receive(ft6336u_i2c_device, &write_buf[0], 1, &data_y[0], 2, 500);

    // 解析12bit X坐标：高字节的低4bit + 低字节完整8bit
    int16_t current_x = ((data_x[0] & 0x0F) << 8) | (data_x[1] & 0xFF);
    // 解析12bit Y坐标
    int16_t current_y = ((data_y[0] & 0x0F) << 8) | (data_y[1] & 0xFF);

    // 如果坐标发生变化，更新保存的上一次坐标
    if (last_x != current_x || current_y != last_y) {
        last_x = current_x;
        last_y = current_y;
    }

    // 坐标边界限制，防止超出屏幕最大像素
    if (last_x >= touch_max_x)
        last_x = touch_max_x - 1;
    if (last_y >= touch_max_y)
        last_y = touch_max_y - 1;

    // 输出坐标 + 标记按下状态
    *x = last_x;
    *y = last_y;
    *state = 1;
}
