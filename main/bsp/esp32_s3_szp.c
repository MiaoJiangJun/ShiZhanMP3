/**
 * @file esp32_s3_szp.c
 * @brief 板级支持包（BSP）实现 — ESP32-S3 手持设备
 *
 * ## 文件职责
 * 封装此开发板的所有硬件驱动初始化与操作接口，供上层 ctrl/service 层调用。
 * 本文件内所有函数均为阻塞同步调用，不创建 RTOS 任务（音频初始化除外）。
 *
 * ## 各节内容
 *   - I2C：初始化主总线，注册 QMI8658/PCA9557 设备句柄
 *   - QMI8658：倾角传感器寄存器读写、初始化、数据读取
 *   - PCA9557：IO扩展芯片，控制 LCD_CS / PA_EN / DVP_PWDN
 *   - LCD：ST7789 SPI驱动 + LEDC背光PWM + LVGL接口挂载
 *   - 摄像头：GC0308 DVP 初始化（+简易直通预览任务）
 *   - SPIFFS：内部Flash文件系统挂载
 *   - SD卡：SDMMC FAT文件系统挂载/卸载
 *   - 音频：ES8311(扬声器) + ES7210(麦克风) 双Codec初始化
 *
 * ## 关键依赖关系
 *   - 所有 I2C 设备的操作函数必须在 bsp_i2c_init() 之后才能调用
 *   - bsp_codec_init() 依赖 bsp_i2c_init()（ES8311/ES7210 通过I2C配置）
 *   - bsp_lvgl_start() → bsp_display_lcd_init() + bsp_display_indev_init()
 *     触摸屏 FT5x06 也挂在同一条 I2C 总线上
 *
 * @author Team
 * @date 2026-04-09
 */

#include <stdio.h>
#include "esp32_s3_szp.h"

static const char *TAG = "esp32_s3_szp";

// 全局I2C总线句柄和设备句柄
static i2c_master_bus_handle_t i2c_bus_handle = NULL;

/******************************************************************************/
/***************************  I2C ↓ *******************************************/
/**
 * @brief 创建 I2C 主总线（I2C0），所有挂在此总线上的设备（QMI8658、PCA9557、
 *        FT5x06触摸屏、ES8311音频codec、ES7210麦克风）共享这一总线句柄。
 *
 * enable_internal_pullup=true：启用 ESP32-S3 内部上拉（约45kΩ），
 * 正式产品建议外接 4.7kΩ/2.2kΩ 上拉以保证信号完整性。
 */
esp_err_t bsp_i2c_init(void)
{
    esp_err_t ret;
    
    ESP_LOGI(TAG, "Starting I2C bus initialization...");
    
    // 创建I2C主总线配置
    i2c_master_bus_config_t i2c_bus_config = {
        .i2c_port = BSP_I2C_NUM,
        .sda_io_num = BSP_I2C_SDA,
        .scl_io_num = BSP_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags.enable_internal_pullup = true
    };
    
    // 创建I2C主总线
    ret = i2c_new_master_bus(&i2c_bus_config, &i2c_bus_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create I2C master bus: %s", esp_err_to_name(ret));
        return ret;
    }
    
    ESP_LOGI(TAG, "I2C bus initialized successfully");
    return ESP_OK;
}

// 获取I2C总线句柄（供其他模块如触摸屏、音频codec创建I2C面板IO时调用）
i2c_master_bus_handle_t bsp_i2c_get_bus_handle(void)
{
    return i2c_bus_handle;
}

// 添加新的全局设备句柄在I2C初始化后
static i2c_master_dev_handle_t qmi8658_device_handle = NULL;  /**< QMI8658 I2C设备句柄 */
static i2c_master_dev_handle_t pca9557_device_handle = NULL;  /**< PCA9557 I2C设备句柄 */

/**
 * @brief 将 QMI8658（addr=0x6A）注册到 I2C 主总线，获取设备句柄。
 *        只需调用一次；之后 qmi8658_register_read/write 函数即可正常使用。
 */
esp_err_t qmi8658_device_init(void)
{
    if (i2c_bus_handle == NULL) {
        ESP_LOGE(TAG, "I2C bus not initialized");
        return ESP_FAIL;
    }
    
    i2c_device_config_t qmi8658_config = {
        .dev_addr_length = I2C_ADDR_BIT_7,
        .device_address = QMI8658_SENSOR_ADDR,
        .scl_speed_hz = BSP_I2C_FREQ_HZ
    };
    
    return i2c_master_bus_add_device(i2c_bus_handle, &qmi8658_config, &qmi8658_device_handle);
}

/**
 * @brief 将 PCA9557（addr=0x19）注册到 I2C 主总线，获取设备句柄。
 */
esp_err_t pca9557_device_init(void)
{
    if (i2c_bus_handle == NULL) {
        ESP_LOGE(TAG, "I2C bus not initialized");
        return ESP_FAIL;
    }
    
    i2c_device_config_t pca9557_config = {
        .dev_addr_length = I2C_ADDR_BIT_7,
        .device_address = PCA9557_SENSOR_ADDR,
        .scl_speed_hz = BSP_I2C_FREQ_HZ
    };
    
    return i2c_master_bus_add_device(i2c_bus_handle, &pca9557_config, &pca9557_device_handle);
}
/***************************  I2C ↑  *******************************************/
/*******************************************************************************/


/*******************************************************************************/
/***************************  姿态传感器 QMI8658 ↓   ****************************/

/**
 * @brief 通过 I2C 读取 QMI8658 指定寄存器的一个或多个字节。
 *        使用 i2c_master_transmit_receive() 实现写地址再读数据的两阶段时序。
 * @param reg_addr 起始寄存器地址（启用CTRL1地址自增时，可连续读多字节）
 * @param data     接收缓冲区
 * @param len      要读取的字节数
 */
