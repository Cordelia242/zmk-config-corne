# Out-of-tree drivers for this zmk-config (built as a Zephyr module).
if(CONFIG_SSD1327_I2C_ZMK)
  zephyr_library()
  zephyr_library_sources(drivers/display/ssd1327_i2c.c)
endif()
