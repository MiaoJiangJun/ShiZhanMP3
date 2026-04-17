/**
 * @file esp32_s3_szp.h
 * @brief 板级支持包（BSP）头文件 — ESP32-S3 手持设备
 *
 * ## 硬件资源概览
 *
 *   ┌──────────────────────────────────────────────────────────────────┐
 *   │  ESP32-S3 手持设备硬件组件清单                                    │
 *   ├─────────────────┬────────────────────────────────────────────────┤
 *   │ 组件            │ 接口 / 芯片                                      │
 *   ├─────────────────┼────────────────────────────────────────────────┤
 *   │ LCD显示屏        │ ST7789 (RGB565, 320×240) via SPI3 @80MHz        │
 *   │ 触摸屏           │ FT5x06 (电容式, I2C @400kHz)                    │
 *   │ 摄像头           │ GC0308 DVP (RGB565/JPEG, QVGA=320×240)          │
 *   │ 音频扬声器        │ ES8311 DAC (I2C控制, I2S_NUM_1 数据)            │
 *   │ 音频麦克风        │ ES7210 ADC 四声道 (I2C控制, I2S_NUM_1 数据)     │
 *   │ 功放使能          │ PCA9557 GPIO扩展芯片 PA_EN 引脚                 │
 *   │ 姿态传感器        │ QMI8658 六轴IMU (I2C @100kHz, 加速度+陀螺仪)   │
 *   │ IO扩展           │ PCA9557 (I2C, 控制LCD_CS/PA_EN/DVP_PWDN)        │
 *   │ SD卡             │ SDMMC (1线模式, GPIO47/48/21)                    │
 *   │ SPIFFS闪存       │ 片内SPI Flash 分区 "storage"                    │
 *   └─────────────────┴────────────────────────────────────────────────┘
 *
 * ## GPIO引脚分配
 *
 *   I2C   : SDA=GPIO1, SCL=GPIO2  （QMI8658/PCA9557/FT5x06/ES8311/ES7210共用总线）
 *   SPI3  : MOSI=GPIO40, CLK=GPIO41 （LCD专用）
 *   LCD   : DC=GPIO39, BL=GPIO42（LEDC PWM背光）
 *   I2S   : MCLK=GPIO38, BCLK=GPIO14, WS=GPIO13, DOUT=GPIO45, DIN=GPIO12
 *   摄像头 : XCLK=GPIO5, PCLK=GPIO7, VSYNC=GPIO3, HREF=GPIO46
 *            D0..D7 = GPIO16/18/8/17/15/6/4/9
 *   SD卡  : CMD=GPIO48, CLK=GPIO47, DAT0=GPIO21
 *
 * ## 初始化调用顺序（main.c 中）
 *   1. bsp_i2c_init()          — I2C主总线（所有I2C设备共用）
 *   2. qmi8658_device_init()   — 挂载QMI8658到I2C总线
 *   3. pca9557_device_init()   — 挂载PCA9557到I2C总线
 *   4. bsp_lvgl_start()        — LCD + 触摸 + LVGL任务
 *   5. bsp_codec_init()        — ES8311(扬声器) + ES7210(麦克风)
 *   6. bsp_camera_init()       — 摄像头DVP初始化
 *   7. bsp_sdcard_mount()      — 挂载SD卡文件系统
 *   8. bsp_spiffs_mount()      — 挂载SPIFFS
 *
 * @author Team
 * @date 2026-04-09
 */

#pragma once

#include <string.h>
#include "math.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_check.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "driver/ledc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_lcd_types.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch_ft5x06.h"
#include "esp_lvgl_port.h"

#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "driver/spi_master.h"
#include "driver/i2s_std.h"

#include "esp_spiffs.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"


/******************************************************************************/
/***************************  I2C ↓ *******************************************/
/**
 * @defgroup BSP_I2C I2C总线配置
 * @{
 * I2C主总线（I2C0）：GPIO1=SDA, GPIO2=SCL, 100kHz
 * 挂载设备：QMI8658(0x6A)、PCA9557(0x19)、FT5x06(触摸)、ES8311(0x18)、ES7210(0x82)
 */
#define BSP_I2C_SDA           (GPIO_NUM_1)   /**< I2C SDA引脚：GPIO1 */
#define BSP_I2C_SCL           (GPIO_NUM_2)   /**< I2C SCL引脚：GPIO2 */

#define BSP_I2C_NUM           (0)            /**< 使用I2C外设0 */
#define BSP_I2C_FREQ_HZ       100000         /**< I2C时钟速率：100kHz（标准模式）*/

/**
 * @brief 初始化I2C主总线（I2C0）。
 *        必须在所有I2C设备初始化之前调用。
 * @return ESP_OK 成功；其他值表示创建总线失败
 */
esp_err_t bsp_i2c_init(void);