esp_err_t qmi8658_register_read(uint8_t reg_addr, uint8_t *data, size_t len)
{
    if (qmi8658_device_handle == NULL) {
        ESP_LOGE(TAG, "QMI8658 device not initialized");
        return ESP_FAIL;
    }
    esp_err_t ret = i2c_master_transmit_receive(qmi8658_device_handle, &reg_addr, 1, data, len, -1);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "QMI8658 read failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

/**
 * @brief 向 QMI8658 指定寄存器写入1字节。
 *        将 {reg_addr, data} 打包为2字节发送（I2C写时序：设备地址→寄存器地址→数据）。
 * @param reg_addr 目标寄存器地址
 * @param data     要写入的数据
 */
esp_err_t qmi8658_register_write_byte(uint8_t reg_addr, uint8_t data)
{
    if (qmi8658_device_handle == NULL) {
        ESP_LOGE(TAG, "QMI8658 device not initialized");
        return ESP_FAIL;
    }
    uint8_t write_buf[2] = {reg_addr, data};
    esp_err_t ret = i2c_master_transmit(qmi8658_device_handle, write_buf, sizeof(write_buf), -1);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "QMI8658 write failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

/**
 * @brief QMI8658 初始化序列（完整步骤说明）：
 *
 *   步骤1：读 WHO_AM_I，验证芯片ID为 0x05，最多重试3次（每次等100ms）。
 *          失败则返回 ESP_FAIL（芯片未接、I2C故障、地址错误等原因）。
 *
 *   步骤2：写 RESET=0xB0 触发软件复位，等待10ms让芯片完成复位。
 *          复位后各寄存器恢复默认值（关闭加速度/陀螺仪）。
 *
 *   步骤3：配置运动检测（写两次 CTRL9=0x0E 命令）：
 *     第1条命令：AnyMotionThr/NoMotionThr=1（灵敏度低），MOTION_MODE_CTRL=0x77
 *                (AnyMotion+NoMotion+SigMotion 全部开启)
 *     第2条命令：AnyMotionWindow/NoMotionWindow=1帧，
 *                SigMotionWaitWindow/SigMotionConfirmWindow=0x03E8(1000帧)
 *
 *   步骤4：使能传感器：
 *     CTRL1=0x40  → 地址自动递增（方便批量读六轴数据）
 *     CTRL7=0x03  → 同时使能加速度计和陀螺仪
 *     CTRL2=0x95  → 加速度计 ±4g@250Hz（ODR=250Hz，量程=±4g）
 *     CTRL3=0xD5  → 陀螺仪 ±512dps@250Hz
 *     CTRL8=0x0E  → 使能 AnyMotion+NoMotion+SigMotion 中断
 */
esp_err_t qmi8658_init(void)
{
    esp_err_t ret = ESP_OK;
    uint8_t id = 0; // 芯片的ID号
    uint8_t count = 0;

    qmi8658_register_read(QMI8658_WHO_AM_I, &id ,1); // 读芯片的ID号
    while (id != 0x05)  // 判断读到的ID号是否是0x05
    {
        vTaskDelay(100 / portTICK_PERIOD_MS);  // 延时100豪秒
        qmi8658_register_read(QMI8658_WHO_AM_I, &id ,1); // 读取ID号
        count++;
        if (count>=3){
            ret = ESP_FAIL;
            return ret;
        }
    }
    ESP_LOGI(TAG, "QMI8658 OK!");  // 打印信息

    qmi8658_register_write_byte(QMI8658_RESET, 0xb0);  // 复位  
    vTaskDelay(10 / portTICK_PERIOD_MS);  // 延时10ms

    // 配置运动状态检测
    qmi8658_register_write_byte(QMI8658_CATL1_L, 1); // AnyMotionXThr 必须是0~32之间的数
    qmi8658_register_write_byte(QMI8658_CATL1_H, 1); // AnyMotionYThr 必须是0~32之间的数
    qmi8658_register_write_byte(QMI8658_CATL2_L, 1); // AnyMotionZThr 必须是0~32之间的数
    qmi8658_register_write_byte(QMI8658_CATL2_H, 1); // NoMotionXThr 必须是0~32之间的数
    qmi8658_register_write_byte(QMI8658_CATL3_L, 1); // NoMotionYThr 必须是0~32之间的数
    qmi8658_register_write_byte(QMI8658_CATL3_H, 1); // NoMotionZThr 必须是0~32之间的数
    qmi8658_register_write_byte(QMI8658_CATL4_L, 0x77); // MOTION_MODE_CTRL 0111 0111
    qmi8658_register_write_byte(QMI8658_CATL4_H, 0x01); // 0x01(means 1st command)
    qmi8658_register_write_byte(QMI8658_CTRL9, 0x0E); // CTRL_CMD_CONFIGURE_MOTION

    qmi8658_register_write_byte(QMI8658_CATL1_L, 1); // AnyMotionWindow 
    qmi8658_register_write_byte(QMI8658_CATL1_H, 1); // NoMotionWindow 
    qmi8658_register_write_byte(QMI8658_CATL2_L, 0xE8); // SigMotionWaitWindow[7:0]
    qmi8658_register_write_byte(QMI8658_CATL2_H, 0x03); // SigMotionWaitWindow [15:8]
    qmi8658_register_write_byte(QMI8658_CATL3_L, 0xE8); // SigMotionConfirmWindow[7:0]
    qmi8658_register_write_byte(QMI8658_CATL3_H, 0x03); // SigMotionConfirmWindow[15:8]
    // qmi8658_register_write_byte(QMI8658_CATL4_L, 0x40); // NA
    qmi8658_register_write_byte(QMI8658_CATL4_H, 0x02); // 0x02(means 2nd command)
    qmi8658_register_write_byte(QMI8658_CTRL9, 0x0E); // CTRL_CMD_CONFIGURE_MOTION


    qmi8658_register_write_byte(QMI8658_CTRL1, 0x40); // CTRL1 设置地址自动增加
    qmi8658_register_write_byte(QMI8658_CTRL7, 0x03); // CTRL7 允许加速度和陀螺仪
    qmi8658_register_write_byte(QMI8658_CTRL2, 0x95); // CTRL2 设置ACC 4g 250Hz
    qmi8658_register_write_byte(QMI8658_CTRL3, 0xd5); // CTRL3 设置GRY 512dps 250Hz 

    qmi8658_register_write_byte(QMI8658_CTRL8, 0x0E); // CTRL7 允许Any-Motion No-Motion and Significant-Motion

    return ret;
}

/** @brief 写 CTRL1=0x01 关闭芯片运行（进入低功耗，不再产生新数据）。*/
void qmi8658_close(void)
{
    qmi8658_register_write_byte(QMI8658_CTRL1, 0x01); // 关闭芯片运行
}

/**
 * @brief 读取 QMI8658 六轴原始数据并计算三轴倾角。
 *
 * ## 内部流程
 *   1. 读 STATUS0，检查 bit0(加速度就绪) 和 bit1(陀螺仪就绪) 均置位。
 *   2. 从 QMI8658_AX_L 连续读12字节（得到 Ax/Ay/Az/Gx/Gy/Gz 六个16bit有符号值），
 *      利用 CTRL1 的地址自增功能一次I2C传输完成。
 *   3. 计算倾角（基于加速度计测量的重力方向）：
 *      AngleX = atan(acc_x / sqrt(acc_y² + acc_z²)) × 57.296°
 *      AngleY = atan(acc_y / sqrt(acc_x² + acc_z²)) × 57.296°
 *      AngleZ = atan(sqrt(acc_x² + acc_y²) / acc_z) × 57.296°
 *      （57.296 = 180/π，弧转角系数）
 *
 * @note 数据未就绪时不更新结构体（data_ready=0 直接返回）。
 */
// 读取加速度和陀螺仪寄存器值
void qmi8658_Read_AccAndGry(t_sQMI8658 *p)
{
    uint8_t status, data_ready=0;
    int16_t buf[6];

    qmi8658_register_read(QMI8658_STATUS0, &status, 1); // 读状态寄存器 
    if (status & 0x03) // 判断加速度和陀螺仪数据是否可读
        data_ready = 1;
    if (data_ready == 1){  // 如果数据可读
        data_ready = 0;
        qmi8658_register_read(QMI8658_AX_L, (uint8_t *)buf, 12); // 读加速度和陀螺仪值
        p->acc_x = buf[0];
        p->acc_y = buf[1];
        p->acc_z = buf[2];
        p->gyr_x = buf[3];
        p->gyr_y = buf[4];
        p->gyr_z = buf[5];
    }
}

// 获取XYZ轴的倾角值（先读原始六轴数据，再计算各轴倾角，公式见上方注释）
void qmi8658_fetch_angleFromAcc(t_sQMI8658 *p)
{
    float temp;

    qmi8658_Read_AccAndGry(p); // 读取加速度和陀螺仪的寄存器值
    // 根据寄存器值 计算倾角值 并把弧度转换成角度
    temp = (float)p->acc_x / sqrt( ((float)p->acc_y * (float)p->acc_y + (float)p->acc_z * (float)p->acc_z) );
    p->AngleX = atan(temp)*57.29578f; // 180/π=57.29578
    temp = (float)p->acc_y / sqrt( ((float)p->acc_x * (float)p->acc_x + (float)p->acc_z * (float)p->acc_z) );
    p->AngleY = atan(temp)*57.29578f; // 180/π=57.29578
    temp = sqrt( ((float)p->acc_x * (float)p->acc_x + (float)p->acc_y * (float)p->acc_y) ) / (float)p->acc_z;
    p->AngleZ = atan(temp)*57.29578f; // 180/π=57.29578
}

// 获取运动检测状态（读 STATUS1 寄存器，bit0=AnyMotion, bit2=NoMotion, bit4=SigMotion）
uint8_t qmi8658_fetch_motion(void)
{
    uint8_t status = 0;
    qmi8658_register_read(QMI8658_STATUS1, &status, 1); // 读状态寄存器 
    return status;
}

/***************************  姿态传感器 QMI8658 ↑  ****************************/
/*******************************************************************************/


/***********************************************************/
/***************    IO扩展芯片 ↓   *************************/

/**
 * @brief 读取 PCA9557 指定寄存器（I2C读，先发寄存器地址，再读取数据）。
 * @param reg_addr 寄存器地址（INPUT/OUTPUT/POLARITY/CONFIGURATION）
 * @param data     接收缓冲区
 * @param len      字节数（通常为1）
 */
esp_err_t pca9557_register_read(uint8_t reg_addr, uint8_t *data, size_t len)
{
    if (pca9557_device_handle == NULL) {
        ESP_LOGE(TAG, "PCA9557 device not initialized");
        return ESP_FAIL;
    }
    esp_err_t ret = i2c_master_transmit_receive(pca9557_device_handle, &reg_addr, 1, data, len, -1);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "PCA9557 read failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

/**
 * @brief 向 PCA9557 指定寄存器写入1字节（典型用途：写 OUTPUT_PORT 控制引脚电平）。
 * @param reg_addr 目标寄存器
 * @param data     要写入的字节
 */
esp_err_t pca9557_register_write_byte(uint8_t reg_addr, uint8_t data)
{
    if (pca9557_device_handle == NULL) {
        ESP_LOGE(TAG, "PCA9557 device not initialized");
        return ESP_FAIL;
    }
    uint8_t write_buf[2] = {reg_addr, data};
    esp_err_t ret = i2c_master_transmit(pca9557_device_handle, write_buf, sizeof(write_buf), -1);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "PCA9557 write failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

/**
 * @brief 初始化 PCA9557 IO扩展芯片：
 *   1. 注册I2C设备句柄（pca9557_device_init）
 *   2. 写 OUTPUT_PORT=0x05（二进制0000_0101）：
 *        IO0(LCD_CS)=1（高电平，释放片选），
 *        IO1(PA_EN)=0（低电平，关闭功放），
 *        IO2(DVP_PWDN)=1（高电平，摄像头掉电）
 *   3. 写 CONFIGURATION_PORT=0xF8（二进制1111_1000）：
 *        IO0/IO1/IO2=0（输出），IO3~IO7=1（输入，默认浮空）
 */
void pca9557_init(void)
{
    // 首先初始化PCA9557设备
    esp_err_t ret = pca9557_device_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize PCA9557 device: %s", esp_err_to_name(ret));
        return;
    }
    
    // 写入控制引脚默认值 DVP_PWDN=1  PA_EN = 0  LCD_CS = 1
    pca9557_register_write_byte(PCA9557_OUTPUT_PORT, 0x05);  
    // 把PCA9557芯片的IO1 IO1 IO2设置为输出 其它引脚保持默认的输入
    pca9557_register_write_byte(PCA9557_CONFIGURATION_PORT, 0xf8); 
}

/**
 * @brief 设置 PCA9557 OUTPUT_PORT 中指定位的电平，其余位保持不变。
 *        实现：先读当前 OUTPUT_PORT 值，按位修改目标位，再写回。
 * @param gpio_bit BIT(0)/BIT(1)/BIT(2) 对应 LCD_CS/PA_EN/DVP_PWDN
 * @param level    1=高电平，0=低电平
 */
esp_err_t pca9557_set_output_state(uint8_t gpio_bit, uint8_t level)
{
    uint8_t data;
    esp_err_t res = ESP_FAIL;

    pca9557_register_read(PCA9557_OUTPUT_PORT, &data, 1);
    res = pca9557_register_write_byte(PCA9557_OUTPUT_PORT, SET_BITS(data, gpio_bit, level));

    return res;
}

// 控制 LCD_CS（PCA9557 IO0）：0=拉低片选（LCD通信开始），1=释放片选
void lcd_cs(uint8_t level)
{
    pca9557_set_output_state(LCD_CS_GPIO, level);
}

// 控制功率放大器（PCA9557 IO1）：1=使能扬声器输出，0=关闭（静音无功耗）
void pa_en(uint8_t level)
{
    pca9557_set_output_state(PA_EN_GPIO, level);
}

// 控制摄像头掉电（PCA9557 IO2）：0=摄像头正常工作，1=掉电省电（摄像头停止输出）
void dvp_pwdn(uint8_t level)
{
    pca9557_set_output_state(DVP_PWDN_GPIO, level);
}

/***************    IO扩展芯片 ↑   *************************/
/***********************************************************/


/***********************************************************/
/****************    LCD显示屏 ↓   *************************/

/**
 * @brief 初始化 LEDC 定时器和通道用于背光 PWM 控制。
 *        分辨率：10bit（占空比范围 0~1023），频率：5kHz（不可见频闪）。
 *        output_invert=true：占空比越大→亮度越低（与硬件极性相反，代码中已补偿）。
 */
esp_err_t bsp_display_brightness_init(void)
{
    // Setup LEDC peripheral for PWM backlight control
    const ledc_channel_config_t LCD_backlight_channel = {
        .gpio_num = BSP_LCD_BACKLIGHT,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LCD_LEDC_CH,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = 0,
        .duty = 0,
        .hpoint = 0,
        .flags.output_invert = true
    };
    const ledc_timer_config_t LCD_backlight_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = 0,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK
    };

    ESP_ERROR_CHECK(ledc_timer_config(&LCD_backlight_timer));
    ESP_ERROR_CHECK(ledc_channel_config(&LCD_backlight_channel));

    return ESP_OK;
}

/**
 * @brief 设置背光亮度，输入范围 [0, 100]（超出范围自动钳位）。
 *        内部将百分比线性映射到 10bit 占空比：duty = 1023 × percent / 100。
 *        LED_CTRL 设置了 output_invert=true，所以高占空比→实际低亮度，
 *        此函数对用户透明（100=最亮，0=熄灭）。
 */
esp_err_t bsp_display_brightness_set(int brightness_percent)
{
    if (brightness_percent > 100) {
        brightness_percent = 100;
    } else if (brightness_percent < 0) {
        brightness_percent = 0;
    }

    ESP_LOGI(TAG, "Setting LCD backlight: %d%%", brightness_percent);
    // LEDC resolution set to 10bits, thus: 100% = 1023
    uint32_t duty_cycle = (1023 * brightness_percent) / 100;
    ESP_ERROR_CHECK(ledc_set_duty(LEDC_LOW_SPEED_MODE, LCD_LEDC_CH, duty_cycle));
    ESP_ERROR_CHECK(ledc_update_duty(LEDC_LOW_SPEED_MODE, LCD_LEDC_CH));

    return ESP_OK;
}

/** @brief 调用 bsp_display_brightness_set(0) 关闭背光。*/
esp_err_t bsp_display_backlight_off(void)
{
    return bsp_display_brightness_set(0);
}

// 打开背光 最亮
esp_err_t bsp_display_backlight_on(void)
{
    return bsp_display_brightness_set(100);
}

/* 模块内静态句柄：LCD 驱动层三个关键对象。
 *   panel_handle  — ST7789 面板驱动句柄，用于 draw_bitmap / reset / on_off 等操作。
 *   io_handle     — SPI-IO 层句柄，位于 panel 和 SPI 总线之间；声明为 extern
 *                   供其他模块（如 LVGL port）访问。
 *   tp            — FT5x06 触摸屏句柄，由 bsp_touch_new() 写入。
 *   disp          — LVGL 显示对象，通过 lvgl_port_add_disp() 获得。
 *   disp_indev    — LVGL 输入设备对象，通过 lvgl_port_add_touch() 获得。
 */
static esp_lcd_panel_handle_t panel_handle = NULL;
esp_lcd_panel_io_handle_t io_handle = NULL; 
static esp_lcd_touch_handle_t tp;   // 触摸屏句柄
static lv_disp_t *disp;      // 指向液晶屏
static lv_indev_t *disp_indev = NULL; // 指向触摸屏

/**
 * @brief 初始化 ST7789 LCD 裸屏驱动（不含 LVGL）。
 *
 * 执行链：
 *   1. bsp_display_brightness_init()   初始化 LEDC PWM 背光（此时背光未点亮）
 *   2. spi_bus_initialize()            创建 SPI2 总线
 *      - SCLK/MOSI 对应 BSP_LCD_SPI_CLK / BSP_LCD_SPI_MOSI
 *      - max_transfer_sz = 320x40x2 B（行缓冲区分批发送）
 *   3. esp_lcd_new_panel_io_spi()      在 SPI 总线上创建 IO 层
 *      - dc_gpio_num = BSP_LCD_DC（D/C 信号区分命令/数据）
 *      - pclk_hz = BSP_LCD_PIXEL_CLOCK_HZ（典型 40 MHz 像素时钟）
 *      - spi_mode = 2（CPOL=1, CPHA=0，ST7789 要求）
 *   4. esp_lcd_new_panel_st7789()      创建 ST7789 面板驱动
 *   5. esp_lcd_panel_reset()           硬件复位（拉低 RESET 引脚）
 *   6. lcd_cs(0)                       通过 PCA9557 将 LCD_CS 常拉低
 *   7. esp_lcd_panel_init()            写入 ST7789 初始化寄存器序列
 *   8. invert_color(true)              颜色反转（补偿 ST7789 极性）
 *   9. swap_xy(true) + mirror_x(true)  配置横屏方向，使原点在左上角
 *
 * 出错时自动释放 panel_handle / io_handle / SPI 总线（goto err 路径）。
 */
esp_err_t bsp_display_new(void)
{
    esp_err_t ret = ESP_OK;
    // 背光初始化
    ESP_RETURN_ON_ERROR(bsp_display_brightness_init(), TAG, "Brightness init failed");
    // 初始化SPI总线
    ESP_LOGD(TAG, "Initialize SPI bus");
    const spi_bus_config_t buscfg = {
        .sclk_io_num = BSP_LCD_SPI_CLK,
        .mosi_io_num = BSP_LCD_SPI_MOSI,
        .miso_io_num = GPIO_NUM_NC,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        //.max_transfer_sz = BSP_LCD_H_RES * BSP_LCD_V_RES * sizeof(uint16_t),
        .max_transfer_sz = BSP_LCD_H_RES * 40 * sizeof(uint16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(BSP_LCD_SPI_NUM, &buscfg, SPI_DMA_CH_AUTO), TAG, "SPI init failed");
    // 液晶屏控制IO初始化
    ESP_LOGD(TAG, "Install panel IO");
    const esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = BSP_LCD_DC,
        .cs_gpio_num = BSP_LCD_SPI_CS,
        .pclk_hz = BSP_LCD_PIXEL_CLOCK_HZ,
        .lcd_cmd_bits = LCD_CMD_BITS,
        .lcd_param_bits = LCD_PARAM_BITS,
        .spi_mode = 2,
        .trans_queue_depth = 10,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BSP_LCD_SPI_NUM, &io_config, &io_handle), err, TAG, "New panel IO failed");
    // 初始化液晶屏驱动芯片ST7789
    ESP_LOGD(TAG, "Install LCD driver");
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = BSP_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = BSP_LCD_BITS_PER_PIXEL,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_st7789(io_handle, &panel_config, &panel_handle), err, TAG, "New panel failed");
    
    esp_lcd_panel_reset(panel_handle);  // 液晶屏复位
    lcd_cs(0);  // 拉低CS引脚
    esp_lcd_panel_init(panel_handle);  // 初始化配置寄存器
    esp_lcd_panel_invert_color(panel_handle, true); // 颜色反转
    esp_lcd_panel_swap_xy(panel_handle, true);  // 显示翻转 
    esp_lcd_panel_mirror(panel_handle, true, false); // 镜像

    return ret;

err:
    if (panel_handle) {
        esp_lcd_panel_del(panel_handle);
    }
    if (io_handle) {
        esp_lcd_panel_io_del(io_handle);
    }
    spi_bus_free(BSP_LCD_SPI_NUM);
    return ret;
}

