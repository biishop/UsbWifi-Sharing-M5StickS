#include "pmic.h"
#include "board.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "pmic";

// Registres du M5PM1 (source : m5stack/M5PM1, src/M5PM1.h)
#define REG_DEVICE_ID   0x00
#define REG_HW_REV      0x02
#define REG_SW_REV      0x03
#define REG_I2C_CFG     0x09   // [3:0] delai de mise en veille I2C, 0 = jamais
#define REG_SYS_CMD     0x0C   // 0xA0 | 1 extinction, 2 reboot, 3 download
#define REG_GPIO_MODE   0x10   // 1 = sortie
#define REG_GPIO_OUT    0x11
#define REG_GPIO_DRV    0x13   // 0 = push-pull
#define REG_GPIO_FUNC0  0x16   // 2 bits par broche, 0 = GPIO
#define REG_VBAT_L      0x22
#define REG_VBAT_H      0x23

#define SYS_CMD_KEY      0xA0
#define SYS_CMD_REBOOT   0x02
#define SYS_CMD_DOWNLOAD 0x03

#define PMIC_GPIO2_L3B_EN  0x04   // GPIO2 du PMIC : rail 3V3_L3B (LCD, retroeclairage, audio)

#define I2C_TIMEOUT_MS  50
#define I2C_RETRIES     4

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;

// Le PMIC peut dormir : la premiere transaction le reveille et echoue, d'ou les essais.
static esp_err_t reg_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < I2C_RETRIES; i++) {
        err = i2c_master_transmit(s_dev, buf, sizeof(buf), I2C_TIMEOUT_MS);
        if (err == ESP_OK) {
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGE(TAG, "ecriture reg 0x%02X echouee : %s", reg, esp_err_to_name(err));
    return err;
}

static esp_err_t reg_read(uint8_t reg, uint8_t *val)
{
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < I2C_RETRIES; i++) {
        err = i2c_master_transmit_receive(s_dev, &reg, 1, val, 1, I2C_TIMEOUT_MS);
        if (err == ESP_OK) {
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGE(TAG, "lecture reg 0x%02X echouee : %s", reg, esp_err_to_name(err));
    return err;
}

static esp_err_t reg_update(uint8_t reg, uint8_t clear_mask, uint8_t set_mask)
{
    uint8_t v;
    esp_err_t err = reg_read(reg, &v);
    if (err != ESP_OK) {
        return err;
    }
    return reg_write(reg, (uint8_t)((v & ~clear_mask) | set_mask));
}

esp_err_t pmic_init(void)
{
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        return err;
    }
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PMIC_I2C_ADDR,
        .scl_speed_hz = 100000,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        return err;
    }

    // Meme sequence que M5GFX (sticks3_power_on).
    err = reg_write(REG_I2C_CFG, 0x00);                         // plus de veille I2C
    if (err == ESP_OK) err = reg_update(REG_GPIO_FUNC0, 0x30, 0);              // GPIO2 en fonction GPIO
    if (err == ESP_OK) err = reg_update(REG_GPIO_MODE, 0, PMIC_GPIO2_L3B_EN);  // sortie
    if (err == ESP_OK) err = reg_update(REG_GPIO_DRV, PMIC_GPIO2_L3B_EN, 0);   // push-pull
    if (err == ESP_OK) err = reg_update(REG_GPIO_OUT, 0, PMIC_GPIO2_L3B_EN);   // rail L3B allume
    if (err != ESP_OK) {
        return err;
    }

    uint8_t id = 0, hw = 0, sw = 0;
    reg_read(REG_DEVICE_ID, &id);
    reg_read(REG_HW_REV, &hw);
    reg_read(REG_SW_REV, &sw);
    ESP_LOGI(TAG, "M5PM1 id=0x%02X hw=0x%02X fw=0x%02X, batterie %d mV", id, hw, sw, pmic_battery_mv());
    vTaskDelay(pdMS_TO_TICKS(20));   // laisse le rail de l'ecran monter
    return ESP_OK;
}

int pmic_battery_mv(void)
{
    uint8_t lo, hi;
    if (reg_read(REG_VBAT_L, &lo) != ESP_OK || reg_read(REG_VBAT_H, &hi) != ESP_OK) {
        return -1;
    }
    return ((hi & 0x0F) << 8) | lo;
}

esp_err_t pmic_enter_download_mode(void)
{
    ESP_LOGW(TAG, "passage en mode download");
    vTaskDelay(pdMS_TO_TICKS(50));   // laisse partir le log
    return reg_write(REG_SYS_CMD, SYS_CMD_KEY | SYS_CMD_DOWNLOAD);
}

esp_err_t pmic_reboot(void)
{
    ESP_LOGW(TAG, "redemarrage par le PMIC");
    vTaskDelay(pdMS_TO_TICKS(50));
    return reg_write(REG_SYS_CMD, SYS_CMD_KEY | SYS_CMD_REBOOT);
}