/**
 * @brief 获取已初始化的I2C主总线句柄。
 *        供其他模块（触摸屏、音频codec）创建I2C面板IO时调用。
 * @return I2C主总线句柄；未初始化时返回NULL
 */
i2c_master_bus_handle_t bsp_i2c_get_bus_handle(void);

/**
 * @brief 在I2C总线上注册QMI8658传感器设备（地址0x6A）。
 *        必须在 bsp_i2c_init() 之后调用，在 qmi8658_init() 之前调用。
 * @return ESP_OK 成功；ESP_FAIL 总线未初始化
 */
esp_err_t qmi8658_device_init(void);

/**
 * @brief 在I2C总线上注册PCA9557 IO扩展芯片（地址0x19）。
 *        必须在 bsp_i2c_init() 之后调用，在 pca9557_init() 之前调用。
 * @return ESP_OK 成功；ESP_FAIL 总线未初始化
 */
esp_err_t pca9557_device_init(void);
/** @} */
/***************************  I2C ↑  *******************************************/
/*******************************************************************************/


/*******************************************************************************/
/***************************  姿态传感器 QMI8658 ↓   ****************************/
/**
 * @defgroup BSP_QMI8658 姿态传感器 QMI8658（六轴IMU）
 * @{
 * QMI8658 是一款六轴惯性测量单元（3轴加速度 + 3轴陀螺仪），
 * I2C地址 0x6A，接在 BSP I2C 总线上。
 *
 * ## 倾角计算原理（qmi8658_fetch_angleFromAcc 内部）
 *   利用加速度计测量的重力分量，通过反正切函数求各轴倾斜角：
 *
 *     AngleX = atan( Ax / sqrt(Ay²+Az²) ) × 57.296°
 *     AngleY = atan( Ay / sqrt(Ax²+Az²) ) × 57.296°
 *     AngleZ = atan( sqrt(Ax²+Ay²) / Az ) × 57.296°
 *
 *   (57.296 = 180/π，弧度→角度转换系数)
 *
 *   注意：此方法只依赖加速度计，在设备静止或低速运动时精度高，
 *   高速运动/振动时因加速度含非重力分量会有误差。
 *   attitude_ctrl 层用 EMA 平滑 + 尖峰滤波来改善动态精度。
 *
 * ## 运动检测配置（qmi8658_init 内部）
 *   写 CTRL9=0x0E 两次（分别配置 AnyMotion 阈值 和 SigMotion 窗口），
 *   通过读 STATUS1 寄存器获得 AnyMotion/NoMotion/SigMotion 三种状态。
 */
#define  QMI8658_SENSOR_ADDR       0x6A   /**< QMI8658 七位I2C从机地址 */

/**
 * @brief QMI8658 内部寄存器地址枚举（从地址0顺序排列）
 *
 * 启用 CTRL1.bit6（=0x40）后，I2C 读操作自动递增地址，
 * 可从 QMI8658_AX_L 开始一次读取12字节获得完整六轴原始数据。
 */