/**
 * @brief 快速 LCD 初始化接口（直驱模式，不挂载 LVGL）。
 *
 * 步骤：
 *   1. bsp_display_new()              完整 SPI+ST7789 初始化
 *   2. lcd_set_color(0x0000)          全屏填黑，避免上电白屏闪烁
 *   3. esp_lcd_panel_disp_on_off(true) 打开 ST7789 显示输出
 *   4. bsp_display_backlight_on()     点亮 LEDC 背光
 *
 * 适用场景：摄像头取景框等直接调用 draw_bitmap 的场合；
 *           若需 LVGL UI 控件，改调 bsp_lvgl_start()。
 */
esp_err_t bsp_lcd_init(void)
{
    esp_err_t ret = ESP_OK;

    
    ret = bsp_display_new(); // 液晶屏驱动初始化
    lcd_set_color(0x0000); // 设置整屏背景黑色
    ret = esp_lcd_panel_disp_on_off(panel_handle, true); // 打开液晶屏显示
    ret = bsp_display_backlight_on(); // 打开背光显示

    return  ret;
}

/**
 * @brief 内部函数：初始化 LCD 并向 LVGL 注册显示设备。
 *
 * 在 bsp_display_new() 基础上额外配置 LVGL 显示端口：
 *   - buffer_size = BSP_LCD_H_RES x BSP_LCD_DRAW_BUF_HEIGHT（行缓冲模式）
 *   - double_buffer = true — 启用双缓冲，减少撕裂和 CPU 等待
 *   - buff_dma = true      — 缓冲区分配在 DMA 可访问的内部 RAM；
 *                            注意：buff_dma 与 buff_spiram 不可同时为 true
 *   - rotation: swap_xy=true / mirror_x=true — 与 bsp_display_new() 中
 *     硬件方向配置完全对齐，使 LVGL 坐标系与屏幕物理方向一致
 *
 * @return 成功返回 lv_disp_t*；失败返回 NULL。
 */
