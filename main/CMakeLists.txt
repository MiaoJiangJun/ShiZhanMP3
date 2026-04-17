# ============================================================
# 功能开关 — 将对应变量设为 0 即可关闭该功能，加快编译与烧录速度
#   关闭某功能后，点击该图标将只显示空白界面
# ============================================================
set(FEATURE_ATTITUDE  1)   # 姿态传感器
set(FEATURE_MUSIC     1)   # 音乐播放器
set(FEATURE_SDCARD    1)   # SD 卡文件浏览
set(FEATURE_CAMERA    1)   # 摄像头
set(FEATURE_WIFI      1)   # WiFi 设置
set(FEATURE_BLUETOOTH 1)   # 蓝牙控制器
set(FEATURE_NOVEL     1)   # 小说阅读器（当前为占位实现）
set(FEATURE_DRAW      1)   # 画图应用
# ============================================================

# 基础源文件（始终编译）
set(APP_SRCS
    "bsp/esp32_s3_szp.c"
    "main.c"
    "app_ui_common.c"
    "view/view_boot.c"
    "view/view_main.c"
    "assets/image_lckfb_logo.c"
    "assets/img_att_icon.c"
    "assets/img_btset_icon.c"
    "assets/img_camera_icon.c"
    "assets/img_music_icon.c"
    "assets/img_sd_icon.c"
    "assets/img_wifiset_icon.c"
    "assets/font_alipuhui20.c"
    # 服务层（始终编译）
    "service/sdcard_service.c"
    "service/avi_service.c"
)

set(FEATURE_DEFS "")

# 姿态传感器
if(FEATURE_ATTITUDE)
    list(APPEND APP_SRCS
        "ctrl/attitude_ctrl.c"
        "view/view_attitude.c"
        "service/flip_sim.c"
    )
    list(APPEND FEATURE_DEFS "FEATURE_ATTITUDE_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_ATTITUDE_EN=0")
endif()

# 音乐播放器
if(FEATURE_MUSIC)
    list(APPEND APP_SRCS
        "ctrl/music_ctrl.c"
        "view/view_music.c"
    )
    list(APPEND FEATURE_DEFS "FEATURE_MUSIC_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_MUSIC_EN=0")
endif()

# SD 卡
if(FEATURE_SDCARD)
    list(APPEND APP_SRCS "view/view_sdcard.c")
    list(APPEND FEATURE_DEFS "FEATURE_SDCARD_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_SDCARD_EN=0")
endif()

# 摄像头
if(FEATURE_CAMERA)
    list(APPEND APP_SRCS
        "ctrl/camera_ctrl.c"
        "ctrl/face_detect_service.cpp"
        "view/view_camera.c"
    )
    list(APPEND FEATURE_DEFS "FEATURE_CAMERA_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_CAMERA_EN=0")
endif()

# WiFi 设置
if(FEATURE_WIFI)
    list(APPEND APP_SRCS
        "ctrl/wifi_ctrl.c"
        "view/view_wifi.c"
    )
    list(APPEND FEATURE_DEFS "FEATURE_WIFI_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_WIFI_EN=0")
endif()

# 蓝牙控制器
if(FEATURE_BLUETOOTH)
    list(APPEND APP_SRCS
        "view/view_bluetooth.c"
        "bt/ble_hidd_demo.c"
        "bt/esp_hidd_prf_api.c"
        "bt/hid_dev.c"
        "bt/hid_device_le_prf.c"
    )
    list(APPEND FEATURE_DEFS "FEATURE_BLUETOOTH_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_BLUETOOTH_EN=0")
endif()

# 小说阅读器
if(FEATURE_NOVEL)
    list(APPEND APP_SRCS "view/view_novel.c")
    list(APPEND FEATURE_DEFS "FEATURE_NOVEL_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_NOVEL_EN=0")
endif()

# 小说阅读器
if(FEATURE_NOVEL)
    list(APPEND APP_SRCS
        "ctrl/novel_ctrl.c"
        "view/view_novel.c"
    )
    list(APPEND FEATURE_DEFS "FEATURE_NOVEL_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_NOVEL_EN=0")
endif()

# 画图应用
if(FEATURE_DRAW)
    list(APPEND APP_SRCS "view/view_draw.c")
    list(APPEND FEATURE_DEFS "FEATURE_DRAW_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_DRAW_EN=0")
endif()

idf_component_register(SRCS ${APP_SRCS}
                       EMBED_FILES "sword.pcm"
                       INCLUDE_DIRS "." "bt" "bsp" "service" "ctrl" "view")

target_compile_definitions(${COMPONENT_LIB} PRIVATE ${FEATURE_DEFS})
# spiffs_create_partition_image(storage ../spiffs FLASH_IN_PROJECT)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-const-variable)