enum qmi8658_reg
{
    QMI8658_WHO_AM_I,       /**< 0x00 芯片ID，正常值=0x05 */
    QMI8658_REVISION_ID,    /**< 0x01 版本号 */
    QMI8658_CTRL1,          /**< 0x02 控制1：bit6=地址自增，写0x40启用 */
    QMI8658_CTRL2,          /**< 0x03 加速度计：量程/ODR，写0x95=±4g@250Hz */
    QMI8658_CTRL3,          /**< 0x04 陀螺仪：量程/ODR，写0xD5=±512dps@250Hz */
    QMI8658_CTRL4,          /**< 0x05 保留 */
    QMI8658_CTRL5,          /**< 0x06 低通滤波配置 */
    QMI8658_CTRL6,          /**< 0x07 运动唤醒配置 */
    QMI8658_CTRL7,          /**< 0x08 使能控制：写0x03=加速度计+陀螺仪同时使能 */
    QMI8658_CTRL8,          /**< 0x09 动作检测使能：写0x0E=AnyMotion+NoMotion+SigMotion */
    QMI8658_CTRL9,          /**< 0x0A 命令触发：写0x0E=执行运动检测配置命令 */
    QMI8658_CATL1_L,        /**< 0x0B 动作检测参数1低字节（AnyMotionXThr / AnyMotionWindow）*/
    QMI8658_CATL1_H,        /**< 0x0C 动作检测参数1高字节（AnyMotionYThr / NoMotionWindow）*/
    QMI8658_CATL2_L,        /**< 0x0D 动作检测参数2低字节（AnyMotionZThr / SigMotionWaitWin[7:0]）*/
    QMI8658_CATL2_H,        /**< 0x0E 动作检测参数2高字节（NoMotionXThr  / SigMotionWaitWin[15:8]）*/
    QMI8658_CATL3_L,        /**< 0x0F 动作检测参数3低字节 */
    QMI8658_CATL3_H,        /**< 0x10 动作检测参数3高字节 */
    QMI8658_CATL4_L,        /**< 0x11 动作检测参数4低字节（MOTION_MODE_CTRL=0x77）*/
    QMI8658_CATL4_H,        /**< 0x12 动作检测参数4高字节（CMD索引：0x01=第1条/0x02=第2条）*/
    QMI8658_FIFO_WTM_TH,    /**< 0x13 FIFO水印阈值 */
    QMI8658_FIFO_CTRL,      /**< 0x14 FIFO模式控制 */
    QMI8658_FIFO_SMPL_CNT,  /**< 0x15 FIFO当前采样总数 */
    QMI8658_FIFO_STATUS,    /**< 0x16 FIFO空/满/水印状态 */
    QMI8658_FIFO_DATA,      /**< 0x17 FIFO读出数据端口 */
    QMI8658_STATUSINT = 45, /**< 0x2D 中断状态（bit[3:0]=Avail/SyncSample/Cmd/Error）*/
    QMI8658_STATUS0,        /**< 0x2E 数据就绪：bit0=加速度就绪, bit1=陀螺仪就绪 */
    QMI8658_STATUS1,        /**< 0x2F 运动状态：bit0=AnyMotion, bit2=NoMotion, bit4=SigMotion */
    QMI8658_TIMESTAMP_LOW,  /**< 0x30 内部时间戳低8位 */
    QMI8658_TIMESTAMP_MID,  /**< 0x31 内部时间戳中8位 */
    QMI8658_TIMESTAMP_HIGH, /**< 0x32 内部时间戳高8位 */
    QMI8658_TEMP_L,         /**< 0x33 温度低8位（有符号16bit，读TEMP_L+TEMP_H）*/
    QMI8658_TEMP_H,         /**< 0x34 温度高8位 */
    QMI8658_AX_L,           /**< 0x35 加速度X低8位（连读12字节=6轴×16bit）*/
    QMI8658_AX_H,           /**< 0x36 加速度X高8位 */
    QMI8658_AY_L,           /**< 0x37 加速度Y低8位 */
    QMI8658_AY_H,           /**< 0x38 加速度Y高8位 */
    QMI8658_AZ_L,           /**< 0x39 加速度Z低8位 */
    QMI8658_AZ_H,           /**< 0x3A 加速度Z高8位 */
    QMI8658_GX_L,           /**< 0x3B 陀螺仪X低8位 */
    QMI8658_GX_H,           /**< 0x3C 陀螺仪X高8位 */
    QMI8658_GY_L,           /**< 0x3D 陀螺仪Y低8位 */
    QMI8658_GY_H,           /**< 0x3E 陀螺仪Y高8位 */
    QMI8658_GZ_L,           /**< 0x3F 陀螺仪Z低8位 */
    QMI8658_GZ_H,           /**< 0x40 陀螺仪Z高8位 */
    QMI8658_COD_STATUS = 70,/**< 0x46 姿态协处理器状态（四元数积分器）*/
    QMI8658_dQW_L = 73,     /**< 0x49 四元数W分量低8位 */
    QMI8658_dQW_H,          /**< 0x4A 四元数W分量高8位 */
    QMI8658_dQX_L,          /**< 0x4B 四元数X分量低8位 */
    QMI8658_dQX_H,          /**< 0x4C 四元数X分量高8位 */
    QMI8658_dQY_L,          /**< 0x4D 四元数Y分量低8位 */
    QMI8658_dQY_H,          /**< 0x4E 四元数Y分量高8位 */
    QMI8658_dQZ_L,          /**< 0x4F 四元数Z分量低8位 */
    QMI8658_dQZ_H,          /**< 0x50 四元数Z分量高8位 */
    QMI8658_dVX_L,          /**< 0x51 速度积分X低8位 */
    QMI8658_dVX_H,          /**< 0x52 速度积分X高8位 */
    QMI8658_dVY_L,          /**< 0x53 速度积分Y低8位 */
    QMI8658_dVY_H,          /**< 0x54 速度积分Y高8位 */
    QMI8658_dVZ_L,          /**< 0x55 速度积分Z低8位 */
    QMI8658_dVZ_H,          /**< 0x56 速度积分Z高8位 */
    QMI8658_TAP_STATUS = 89,/**< 0x59 轻拍/双击检测状态 */
    QMI8658_STEP_CNT_LOW,   /**< 0x5A 步数计数低8位（计步器）*/
    QMI8658_STEP_CNT_MIDL,  /**< 0x5B 步数计数中8位 */
    QMI8658_STEP_CNT_HIGH,  /**< 0x5C 步数计数高8位 */
    QMI8658_RESET = 96      /**< 0x60 软件复位，写0xB0触发复位并延时≥10ms */
};