static lv_disp_t *bsp_display_lcd_init(void)
{
    /* 初始化液晶屏 */
    bsp_display_new(); // 液晶屏驱动初始化
    lcd_set_color(0xffff); // 设置整屏背景白色
    esp_lcd_panel_disp_on_off(panel_handle, true); // 打开液晶屏显示

    /* 液晶屏添加LVGL接口 */
    ESP_LOGD(TAG, "Add LCD screen");
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        .buffer_size = BSP_LCD_H_RES * BSP_LCD_DRAW_BUF_HEIGHT,   // LVGL缓存大小 
        .double_buffer = true, // 是否开启双缓存
        .hres = BSP_LCD_H_RES, // 液晶屏的宽
        .vres = BSP_LCD_V_RES, // 液晶屏的高
        .monochrome = false,  // 是否单色显示器
        /* Rotation的值必须和液晶屏初始化里面设置的 翻转 和 镜像 一样 */
        .rotation = {
            .swap_xy = true,  // 是否翻转
            .mirror_x = true, // x方向是否镜像
            .mirror_y = false, // y方向是否镜像
        },
        .flags = {
            .buff_dma = true,  // 是否使用DMA 注意：dma与spiram不能同时为true
            .buff_spiram = false, // 是否使用PSRAM 注意：dma与spiram不能同时为true
        }
    };

    return lvgl_port_add_disp(&disp_cfg);
}

/**
 * @brief 初始化 FT5x06 电容触摸屏。
 *
 * 触摸芯片通过 I2C 总线（共用 BSP I2C 主机）与主控通信：
 *   - 地址：FT5x06 默认 0x38（由宏 ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG 配置）
 *   - 速率：400 kHz Fast-mode
 *   - 中断脚：GPIO_NUM_NC（未用中断，采用轮询读坐标）
 *   - 重置脚：GPIO_NUM_NC（与 LCD 共用 RESET， bsp_display_new 已执行）
 *
 * 坐标变换（需与 LCD 方向一致）：
 *   x_max=BSP_LCD_V_RES(240), y_max=BSP_LCD_H_RES(320) 轴与像素坐标互换
 *   swap_xy=1, mirror_x=1, mirror_y=0 — 与 bsp_display_new() 方向对齐
 *
 * @param ret_touch [out] 成功时写入触摸句柄。
 * @return ESP_OK 或错误码。
 */
esp_err_t bsp_touch_new(esp_lcd_touch_handle_t *ret_touch)
{
    ESP_LOGI(TAG, "Starting touch screen initialization...");
    
    /* Initialize touch */
    esp_lcd_touch_config_t tp_cfg = {
        .x_max = BSP_LCD_V_RES,
        .y_max = BSP_LCD_H_RES,
        .rst_gpio_num = GPIO_NUM_NC, // Shared with LCD reset
        .int_gpio_num = GPIO_NUM_NC, 
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
            .swap_xy = 1,
            .mirror_x = 1,
            .mirror_y = 0,
        },
    };
    esp_lcd_panel_io_handle_t tp_io_handle = NULL;
    esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
    tp_io_config.scl_speed_hz = 400000;
    
    ESP_LOGI(TAG, "Creating touch screen I2C IO");
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(bsp_i2c_get_bus_handle(), &tp_io_config, &tp_io_handle), TAG, "");
    
    ESP_LOGI(TAG, "Creating FT5x06 touch screen driver");
    ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_ft5x06(tp_io_handle, &tp_cfg, ret_touch));
    
    ESP_LOGI(TAG, "Touch screen initialized successfully");
    return ESP_OK;
}

/**
 * @brief 内部函数：初始化触摸屏并向 LVGL 注册输入设备。
 *
 * 调用 bsp_touch_new() 获得触摸句柄，然后通过
 * lvgl_port_add_touch() 将其注册为 LVGL 输入设备。
 * LVGL 任务在每次刷新周期轮询触摸坐标，
 * 自动分发 LV_EVENT_PRESSED/RELEASED/CLICKED 等事件。
 *
 * @param disp LVGL 显示对象（由 bsp_display_lcd_init 返回）。
 * @return 成功返回 lv_indev_t*；失败返回 NULL。
 */
static lv_indev_t *bsp_display_indev_init(lv_disp_t *disp)
{
    /* 初始化触摸屏 */
    ESP_ERROR_CHECK(bsp_touch_new(&tp));
    assert(tp);

    /* 添加LVGL接口 */
    const lvgl_port_touch_cfg_t touch_cfg = {
        .disp = disp,
        .handle = tp,
    };

    return lvgl_port_add_touch(&touch_cfg);
}

/**
 * @brief 完整启动 LVGL + LCD + 触摸屏（主入口）。
 *
 * 对外公开的一键初始化函数，顺序执行：
 *   1. lvgl_port_init()          初始化 LVGL 库并创建后台刷新任务
 *      任务栈扩大到 8192 B（默认 4096 不够 BMP 文件 I/O 使用）
 *   2. bsp_display_lcd_init()    SPI/ST7789/LVGL 显示设备注册
 *   3. bsp_display_indev_init()  FT5x06/LVGL 触摸输入设备注册
 *   4. bsp_display_backlight_on() 点亮背光
 *
 * 调用完此函数后可直接使用全部 LVGL API（lv_label_create 等）。
 */
void bsp_lvgl_start(void)
{
    /* 初始化LVGL */
    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_cfg.task_stack = 8192;  /* 扩大栈：默认 4096 不足以支撑 BMP 文件 I/O */
    lvgl_port_init(&lvgl_cfg);

    /* 初始化液晶屏 并添加LVGL接口 */
    disp = bsp_display_lcd_init();

    /* 初始化触摸屏 并添加LVGL接口 */
    disp_indev = bsp_display_indev_init(disp);

    /* 打开液晶屏背光 */
    bsp_display_backlight_on();

}

