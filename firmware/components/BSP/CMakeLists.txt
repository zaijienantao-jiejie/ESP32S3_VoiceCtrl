set(src_dirs SPIFFS AUDIO WIFI KEY I2C LED XL9555 LCD TOUCH)
set(include_dirs SPIFFS AUDIO WIFI KEY I2C LED XL9555 LCD TOUCH)
set(requires esp_driver_i2s spiffs esp_wifi esp_event esp_netif esp_driver_gpio esp_driver_i2c esp_lcd)

idf_component_register(SRC_DIRS ${src_dirs}
                    INCLUDE_DIRS ${include_dirs}
                    REQUIRES ${requires})