/**
 * @brief QMI8658 六轴数据 + 倾角结构体
 *
 * 通过 qmi8658_fetch_angleFromAcc() 同时填充原始ADC值和计算后的倾角。
 * - acc_*：±4g量程，1g ≈ 8192 LSB（16bit有符号）
 * - gyr_*：±512dps量程，1dps ≈ 64 LSB
 * - Angle*：倾斜角（度），水平静止时 AngleX≈AngleY≈0，AngleZ≈0
 */
typedef struct{
    int16_t acc_x;  /**< 加速度X轴原始值（16bit有符号，±4g量程）*/
    int16_t acc_y;  /**< 加速度Y轴原始值 */
    int16_t acc_z;  /**< 加速度Z轴原始值（设备水平静止时≈+8192）*/
    int16_t gyr_x;  /**< 陀螺仪X轴原始值（±512dps量程）*/
    int16_t gyr_y;  /**< 陀螺仪Y轴原始值 */
    int16_t gyr_z;  /**< 陀螺仪Z轴原始值 */
    float AngleX;   /**< X轴倾角（°）：= atan(Ax/√(Ay²+Az²)) × 57.296 */
    float AngleY;   /**< Y轴倾角（°）：= atan(Ay/√(Ax²+Az²)) × 57.296 */
    float AngleZ;   /**< Z轴倾角（°）：= atan(√(Ax²+Ay²)/Az) × 57.296 */
}t_sQMI8658;

/**
 * @brief 初始化QMI8658：验证ID(0x05)→软件复位→配置运动检测(2条命令)→使能加速度+陀螺仪。
 *        ID验证最多重试3次，失败返回 ESP_FAIL。
 * @return ESP_OK 成功；ESP_FAIL ID不匹配
 */
esp_err_t qmi8658_init(void);

/**
 * @brief 写 CTRL1=0x01 关闭芯片，进入低功耗状态（不再输出数据）。
 */
void qmi8658_close(void);

/**
 * @brief 读加速度+陀螺仪六轴原始值，并计算三轴倾角，结果填入 *p。
 *        先查询 STATUS0 确认数据就绪，再从 QMI8658_AX_L 连续读取12字节，
 *        最后用 atan() 将原始值转换为角度（°）。
 * @param[out] p 指向调用方分配的数据结构，函数写入所有字段
 */
void qmi8658_fetch_angleFromAcc(t_sQMI8658 *p);

/**
 * @brief 读 STATUS1 寄存器，返回当前运动检测结果（位掩码）。
 * @return STATUS1 值：bit0=AnyMotion检测到, bit2=NoMotion, bit4=SigMotion
 */
uint8_t qmi8658_fetch_motion(void);
/** @} */

/***************************  姿态传感器 QMI8658 ↑  ****************************/
/*******************************************************************************/

/******************************************************************************/
/***************************   I2S  ↓    **************************************/
/**
 * @defgroup BSP_I2S I2S音频总线
 * @{
 * I2S1（I2S_NUM_1）同时连接扬声器 ES8311（TX）和麦克风 ES7210（RX）。
 * 初始配置：16kHz, 32bit, 立体声。
 * 录制/播放时可通过 bsp_codec_set_fs() 动态切换采样率和通道数。
 */
#define EXAMPLE_RECV_BUF_SIZE   (2400)    /**< 音频接收缓冲大小（字节）*/
#define EXAMPLE_SAMPLE_RATE     (16000)   /**< 默认采样率：16kHz */
#define EXAMPLE_MCLK_MULTIPLE   (384)     /**< MCLK倍频：16kHz×384=6.144MHz */
#define EXAMPLE_MCLK_FREQ_HZ    (EXAMPLE_SAMPLE_RATE * EXAMPLE_MCLK_MULTIPLE) /**< 主时钟频率 */
#define EXAMPLE_VOICE_VOLUME    (70)      /**< 开机默认音量（0~100）*/

#define I2S_NUM         (0)               /**< I2S外设0（备用，主路使用I2S_NUM_1）*/
#define I2S_MCK_IO      (GPIO_NUM_38)     /**< MCLK 主时钟）*/
#define I2S_BCK_IO      (GPIO_NUM_14)     /**< BCLK 位时钟 */
#define I2S_WS_IO       (GPIO_NUM_13)     /**< WS/LRCK 帧同步 */
#define I2S_DO_IO       (GPIO_NUM_45)     /**< DOUT 数据输出（到扬声器）*/
#define I2S_DI_IO       (-1)              /**< DIN 数据输入（未用，由ES7210直接读取）*/
/** @} */
/***************************   I2S  ↑    **************************************/
/******************************************************************************/