/**
 * @brief 将内存中的 RGB565 图像数据渲染到 LCD 指定矩形区域。
 *
 * 工作流程：
 *   1. 计算像素字节数 = (x_end-x_start) x (y_end-y_start) x 2
 *   2. 在 PSRAM 申请缓冲区（MALLOC_CAP_SPIRAM），避免占用内部 RAM
 *   3. memcpy 将 gImage 数据拷入（不修改原始数据）
 *   4. esp_lcd_panel_draw_bitmap() DMA 推送到 ST7789
 *   5. heap_caps_free() 释放临时缓冲区
 *
 * @note 函数名拼写为 "pictrue"（项目历史原因保留）。
 * @param x_start 矩形左边 x 坐标（包含）。
 * @param y_start 矩形上边 y 坐标（包含）。
 * @param x_end   矩形右边 x 坐标（不含，遵从 ESP-IDF LCD 约定）。
 * @param y_end   矩形下边 y 坐标（不含）。
 * @param gImage  RGB565 格式的像素数据指针。
 */
void lcd_draw_pictrue(int x_start, int y_start, int x_end, int y_end, const unsigned char *gImage)
{
    // 分配内存 分配了需要的字节大小 且指定在外部SPIRAM中分配
    size_t pixels_byte_size = (x_end - x_start)*(y_end - y_start) * 2;
    uint16_t *pixels = (uint16_t *)heap_caps_malloc(pixels_byte_size, MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
    if (NULL == pixels)
    {
        ESP_LOGE(TAG, "Memory for bitmap is not enough");
        return;
    }
    memcpy(pixels, gImage, pixels_byte_size);  // 把图片数据拷贝到内存
    esp_lcd_panel_draw_bitmap(panel_handle, x_start, y_start, x_end, y_end, (uint16_t *)pixels); // 显示整张图片数据
    heap_caps_free(pixels);  // 释放内存
}

/**
 * @brief 用指定颜色填充整个 LCD 屏幕（320x240 RGB565 全屏刷色）。
 *
 * 实现策略（节省内存）：
 *   - 仅分配一行缓冲区（320x2 = 640 B），在 PSRAM 申请
 *   - 将该行全部填充为指定色値
 *   - 循环 240 次，每次 draw_bitmap 刷一行（y 坐标递增）
 *   - 最终释放缓冲区
 *
 * 典型用途：
 *   bsp_lcd_init()         -> lcd_set_color(0x0000) 全屏默色防白屏闪烁
 *   bsp_display_lcd_init() -> lcd_set_color(0xFFFF) 全屏白（LVGL 背景）
 *
 * @param color RGB565 颜色値（0x0000=黑, 0xFFFF=白, 0xF800=红）。
 */
void lcd_set_color(uint16_t color)
{
    // 分配内存 这里分配了液晶屏一行数据需要的大小
    uint16_t *buffer = (uint16_t *)heap_caps_malloc(BSP_LCD_H_RES * sizeof(uint16_t), MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
    
    if (NULL == buffer)
    {
        ESP_LOGE(TAG, "Memory for bitmap is not enough");
    }
    else
    {
        for (size_t i = 0; i < BSP_LCD_H_RES; i++) // 给缓存中放入颜色数据
        {
            buffer[i] = color;
        }
        for (int y = 0; y < 240; y++) // 显示整屏颜色
        {
            esp_lcd_panel_draw_bitmap(panel_handle, 0, y, 320, y+1, buffer);
        }
        free(buffer); // 释放内存
    }
}
/***************    LCD显示屏 ↑   *************************/
/***********************************************************/



/***********************************************************/
/****************    摄像头 ↓   ****************************/
#if CAMERA_EN
/* ================================================================
 * 摄像头驱动说明（GC0308 DVP 接口）
 * ================================================================
 * 接口类型：DVP（并行数字视频接口） 8位数据总线 (D0~D7)
 *   + XCLK（主时钟输入） + PCLK（像素时钟输出）
 *   + VSYNC（帧同步） + HREF（行同步）
 *
 * SCCB 配置接口：
 *   pin_sccb_sda = -1  表示复用已初始化的 I2C 总线（I2C0）
 *   sccb_i2c_port = 0  指定使用 I2C port 0
 *   esp32-camera 驱动直接共享 bsp_i2c_init() 创建的总线，避免引脚冲突。
 *
 * 采集参数：
 *   frame_size   = FRAMESIZE_QVGA    320x240 分辨率
 *   pixel_format = PIXFORMAT_RGB565  每像素 2 字节，直接对应 LCD 格式
 *   fb_count     = 3                 三帧缓冲区（GRAB_LATEST 策略需要）
 *   fb_location  = CAMERA_FB_IN_PSRAM 帧缓冲分配在 PSRAM（每帧 150 KB）
 *   grab_mode    = CAMERA_GRAB_LATEST 队列满时自动丢弃最旧帧保留最新帧
 *
 * GC0308 镜像设置：
 *   set_hmirror(1) — 水平镜像，使前置摄像头画面与用户视角一致
 * ================================================================
 */
static QueueHandle_t xQueueLCDFrame = NULL;   /* LCD 帧显示队列：摄像头任务→LCD任务 */

/**
 * @brief 初始化摄像头硬件（GC0308 DVP）并配置采集参数。
 *
 * 调用此函数前需确保：
 *   - bsp_i2c_init() 已完成（SCCB 共用 I2C 总线）
 *   - dvp_pwdn(0) 已执行（关闭 PWDN，上电摄像头）
 *
 * 成功后可调用 esp_camera_fb_get() / esp_camera_fb_return() 采集帧。
 */
void bsp_camera_init(void)
{
    ESP_LOGI(TAG, "Starting camera initialization...");
    
    dvp_pwdn(0); // 打开摄像头

    camera_config_t config;
    config.ledc_channel = LEDC_CHANNEL_1;  // LEDC通道选择  用于生成XCLK时钟 但是S3不用
    config.ledc_timer = LEDC_TIMER_1; // LEDC timer选择  用于生成XCLK时钟 但是S3不用
    config.pin_d0 = CAMERA_PIN_D0;
    config.pin_d1 = CAMERA_PIN_D1;
    config.pin_d2 = CAMERA_PIN_D2;
    config.pin_d3 = CAMERA_PIN_D3;
    config.pin_d4 = CAMERA_PIN_D4;
    config.pin_d5 = CAMERA_PIN_D5;
    config.pin_d6 = CAMERA_PIN_D6;
    config.pin_d7 = CAMERA_PIN_D7;
    config.pin_xclk = CAMERA_PIN_XCLK;
    config.pin_pclk = CAMERA_PIN_PCLK;
    config.pin_vsync = CAMERA_PIN_VSYNC;
    config.pin_href = CAMERA_PIN_HREF;
    config.pin_sccb_sda = -1;   // 这里写-1 表示使用已经初始化的I2C接口
    config.pin_sccb_scl = CAMERA_PIN_SIOC;
    config.sccb_i2c_port = 0;
    config.pin_pwdn = CAMERA_PIN_PWDN;
    config.pin_reset = CAMERA_PIN_RESET;
    config.xclk_freq_hz = XCLK_FREQ_HZ;
    config.pixel_format = PIXFORMAT_RGB565;
    config.frame_size = FRAMESIZE_QVGA;
    config.jpeg_quality = 12;
    config.fb_count = 3;
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.grab_mode = CAMERA_GRAB_LATEST;
    
    ESP_LOGI(TAG, "Camera config: sccb_i2c_port=%d, pin_sccb_sda=%d, pin_sccb_scl=%d", config.sccb_i2c_port, config.pin_sccb_sda, config.pin_sccb_scl);

    // camera init
    esp_err_t err = esp_camera_init(&config); // 配置上面定义的参数
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Camera init failed with error 0x%x", err);
        return;
    }

    sensor_t *s = esp_camera_sensor_get(); // 获取摄像头型号

    if (s->id.PID == GC0308_PID) {
        s->set_hmirror(s, 1);  // 这里控制摄像头镜像 写1镜像 写0不镜像
    }
}

int camera_lcd_flag = 0;   /* 摄像头→LCD 预览开关：1=运行，0=停止 */

/**
 * @brief LCD 帧显示任务（运行在 Core 0）。
 *
 * 循环从 xQueueLCDFrame 队列接收帧指针，
 * 调用 esp_lcd_panel_draw_bitmap() 将 RGB565 数据推送到 ST7789，
 * 然后立即归还帧缓冲 esp_camera_fb_return()。
 *
 * @note 挂载到 Core 0，与 LVGL 刷新任务竞争，
 *       实际使用时确保 camera_lcd_flag=0 时退出，避免与 LVGL 冲突。
 */
static void task_process_lcd(void *arg)
{
    camera_fb_t *frame = NULL;

    while (camera_lcd_flag)
    {
        if (xQueueReceive(xQueueLCDFrame, &frame, portMAX_DELAY))
        {
            esp_lcd_panel_draw_bitmap(panel_handle, 0, 0, frame->width, frame->height, (uint16_t *)frame->buf);
            esp_camera_fb_return(frame);
        }
    }
}

/**
 * @brief 摄像头采集任务（运行在 Core 1）。
 *
 * 循环调用 esp_camera_fb_get() 获取最新帧，
 * 通过 xQueueSend() 发送到 xQueueLCDFrame 交由 LCD 任务显示。
 * GRAB_LATEST 模式下驱动层自动丢弃过期帧，此处只负责转发。
 *
 * @note 挂载到 Core 1，DVP DMA 与 SPI DMA 在不同核心运行避免带宽竞争。
 */
static void task_process_camera(void *arg)
{
    while (camera_lcd_flag)
    {
        camera_fb_t *frame = esp_camera_fb_get();
        if (frame)
            xQueueSend(xQueueLCDFrame, &frame, portMAX_DELAY);
    }
}

/**
 * @brief 启动摄像头→LCD 实时预览流水线。
 *
 * 创建两个 FreeRTOS 任务形成生产者-消费者模型：
 *   - task_process_camera (Core 1, 优先级 5) — 摄像头采集，帧入队
 *   - task_process_lcd    (Core 0, 优先级 5) — 出队后推送 LCD
 *   - 队列深度 = 2（允许一帧在途，防止采集阻塞）
 *
 * 调用后实时画面将持续刷新到 LCD，直到 camera_lcd_flag 被置 0。
 */
void app_camera_lcd(void)
{
    camera_lcd_flag = 1;
    xQueueLCDFrame = xQueueCreate(2, sizeof(camera_fb_t *));
    xTaskCreatePinnedToCore(task_process_camera, "task_process_camera", 2 * 1024, NULL, 5, NULL, 1);
    xTaskCreatePinnedToCore(task_process_lcd, "task_process_lcd", 2 * 1024, NULL, 5, NULL, 0);
}

#endif
/********************    摄像头 ↑   *************************/
/***********************************************************/


/***********************************************************/
/***************    SPIFFS文件系统 ↓   *********************/

/**
 * @brief 挂载 SPIFFS 文件系统（存储只读资源文件）。
 *
 * 分区配置：
 *   base_path       = SPIFFS_BASE（宏定义 "/spiffs"）
 *   partition_label = "storage"（对应 partitions.csv 中的标签）
 *   max_files       = 5（同时打开的最大文件数）
 *   format_if_mount_failed = false
 *     挂载失败时不自动格式化，防止误清空字库/资源数据
 *
 * 挂载成功后打印分区总容量和已用容量。
 * @return ESP_OK 或错误码。
 */
esp_err_t bsp_spiffs_mount(void)
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path = SPIFFS_BASE,
        .partition_label = "storage",
        .max_files = 5,
        .format_if_mount_failed = false,
    };

    esp_err_t ret_val = esp_vfs_spiffs_register(&conf);

    ESP_ERROR_CHECK(ret_val);

    size_t total = 0, used = 0;
    ret_val = esp_spiffs_info(conf.partition_label, &total, &used);
    if (ret_val != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get SPIFFS partition information (%s)", esp_err_to_name(ret_val));
    } else {
        ESP_LOGI(TAG, "Partition size: total: %d, used: %d", total, used);
    }

    return ret_val;
}

