# ============================================================
# 功能开关 — 将对应变量设为 0 即可关闭该功能，加快编译与烧录速度
#   关闭某功能后，点击该图标将只显示空白界面
# ============================================================
set(FEATURE_ATTITUDE  0)   # 姿态传感器
set(FEATURE_MUSIC     1)   # 音乐播放器
set(FEATURE_SDCARD    0)   # SD 卡文件浏览
set(FEATURE_CAMERA    0)   # 摄像头
set(FEATURE_WIFI      0)   # WiFi 设置
set(FEATURE_BLUETOOTH 0)   # 蓝牙控制器
# ============================================================

# 基础源文件（始终编译）
set(APP_SRCS
    "esp32_s3_szp.c"
    "main.c"
    "app_ui_common.c"
    "ui_boot.c"
    "ui_main_page.c"
    "assets/image_lckfb_logo.c"
    "assets/img_att_icon.c"
    "assets/img_btset_icon.c"
    "assets/img_camera_icon.c"
    "assets/img_music_icon.c"
    "assets/img_sd_icon.c"
    "assets/img_wifiset_icon.c"
    "assets/font_alipuhui20.c"
)

set(FEATURE_DEFS "")

# 姿态传感器
if(FEATURE_ATTITUDE)
    list(APPEND APP_SRCS "ui_attitude.c")
    list(APPEND FEATURE_DEFS "FEATURE_ATTITUDE_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_ATTITUDE_EN=0")
endif()

# 音乐播放器
if(FEATURE_MUSIC)
    list(APPEND APP_SRCS "ui_music.c")
    list(APPEND FEATURE_DEFS "FEATURE_MUSIC_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_MUSIC_EN=0")
endif()

# SD 卡
if(FEATURE_SDCARD)
    list(APPEND APP_SRCS "ui_sdcard.c")
    list(APPEND FEATURE_DEFS "FEATURE_SDCARD_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_SDCARD_EN=0")
endif()

# 摄像头
if(FEATURE_CAMERA)
    list(APPEND APP_SRCS "ui_camera.c")
    list(APPEND FEATURE_DEFS "FEATURE_CAMERA_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_CAMERA_EN=0")
endif()

# WiFi 设置
if(FEATURE_WIFI)
    list(APPEND APP_SRCS "ui_wifi.c")
    list(APPEND FEATURE_DEFS "FEATURE_WIFI_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_WIFI_EN=0")
endif()

# 蓝牙控制器
if(FEATURE_BLUETOOTH)
    list(APPEND APP_SRCS
        "ui_bluetooth.c"
        "bt/ble_hidd_demo.c"
        "bt/esp_hidd_prf_api.c"
        "bt/hid_dev.c"
        "bt/hid_device_le_prf.c"
    )
    list(APPEND FEATURE_DEFS "FEATURE_BLUETOOTH_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_BLUETOOTH_EN=0")
endif()

idf_component_register(SRCS ${APP_SRCS}
                       EMBED_FILES "sword.pcm"
                       INCLUDE_DIRS "."
                       INCLUDE_DIRS "bt")

target_compile_definitions(${COMPONENT_LIB} PRIVATE ${FEATURE_DEFS})
spiffs_create_partition_image(storage ../spiffs FLASH_IN_PROJECT)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-const-variable)