/***********************************************************/
/***************    IO扩展芯片 ↓   *************************/
/**
 * @defgroup BSP_PCA9557 IO扩展芯片 PCA9557
 * @{
 * PCA9557 是一款8位I/O扩展芯片，I2C地址 0x19。
 * 本项目仅使用低3位（IO0/IO1/IO2），其余设为输入（默认浮空）。
 * 硬件映射：
 *   IO0（BIT0）= LCD_CS  ：SPI片选（低有效，使用前需拉低）
 *   IO1（BIT1）= PA_EN   ：功率放大器使能（高=使能扬声器）
 *   IO2（BIT2）= DVP_PWDN：摄像头掉电控制（低=启动摄像头）
 */
#define PCA9557_INPUT_PORT              0x00  /**< 输入端口寄存器（只读）*/
#define PCA9557_OUTPUT_PORT             0x01  /**< 输出端口寄存器（读写）*/
#define PCA9557_POLARITY_INVERSION_PORT 0x02  /**< 极性反转寄存器（0=不反转）*/
#define PCA9557_CONFIGURATION_PORT      0x03  /**< 方向配置寄存器（1=输入,0=输出）*/

#define LCD_CS_GPIO    BIT(0)   /**< PCA9557 IO0：LCD SPI 片选 */
#define PA_EN_GPIO     BIT(1)   /**< PCA9557 IO1：功放使能（1=扬声器开）*/
#define DVP_PWDN_GPIO  BIT(2)   /**< PCA9557 IO2：摄像头掉电（0=摄像头工作）*/

#define PCA9557_SENSOR_ADDR   0x19  /**< PCA9557 七位I2C从机地址 */

/** @brief 按位修改宏：将 _m 的 _s 位清零或置位（_v=1置位，_v=0清零）*/
#define SET_BITS(_m, _s, _v)  ((_v) ? (_m)|((_s)) : (_m)&~((_s)))

/**
 * @brief 初始化PCA9557：配置IO0/IO1/IO2为输出，设置初始状态
 *        (LCD_CS=1, PA_EN=0, DVP_PWDN=1)。
 */
void pca9557_init(void);

/**
 * @brief 控制 LCD SPI 片选（LCD_CS，IO0）高低电平。
 * @param level 0=片选有效（拉低CS），1=释放（拉高CS）
 */
void lcd_cs(uint8_t level);

/**
 * @brief 控制功率放大器使能（PA_EN，IO1）。
 * @param level 1=打开扬声器，0=关闭扬声器
 */
void pa_en(uint8_t level);

/**
 * @brief 控制摄像头掉电引脚（DVP_PWDN，IO2）。
 * @param level 0=摄像头正常工作，1=摄像头掉电（省电）
 */
void dvp_pwdn(uint8_t level);
/** @} */
/***************    IO扩展芯片 ↑   *************************/
/***********************************************************/


/***********************************************************/
/****************    LCD显示屏 ↓   *************************/
/**
 * @defgroup BSP_LCD LCD显示屏（ST7789, SPI3, 320×240, RGB565）
 * @{
 * 驱动芯片：ST7789，SPI接口，像素时钟80MHz，分辨率320×240。
 * 背光由 LEDC（PWM）控制（GPIO42），占空比10bit（0~1023=0~100%）。
 * LVGL 双缓冲大小：BSP_LCD_H_RES × BSP_LCD_DRAW_BUF_HEIGHT × 2字节 = 12800字节/帧。
 * 显示方向：swap_xy=true, mirror_x=true（与硬件安装方向匹配横屏）。
 */
#define BSP_LCD_PIXEL_CLOCK_HZ  (80 * 1000 * 1000) /**< SPI像素时钟：80MHz */
#define BSP_LCD_SPI_NUM         (SPI3_HOST)         /**< 使用SPI3总线 */
#define LCD_CMD_BITS            (8)                 /**< 命令字节位宽 */
#define LCD_PARAM_BITS          (8)                 /**< 参数字节位宽 */
#define BSP_LCD_BITS_PER_PIXEL  (16)                /**< 像素深度：RGB565（16bit）*/
#define LCD_LEDC_CH             LEDC_CHANNEL_0      /**< 背光PWM使用LEDC通道0 */

#define BSP_LCD_H_RES           (320)               /**< 水平分辨率：320像素 */
#define BSP_LCD_V_RES           (240)               /**< 垂直分辨率：240像素 */

#define BSP_LCD_SPI_MOSI        (GPIO_NUM_40)        /**< SPI MOSI数据线 */
#define BSP_LCD_SPI_CLK         (GPIO_NUM_41)        /**< SPI时钟线 */
#define BSP_LCD_SPI_CS          (GPIO_NUM_NC)        /**< SPI CS（由PCA9557控制，此处NC）*/
#define BSP_LCD_DC              (GPIO_NUM_39)        /**< ST7789 D/C命令数据选择 */
#define BSP_LCD_RST             (GPIO_NUM_NC)        /**< ST7789复位（硬件复位引脚NC）*/
#define BSP_LCD_BACKLIGHT       (GPIO_NUM_42)        /**< 背光PWM控制引脚 */