/***************    SPIFFS文件系统 ↑  *********************/
/**********************************************************/


/***********************************************************/
/*********************    SD卡  ↓   *********************/
sdmmc_card_t *sdmmc_card = NULL;   /* SD 卡设备句柄，全局可见（供 sdcard_service 访问） */

/**
 * @brief 挂载 SD 卡到 FAT 文件系统。
 *
 * 硬件接口：SDMMC 外设（1线模式）
 *
 * 关键配置说明：
 *   format_if_mount_failed = false     挂载失败不格式化（保护用户数据）
 *   max_files              = 5         最多允许5个并发文件描述符
 *   allocation_unit_size   = 32 KB     大分配单元减少碎片，提升顺序写速度
 *                                      对 AVI 视频录制场景尤其重要
 *
 *   sdmmc_host.max_freq_khz = SDMMC_FREQ_HIGHSPEED (40 MHz)
 *   slot_config.width  = 1             仅使用 DAT0 单数据线（节省引脚）
 *   SDMMC_SLOT_FLAG_INTERNAL_PULLUP    开启内部弱上拉（无需外部电阵）
 *
 * 挂载成功后可通过 SD_MOUNT_POINT（"/sdcard"）路径读写文件。
 * @return ESP_OK 或 sdmmc 错误码。
 */
esp_err_t bsp_sdcard_mount(void)
{
    ESP_LOGI(TAG, "Mounting SD card");
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,  // 加载不成功是否需要格式化
        .max_files = 5,                   // 最大文件数
        .allocation_unit_size = 32 * 1024  // 增加到32KB以提高性能
    };

    sdmmc_host_t sdmmc_host = SDMMC_HOST_DEFAULT(); // SDMMC主机接口配置
    // 尝试使用更高频率
    sdmmc_host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    
    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT(); // SDMMC插槽配置
    slot_config.width = 1;  // 设置为1线SD模式，如果硬件支持可以改为4
    slot_config.clk = SD_CLK_IO; 
    slot_config.cmd = SD_CMD_IO;
    slot_config.d0 = SD_DAT0_IO;
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP; // 打开内部上拉电阻

    ESP_LOGI(TAG, "Mounting filesystem Starting");

    esp_err_t ret = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &sdmmc_host, &slot_config, &mount_config, &sdmmc_card);

    return ret;
}

/**
 * @brief 安全卸载 SD 卡（刷新缓存后断开文件系统）。
 *
 * 在拔卡或进入低功耗前调用，确保 FAT 目录项和缓冲数据已写入 SD。
 * 调用后 sdmmc_card 句柄失效，重新使用需重新调用 bsp_sdcard_mount()。
 */
esp_err_t bsp_sdcard_unmount(void)
{
    return esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, sdmmc_card);
}
/**********************    SD卡 ↑  ************************/
/**********************************************************/



/***********************************************************/
/*********************    音频 ↓   *************************/
/* ================================================================
 * 音频子系统架构说明（双 Codec 方案）
 * ================================================================
 * 硬件拓扑：
 *
 *   ESP32-S3 I2S0 (TDM/STD 模式)
 *       |
 *       |- DOUT -> ES8311 DAC -> 功放 PA (GPIO_PWR_CTRL) -> 扬声器
 *       '- DIN  <- ES7210 ADC <- 4路麦克风 (MIC1~MIC4 TDM 时分复用)
 *
 * I2S 参数（初始化默认値）：
 *   采样率：16000 Hz（ESP-SR 语音识别要求）
 *   位深：  32 bit per slot（ES7210 输出 TDM，内部用 16 bit 有效位）
 *   通道：  立体声 STEREO
 *   模式：  STD Philips（标准 I2S 左对齐时序）
 *
 * esp_codec_dev 框架层次：
 *   esp_codec_dev_handle_t
 *     |- audio_codec_if_t       芯片寄存器控制（es8311 / es7210 codec 驱动）
 *     |- audio_codec_ctrl_if_t  I2C 控制总线接口
 *     '- audio_codec_data_if_t  I2S 数据总线接口（共享 same i2s_data_if）
 *
 * 使用流程：
 *   bsp_codec_init()
 *     |- bsp_audio_codec_speaker_init()    -> play_dev_handle
 *     '- bsp_audio_codec_microphone_init() -> record_dev_handle
 *   bsp_i2s_write(buf, len)         播放 PCM
 *   bsp_get_feed_data(is_raw, buf)   读 4ch 麦克风数据（可重排为 3ch）
 * ================================================================
 */
static esp_codec_dev_handle_t play_dev_handle;    /* ES8311 扬声器设备句柄 */
static esp_codec_dev_handle_t record_dev_handle;  /* ES7210 麦克风设备句柄 */

static i2s_chan_handle_t i2s_tx_chan = NULL;  /* I2S 发送通道（→ ES8311 DAC） */
static i2s_chan_handle_t i2s_rx_chan = NULL;  /* I2S 接收通道（← ES7210 ADC） */
static const audio_codec_data_if_t *i2s_data_if = NULL;  /* I2S 数据接口（两个 codec 共享） */

/**
 * @brief 初始化 I2S 外设并创建 esp_codec 数据接口。
 *
 * 此函数是音频底层初始化，bsp_audio_codec_speaker_init() 和
 * bsp_audio_codec_microphone_init() 均会在首次调用时自动触发它（幂等保护）。
 *
 * 主要步骤：
 *   1. i2s_new_channel()           创建 I2S TX + RX 双通道
 *      auto_clear = true           DMA 缓冲区历史数据自动清零，防止杂音
 *   2. i2s_channel_init_std_mode() 配置 STD Philips 时序
 *      16000 Hz 采样率 / 32 bit 位深 / STEREO
 *   3. i2s_channel_enable()        使能 TX 和 RX 通道
 *   4. audio_codec_new_i2s_data()  创建 esp_codec 数据抽象层
 *
 * @return ESP_OK 或 I2S 错误码。
 */