#define BSP_LCD_DRAW_BUF_HEIGHT (20)                 /**< LVGL绘制缓冲区高度（行数）*/

/** @brief 初始化LEDC PWM，为背光调光做准备（不实际设定亮度）。*/
esp_err_t bsp_display_brightness_init(void);
/** @brief 设置背光亮度百分比 [0, 100]，0=完全关闭，100=最亮。*/
esp_err_t bsp_display_brightness_set(int brightness_percent);
/** @brief 关闭背光（亮度设为0）。*/
esp_err_t bsp_display_backlight_off(void);
/** @brief 打开背光（亮度设为100%）。*/
esp_err_t bsp_display_backlight_on(void);
/**
 * @brief 初始化LCD：SPI总线 → ST7789驱动 → 复位/配置 → 开显示 → 开背光。
 *        不挂载LVGL接口，适合无LVGL的裸LCD用途。
 *        如需LVGL，请调用 bsp_lvgl_start() 代替。
 */
esp_err_t bsp_lcd_init(void);
/**
 * @brief 将整个屏幕填充为指定的纯色（RGB565格式）。
 * @param color RGB565颜色值，如0x0000=黑色，0xFFFF=白色
 */
void lcd_set_color(uint16_t color);
/**
 * @brief 在指定矩形区域绘制一张 RGB565 图片（从PSRAM复制数据后绘制）。
 * @param x_start 左边界像素列
 * @param y_start 上边界像素行
 * @param x_end   右边界像素列（exclusive）
 * @param y_end   下边界像素行（exclusive）
 * @param gImage  RGB565像素数据指针（大小=(x_end-x_start)*(y_end-y_start)*2 字节）
 */
void lcd_draw_pictrue(int x_start, int y_start, int x_end, int y_end, const unsigned char *gImage);
/**
 * @brief 一键初始化整个显示栈：LVGL→LCD→触摸屏→背光。
 *        调用后 LVGL 任务开始运行，可使用所有 lv_* API。
 *        内部调用顺序：lvgl_port_init → bsp_display_lcd_init → bsp_display_indev_init。
 */
void bsp_lvgl_start(void);
/** @} */
/***************    LCD显示屏 ↑   *************************/
/***********************************************************/


/***********************************************************/
/****************    摄像头 ↓   ****************************/
/**
 * @defgroup BSP_CAMERA 摄像头（GC0308, DVP, QVGA=320×240）
 * @{
 * 摄像头型号：GC0308，DVP（并行）接口，经 esp_camera 驱动。
 * XCLK = 24MHz（由 ESP32-S3 LEDC 生成）。
 * 默认输出：RGB565, QVGA(320×240), triple-buffer in PSRAM, GRAB_LATEST 模式。
 * SCCB（类I2C）配置：共用 BSP_I2C 总线（sccb_i2c_port=0, sda=-1）。
 */
#define CAMERA_EN    1
#if CAMERA_EN
#include "esp_camera.h"

#define CAMERA_PIN_PWDN   -1          /**< 掉电引脚：由PCA9557 DVP_PWDN控制，此处-1 */
#define CAMERA_PIN_RESET  -1          /**< 硬件复位引脚：未使用 */
#define CAMERA_PIN_XCLK   5           /**< XCLK主时钟输出 */
#define CAMERA_PIN_SIOD   1           /**< SCCB SDA（共用I2C GPIO1）*/
#define CAMERA_PIN_SIOC   2           /**< SCCB SCL（共用I2C GPIO2）*/

#define CAMERA_PIN_D7     9           /**< 数据位D7（最高位）*/
#define CAMERA_PIN_D6     4           /**< 数据位D6 */
#define CAMERA_PIN_D5     6           /**< 数据位D5 */
#define CAMERA_PIN_D4     15          /**< 数据位D4 */
#define CAMERA_PIN_D3     17          /**< 数据位D3 */
#define CAMERA_PIN_D2     8           /**< 数据位D2 */
#define CAMERA_PIN_D1     18          /**< 数据位D1 */
#define CAMERA_PIN_D0     16          /**< 数据位D0（最低位）*/
#define CAMERA_PIN_VSYNC  3           /**< 帧同步信号 */
#define CAMERA_PIN_HREF   46          /**< 行同步信号 */
#define CAMERA_PIN_PCLK   7           /**< 像素时钟 */

#define XCLK_FREQ_HZ      24000000    /**< XCLK频率：24MHz（GC0308 要求范围内）*/

/**
 * @brief 初始化摄像头硬件：DVP_PWDN拉低→配置 esp_camera→获取传感器→设置镜像。
 *        若ID检测为GC0308，设置水平镜像（hmirror=1）以匹配安装方向。
 */
void bsp_camera_init(void);

/**
 * @brief 启动摄像头→LCD直通预览（创建两个RTOS任务：采集+显示）。
 *        仅用于调试或开机预览，正式预览请使用 camera_ctrl 模块。
 */