esp_err_t bsp_audio_init(void)
{
    esp_err_t ret = ESP_FAIL;
    if (i2s_tx_chan && i2s_rx_chan) {
        /* Audio was initialized before */
        return ESP_OK;
    }

    /* Setup I2S peripheral */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(BSP_I2S_NUM, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true; // Auto clear the legacy data in the DMA buffer
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &i2s_tx_chan, &i2s_rx_chan));

    /* Setup I2S channels */
    const i2s_std_config_t std_cfg_default = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(16000),   // 采样率16000
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(32, I2S_SLOT_MODE_STEREO),  // 32位 2通道
        .gpio_cfg = { 
            .mclk = GPIO_I2S_MCLK, 
            .bclk = GPIO_I2S_SCLK, 
            .ws   = GPIO_I2S_LRCK, 
            .dout = GPIO_I2S_DOUT, 
            .din  = GPIO_I2S_SDIN,
        },
    };

    if (i2s_tx_chan != NULL) {
        ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(i2s_tx_chan, &std_cfg_default), err, TAG, "I2S channel initialization failed");
        ESP_GOTO_ON_ERROR(i2s_channel_enable(i2s_tx_chan), err, TAG, "I2S enabling failed");
    }
    if (i2s_rx_chan != NULL) {
        ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(i2s_rx_chan, &std_cfg_default), err, TAG, "I2S channel initialization failed");
        ESP_GOTO_ON_ERROR(i2s_channel_enable(i2s_rx_chan), err, TAG, "I2S enabling failed");
    }

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = BSP_I2S_NUM,
        .rx_handle = i2s_rx_chan,
        .tx_handle = i2s_tx_chan,
    };
    i2s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    if (i2s_data_if == NULL) {   
        goto err;
    }   

    return ESP_OK;

err:
    if (i2s_tx_chan) {
        i2s_del_channel(i2s_tx_chan);
    }
    if (i2s_rx_chan) {
        i2s_del_channel(i2s_rx_chan);
    }

    return ret;
}

/**
 * @brief 初始化 ES8311 DAC 音频输出通路（扬声器）。
 *
 * 初始化链（从底层到顶层）：
 *   1. bsp_audio_init()            确保 I2S 和 i2s_data_if 已就绪
 *   2. audio_codec_new_gpio()      创建 GPIO 控制接口（功放使能引脚）
 *   3. audio_codec_new_i2c_ctrl()  在 BSP I2C 总线创建 ES8311 控制接口
 *      地址：ES8311_CODEC_DEFAULT_ADDR (0x18)
 *   4. es8311_codec_new()          创建 ES8311 芯片驱动
 *      - codec_mode = DAC        仅输出模式
 *      - pa_pin = GPIO_PWR_CTRL  高电平使能功放
 *      - master_mode = false     I2S 从设，时钟由 ESP32-S3 提供
 *      - use_mclk = true         使用 MCLK 引脚输入主时钟
 *   5. esp_codec_dev_new()         绑定芯片驱动 + I2S，返回设备句柄
 *
 * @return esp_codec_dev_handle_t 扬声器设备句柄，NULL 表示失败。
 */
esp_codec_dev_handle_t bsp_audio_codec_speaker_init(void)
{
    ESP_LOGI(TAG, "Starting audio codec speaker initialization...");
    
    if (i2s_data_if == NULL) {
        /* Configure I2S peripheral and Power Amplifier */
        ESP_LOGI(TAG, "Initializing I2S peripheral...");
        ESP_ERROR_CHECK(bsp_audio_init());
    }
    assert(i2s_data_if);

    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();

    ESP_LOGI(TAG, "Creating I2C control interface for ES8311 codec");
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = BSP_I2C_NUM,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = bsp_i2c_get_bus_handle(),
    };
    const audio_codec_ctrl_if_t *i2c_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    assert(i2c_ctrl_if);
    ESP_LOGI(TAG, "I2C control interface created successfully");

    esp_codec_dev_hw_gain_t gain = {
        .pa_voltage = 5.0,
        .codec_dac_voltage = 3.3,
    };

    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = i2c_ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = GPIO_PWR_CTRL,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = gain,
    };
    const audio_codec_if_t *es8311_dev = es8311_codec_new(&es8311_cfg);
    assert(es8311_dev);

    esp_codec_dev_cfg_t codec_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = es8311_dev,
        .data_if = i2s_data_if,
    };
    return esp_codec_dev_new(&codec_dev_cfg);
}

/**
 * @brief 初始化 ES7210 ADC 音频输入通路（4 路麦克风）。
 *
 * 初始化链：
 *   1. bsp_audio_init()            确保 I2S 外设就绪
 *   2. audio_codec_new_i2c_ctrl()  创建 ES7210 I2C 控制接口
 *      地址：0x82（ES7210 默认地址）
 *   3. es7210_codec_new()          创建 ES7210 芯片驱动
 *      - mic_selected = MIC1|MIC2|MIC3|MIC4 开启全部 4 路麦克风输入
 *        MIC1: TDM slot 0 / MIC2: slot 1 / MIC3: slot 2 / MIC4: slot 3
 *   4. esp_codec_dev_new(DEV_TYPE_IN) 绑定驱动 + 数据接口
 *
 * @note ES7210 在 I2S 帧内以 TDM 方式输出 4 路 16bit 采样，
 *       每次 esp_codec_dev_read() 读到的是 4ch 交错数据（见 bsp_get_feed_data）。
 *
 * @return esp_codec_dev_handle_t 麦克风设备句柄，NULL 表示失败。
 */
esp_codec_dev_handle_t bsp_audio_codec_microphone_init(void)
{
    ESP_LOGI(TAG, "Starting audio codec microphone initialization...");
    
    if (i2s_data_if == NULL) {
        /* Configure I2S peripheral and Power Amplifier */
        ESP_LOGI(TAG, "Initializing I2S peripheral...");
        ESP_ERROR_CHECK(bsp_audio_init());
    }
    assert(i2s_data_if);

    ESP_LOGI(TAG, "Creating I2C control interface for ES7210 codec");
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = BSP_I2C_NUM,
        .addr = 0x82,
        .bus_handle = bsp_i2c_get_bus_handle(),
    };
    const audio_codec_ctrl_if_t *i2c_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    assert(i2c_ctrl_if);
    ESP_LOGI(TAG, "I2C control interface created successfully");

    es7210_codec_cfg_t es7210_cfg = {
        .ctrl_if = i2c_ctrl_if,
        .mic_selected = ES7120_SEL_MIC1 | ES7120_SEL_MIC2 | ES7120_SEL_MIC3 | ES7120_SEL_MIC4,
    };
    const audio_codec_if_t *es7210_dev = es7210_codec_new(&es7210_cfg);
    assert(es7210_dev);

    esp_codec_dev_cfg_t codec_es7210_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = es7210_dev,
        .data_if = i2s_data_if,
    };
    return esp_codec_dev_new(&codec_es7210_dev_cfg);
}

/**
 * @brief 重新配置音频采样率 / 位深 / 通道数（热切换）。
 *
 * 先关闭两个 codec 设备（flush 缓冲数据），円以新参数重新打开。
 * 并恢复麦克风增益 CODEC_DEFAULT_ADC_VOLUME。
 *
 * 典型场景：
 *   开机默认 16000 Hz 语音识别；播放 MP3 时切换到 44100 Hz / 16bit;
 *   录制 AVI 同步音轨时使用 22050 Hz。
 *
 * @param rate     采样率 Hz（16000 / 44100 等）。
 * @param bits_cfg 位深（16 或 32）。
 * @param ch       通道模式（STEREO 或 MONO）。
 * @return ESP_OK 或错误码。
 */
esp_err_t bsp_codec_set_fs(uint32_t rate, uint32_t bits_cfg, i2s_slot_mode_t ch)
{
    esp_err_t ret = ESP_OK;

    esp_codec_dev_sample_info_t fs = {
        .sample_rate = rate,
        .channel = ch,
        .bits_per_sample = bits_cfg,
    };
    
    if (play_dev_handle) {
        ret = esp_codec_dev_close(play_dev_handle);
    }
    if (record_dev_handle) {
        ret |= esp_codec_dev_close(record_dev_handle);
        ret |= esp_codec_dev_set_in_gain(record_dev_handle, CODEC_DEFAULT_ADC_VOLUME);
    }

    if (play_dev_handle) {
        ret |= esp_codec_dev_open(play_dev_handle, &fs);
    }
    if (record_dev_handle) {
        ret |= esp_codec_dev_open(record_dev_handle, &fs);
    }
    return ret;
}

/**
 * @brief 音频子系统总初始化（扬声器 + 麦克风 + 默认采样率）。
 *
 * 顺序完成：
 *   1. bsp_audio_codec_speaker_init()    -> play_dev_handle
 *   2. bsp_audio_codec_microphone_init() -> record_dev_handle
 *   3. bsp_codec_set_fs(16000, 16, STEREO) 设置默认采样率
 *   4. esp_codec_dev_set_out_vol(VOLUME_DEFAULT=80) 默认音量
 *
 * @return ESP_OK。
 */