void app_camera_lcd(void);

#endif
/** @} */
/********************    摄像头 ↑   *************************/
/***********************************************************/


/***********************************************************/
/***************    SPIFFS文件系统 ↓   *********************/
/**
 * @defgroup BSP_SPIFFS SPIFFS内部Flash文件系统
 * @{
 * 挂载在 "/spiffs" 路径，分区标签 "storage"，最大打开文件数5。
 * 主要存储开机动画、图标等只读资源（不应写入频繁修改的数据，Flash寿命有限）。
 */
#define SPIFFS_BASE   "/spiffs"   /**< SPIFFS挂载点（VFS路径前缀）*/

/**
 * @brief 挂载SPIFFS分区到 "/spiffs" 虚拟路径。
 *        分区标签="storage"，format_if_mount_failed=false（不自动格式化）。
 * @return ESP_OK 成功；其他值表示挂载失败
 */
esp_err_t bsp_spiffs_mount(void);
/** @} */
/***************    SPIFFS文件系统 ↑  *********************/
/**********************************************************/


/***********************************************************/
/**********************    SD卡 ↓   *********************/
/**
 * @defgroup BSP_SDCARD SD卡（SDMMC 1线模式）
 * @{
 * 使用SDMMC控制器，1线（DAT0）模式（可改为4线提升速度）。
 * 文件系统：FAT，挂载在 "/sdcard"。
 * 全局 sdmmc_card_t *sdmmc_card 在 bsp_sdcard_mount() 后有效。
 */
#define SD_CMD_IO    (48)   /**< SDMMC CMD引脚 */
#define SD_CLK_IO    (47)   /**< SDMMC CLK引脚 */
#define SD_DAT0_IO   (21)   /**< SDMMC DAT0引脚（1线模式只用DAT0）*/

#define SD_MOUNT_POINT   "/sdcard"   /**< SD卡FAT文件系统VFS挂载点 */

/**
 * @brief 挂载SD卡FAT文件系统到 "/sdcard"。
 *        使用高速模式（SDMMC_FREQ_HIGHSPEED），allocation_unit=32KB。
 *        挂载成功后全局 sdmmc_card 非NULL，可用于sdmmc_cmd_*操作。
 * @return ESP_OK 成功；其他值来自 esp_vfs_fat_sdmmc_mount()
 */
esp_err_t bsp_sdcard_mount(void);

/**
 * @brief 卸载SD卡（同步写缓冲→安全移除），之后 sdmmc_card=NULL。
 * @return ESP_OK 成功
 */
esp_err_t bsp_sdcard_unmount(void);
/** @} */
/**********************    SD卡 ↑  *********************/
/**********************************************************/


/***********************************************************/
/*********************    音频 ↓   *************************/
/**
 * @defgroup BSP_AUDIO 音频子系统（ES8311扬声器 + ES7210四声道麦克风）
 * @{
 * ## 硬件架构
 *   ES8311（DAC/扬声器）：I2C控制（I2C0, addr=0x18），I2S1数据（TX）
 *   ES7210（ADC/麦克风）：I2C控制（I2C0, addr=0x82），I2S1数据（RX）
 *   两块Codec共享同一条I2S总线（I2S_NUM_1），采用时分复用。
 *
 * ## ES7210 四声道布局
 *   ES7210 物理上输出4通道（ch0=MIC1, ch1=MIC2, ch2=MIC3, ch3=MIC4）。
 *   bsp_get_feed_data() 内部将4ch→3ch重排（供语音识别使用）：
 *     out[3i+0] = in[4i+1]  (MIC2)
 *     out[3i+1] = in[4i+3]  (MIC4)
 *     out[3i+2] = in[4i+0]  (MIC1，作为参考通道)
 *   录制音频时直接读取原始4ch数据，无需重排。
 *
 * ## I2S GPIO
 *   MCLK=GPIO38, BCLK=GPIO14, WS/LRCK=GPIO13, DOUT=GPIO45, DIN=GPIO12
 */
#define ADC_I2S_CHANNEL   4    /**< ES7210 物理输出通道数（4路TDM时分复用）*/

#define VOLUME_DEFAULT    60   /**< 开机默认音量（0~100，对应ES8311 DAC增益）*/

#define CODEC_DEFAULT_SAMPLE_RATE   (16000)  /**< 默认采样率：16kHz（语音识别/MP3播放共用）*/
#define CODEC_DEFAULT_BIT_WIDTH     (16)     /**< 默认采样位宽：16bit */
#define CODEC_DEFAULT_ADC_VOLUME    (24.0)   /**< ES7210 ADC增益：24dB（麦克风输入增益）*/
#define CODEC_DEFAULT_CHANNEL       (2)      /**< 默认通道数：立体声（2通道）*/

#define BSP_I2S_NUM           I2S_NUM_1      /**< 音频使用 I2S_NUM_1（与摄像头DVP不冲突）*/

#define GPIO_I2S_LRCK   (GPIO_NUM_13)  /**< WS/LRCK：帧同步/左右声道选择 */
#define GPIO_I2S_MCLK   (GPIO_NUM_38)  /**< MCLK：主时钟（codec需要：16000×384=6.144MHz）*/
#define GPIO_I2S_SCLK   (GPIO_NUM_14)  /**< BCLK：位时钟 */
#define GPIO_I2S_SDIN   (GPIO_NUM_12)  /**< DIN：RX数据（ES7210麦克风→ESP32）*/
#define GPIO_I2S_DOUT   (GPIO_NUM_45)  /**< DOUT：TX数据（ESP32→ES8311扬声器）*/
#define GPIO_PWR_CTRL   (GPIO_NUM_NC)  /**< ES8311功放使能引脚（由PCA9557 PA_EN代替，此处NC）*/

/**
 * @brief 初始化音频子系统：I2S外设 + ES8311扬声器驱动 + ES7210麦克风驱动。
 *        初始化后自动以 CODEC_DEFAULT_SAMPLE_RATE/BIT_WIDTH/CHANNEL 打开两路codec，
 *        设置默认音量 VOLUME_DEFAULT。
 * @return ESP_OK 成功
 */
esp_err_t bsp_codec_init(void);

/**
 * @brief 向扬声器（ES8311 DAC）写入PCM音频数据（阻塞直到写完）。
 * @param[in]  audio_buffer   PCM数据缓冲区
 * @param[in]  len            数据字节数
 * @param[out] bytes_written  实际写入字节数（此实现中始终等于len）
 * @param[in]  timeout_ms     超时毫秒（当前实现中未使用，等待写完为止）
 * @return ESP_OK 成功
 */
esp_err_t bsp_i2s_write(void *audio_buffer, size_t len, size_t *bytes_written, uint32_t timeout_ms);

/**
 * @brief 动态切换采样率/位宽/声道数（录制音频时调用，播放完成后恢复默认）。
 *        内部流程：先关闭两路codec→再以新参数重新打开→恢复麦克风增益。
 * @param rate      新采样率（Hz），如8000/16000/44100
 * @param bits_cfg  位宽，如16/32
 * @param ch        声道：I2S_SLOT_MODE_MONO(1ch) 或 I2S_SLOT_MODE_STEREO(2ch)
 * @return ESP_OK 成功
 */
esp_err_t bsp_codec_set_fs(uint32_t rate, uint32_t bits_cfg, i2s_slot_mode_t ch);

/** @brief 仅切换扬声器采样率（不触碰麦克风，目前实现中与 bsp_codec_set_fs 等价）*/
esp_err_t bsp_speaker_set_fs(uint32_t rate, uint32_t bits_cfg, i2s_slot_mode_t ch);

/**
 * @brief 设置扬声器静音/取消静音（ES8311 DAC软静音）。
 * @param enable true=静音，false=取消静音
 */
esp_err_t bsp_codec_mute_set(bool enable);

/**
 * @brief 设置扬声器音量（0~100，映射到ES8311 DAC增益）。
 * @param[in]  volume      目标音量（0~100）
 * @param[out] volume_set  实际设置到的音量（可为NULL）
 */
esp_err_t bsp_codec_volume_set(int volume, int *volume_set);

/**
 * @brief 返回ES7210的物理采集通道数（固定为4）。
 * @return 4
 */
int bsp_get_feed_channel(void);

/**
 * @brief 从ES7210麦克风读取一帧音频数据。
 *
 * @param is_get_raw_channel
 *        - true ：直接返回原始4ch数据（录制AVI音频轨时使用）
 *        - false：将4ch重排为3ch（供语音识别引擎使用）
 *          重排规则：out[3i+0]=in[4i+1], out[3i+1]=in[4i+3], out[3i+2]=in[4i+0]
 * @param[out] buffer     调用方提供的接收缓冲区
 * @param      buffer_len 缓冲区字节数（= 采样数 × ADC_I2S_CHANNEL × 2）
 * @return ESP_OK 成功
 */
esp_err_t bsp_get_feed_data(bool is_get_raw_channel, int16_t *buffer, int buffer_len);

#define START_MUSIC_COMPLETED   BIT0   /**< EventGroup位：开机音乐播放完成 */
#define WIFI_SET_START          BIT1   /**< EventGroup位：WiFi配置页面已打开 */

/**
 * @brief 开机音乐播放任务（FreeRTOS任务函数）。
 *        播放结束后设置 START_MUSIC_COMPLETED 事件位，然后自删除。
 *        当前实现：直接设置事件位（不播放，TODO：改为实际播放PCM）。
 * @param pvParameters 未使用（传NULL）
 */
void power_music_task(void *pvParameters);
/** @} */

/*********************    音频 ↑   *************************/
/***********************************************************/