esp_err_t bsp_codec_init(void)
{
    play_dev_handle = bsp_audio_codec_speaker_init();
    assert((play_dev_handle) && "play_dev_handle not initialized");

    record_dev_handle = bsp_audio_codec_microphone_init();
    assert((record_dev_handle) && "record_dev_handle not initialized");

    bsp_codec_set_fs(CODEC_DEFAULT_SAMPLE_RATE, CODEC_DEFAULT_BIT_WIDTH, CODEC_DEFAULT_CHANNEL);
    esp_codec_dev_set_out_vol(play_dev_handle, VOLUME_DEFAULT);

    return ESP_OK;
}

/**
 * @brief 向扬声器推送 PCM 音频数据（阻塞写）。
 *
 * 封装 esp_codec_dev_write()，适配 ESP-ADF 风格的接口。
 * PCM 数据通过 I2S DMA 传输到 ES8311 DAC。
 *
 * @param audio_buffer PCM 数据指针（s16le 格式）。
 * @param len          要写入的字节数。
 * @param bytes_written [out] 实际写入字节数。
 * @param timeout_ms   超时毫秒数（当前实现忽略）。
 * @return ESP_OK 或错误码。
 */
esp_err_t bsp_i2s_write(void *audio_buffer, size_t len, size_t *bytes_written, uint32_t timeout_ms)
{
    esp_err_t ret = ESP_OK;
    ret = esp_codec_dev_write(play_dev_handle, audio_buffer, len);
    *bytes_written = len;
    return ret;
}

/**
 * @brief 设置扬声器静音状态。
 *
 * 通过 I2C 写 ES8311 寄存器实现软件静音（DAC 输出置零），
 * 不影响 I2S 数据流。
 *
 * @param enable true=静音，false=取消静音。
 * @return ESP_OK 或错误码。
 */
esp_err_t bsp_codec_mute_set(bool enable)
{
    esp_err_t ret = ESP_OK;
    ret = esp_codec_dev_set_out_mute(play_dev_handle, enable);
    return ret;
}

/**
 * @brief 设置扬声器输出音量（0~100）。
 *
 * 线性映射到 ES8311 内部数字增益寄存器。
 * 0=最小增益（约-96 dB），100=最大增益（0 dB）。
 *
 * @param volume     目标音量 [0, 100]。
 * @param volume_set [out] 实际设置音量（当前未赋値，调用方勿依赖）。
 * @return ESP_OK 或错误码。
 */
esp_err_t bsp_codec_volume_set(int volume, int *volume_set)
{
    esp_err_t ret = ESP_OK;
    float v = volume;
    ret = esp_codec_dev_set_out_vol(play_dev_handle, (int)v);
    return ret;
}

/**
 * @brief 返回送入语音识别模型的 MIC 通道数。
 *
 * 返回完 ADC_I2S_CHANNEL（定义为 3），
 * 对应重排后的 3 通道数据：MIC1 / MIC2 / REF。
 * ESP-SR WakeNet / MultiNet 要求此值为 3。
 *
 * @return MIC 有效通道数（= ADC_I2S_CHANNEL = 3）。
 */
int bsp_get_feed_channel(void)
{
    return ADC_I2S_CHANNEL;
}

/**
 * @brief 从 ES7210 读取麦克风 PCM 数据，可选按模型需求重排通道顺序。
 *
 * ES7210 通过 I2S TDM 在 1 个帧内交织输出 4 路采样：
 *   slot 0: MIC1（正面主麦克风）
 *   slot 1: MIC2（侧面麦克风）
 *   slot 2: MIC3（另一路）
 *   slot 3: MIC4（另一路）
 *
 * ESP-SR 语音识别模型要求 3 通道输入：
 *   ch0: MIC1        — 主拾音通道
 *   ch1: MIC4(slot3) — 阵列第二路
 *   ch2: REF         — 回声消除参考信号
 *
 * 数据重排算法（is_get_raw_channel=false 时执行）：
 *   原始 4ch 布局（每 4 个 int16_t 为一个采样点）：
 *     buffer[4i+0] = MIC1 (REF)
 *     buffer[4i+1] = MIC2
 *     buffer[4i+2] = MIC3
 *     buffer[4i+3] = MIC4
 *
 *   重排后 3ch 布局：
 *     buffer[3i+0] = buffer[4i+1] (MIC2)
 *     buffer[3i+1] = buffer[4i+3] (MIC4)
 *     buffer[3i+2] = buffer[4i+0] (REF = MIC1 原始値)
 *
 *   原地重排（in-place），因为 3i < 4i ，写入位置始终在读取位置之前。
 *
 * @param is_get_raw_channel  true=返回原始 4ch（用于直接录音）;
 *                            false=返回重排后 3ch（用于语音识别）。
 * @param buffer      [in/out] PCM 数据缓冲区。
 * @param buffer_len  缓冲区字节数（需为 4ch 采样帧大小的整数倍）。
 * @return ESP_OK 或错误码。
 */
esp_err_t bsp_get_feed_data(bool is_get_raw_channel, int16_t *buffer, int buffer_len)
{
    esp_err_t ret = ESP_OK;
    
    int audio_chunksize = buffer_len / (sizeof(int16_t) * ADC_I2S_CHANNEL);

    ret = esp_codec_dev_read(record_dev_handle, (void *)buffer, buffer_len);
    
    if (!is_get_raw_channel) {
        for (int i = 0; i < audio_chunksize; i++) {
            int16_t ref = buffer[4 * i + 0];
            buffer[3 * i + 0] = buffer[4 * i + 1];
            buffer[3 * i + 1] = buffer[4 * i + 3];
            buffer[3 * i + 2] = ref;
        }
    }

    return ret;
}

/**
 * @brief 开机提示音播放任务（当前为 stub 实现）。
 *
 * 原设计：
 *   通过 I2S 将 Flash 中嵌入的 PCM 音频（sword_pcm.S 嵌入段）
 *   写入 ES8311 DAC 播放开机音效（约 2 秒），
 *   播放完毕置位 START_MUSIC_COMPLETED 事件位，通知主任务继续。
 *
 * 当前状态：实际播放代码被 #if 0 禁用，
 *   任务体直接设置事件位后退出（跳过开机音乐）。
 *
 * 嵌入资源链接符：
 *   _binary_sword_pcm_start / _binary_sword_pcm_end
 *   由 CMakeLists EMBED_FILES 指令将 sword.pcm 编译为只读段。
 */
extern EventGroupHandle_t my_event_group;

extern const uint8_t music_pcm_start[] asm("_binary_sword_pcm_start");
extern const uint8_t music_pcm_end[]   asm("_binary_sword_pcm_end");

static const char err_reason[][30] = {"input param is invalid",
                                      "operation timeout"
                                     };

void power_music_task(void *pvParameters)
{
    esp_err_t ret = ESP_OK;
    size_t bytes_write = 0;
    uint8_t *data_ptr = (uint8_t *)music_pcm_start;
#if 0
    // /* (Optional) Disable TX channel and preload the data before enabling the TX channel,
    //  * so that the valid data can be transmitted immediately */
    // ESP_ERROR_CHECK(i2s_channel_disable(i2s_tx_chan));
    // ESP_ERROR_CHECK(i2s_channel_preload_data(i2s_tx_chan, data_ptr, music_pcm_end - data_ptr, &bytes_write));
    // data_ptr += bytes_write;  // Move forward the data pointer

    // /* Enable the TX channel */
    // ESP_ERROR_CHECK(i2s_channel_enable(i2s_tx_chan));
    
    // pa_en(1);  // 打开音频输出
    // /* Write music to earphone */
    // ret = i2s_channel_write(i2s_tx_chan, data_ptr, music_pcm_end - data_ptr, &bytes_write, portMAX_DELAY);
    // if (ret != ESP_OK) {
    //     /* Since we set timeout to 'portMAX_DELAY' in 'i2s_channel_write'
    //         so you won't reach here unless you set other timeout value,
    //         if timeout detected, it means write operation failed. */
    //     ESP_LOGE(TAG, "[music] i2s write failed, %s", err_reason[ret == ESP_ERR_TIMEOUT]);
    //     abort();
    // }
    // if (bytes_write > 0) {
    //     ESP_LOGI(TAG, "[music] i2s music played, %d bytes are written.", bytes_write);
    // } else {
    //     ESP_LOGE(TAG, "[music] i2s music play failed.");
    //     abort();
    // }

    // pa_en(0);  // 关闭音频输出

#endif

    xEventGroupSetBits(my_event_group, START_MUSIC_COMPLETED);

    vTaskDelete(NULL);
}

/*********************    音频 ↑   *************************/
/***********************************************************/


