/**
 * @file view_music.c
 * @brief 音乐播放器 LVGL 双界面：文件库（选目录/选歌/调音量）+ 播放器（进度/切歌/FFT频谱）
 *
 * ─────────────────────────────────────────────────────────────────
 * 【FFT 频谱可视化技术细节】
 *
 *   每 100 ms（s_fft_timer）从双缓冲 PCM 数据中取一帧（FFT_SIZE=256 采样）：
 *     1. 音频 hook（s_pcm_hook）在 audio 任务中填充 s_pcm_buf[写指针]
 *     2. FFT 计时器从 s_pcm_buf[读指针] 取数据（读写指针异或切换，实现双缓冲）
 *     3. 乘 Hann 窗函数减少频谱泄漏
 *     4. 调用 dsps_fft2r_fc32_aes3（ESP32-S3 AES3 硬件加速 FFT）
 *     5. 对 20 个频段取峰值，转 dB 归一化后更新柱形高度
 *     6. 衰减系数：上升时取峰值（快速响应），下降时乘 0.75（慢速平滑）
 *
 *   非播放状态时，所有柱形以 ×0.85 渐减衰减（视觉上慢慢落下）。
 *
 * 【双缓冲机制说明】
 *   s_pcm_buf[0] 和 s_pcm_buf[1] 交替作为写缓冲和读缓冲。
 *   s_pcm_write_idx 指向当前写入的缓冲：
 *     - PCM hook（audio 任务）：写 s_pcm_buf[s_pcm_write_idx]
 *     - FFT 计时器（LVGL 任务）：读 s_pcm_buf[s_pcm_write_idx ^ 1]
 *   缓冲满时（s_pcm_filled >= FFT_SIZE）：s_pcm_write_idx 异或切换，s_pcm_filled 清零
 *   这是无锁双缓冲，在 volatile 变量和单字节原子操作前提下是安全的。
 *
 * ─────────────────────────────────────────────────────────────────
 * @author Team
 * @date 2026-04-09
 */
#include "view_music.h"
#include "app_ui_common.h"
#include "ctrl/music_ctrl.h"
#include "audio_player.h"
#include "dsps_fft2r.h"
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <dirent.h>

static const char *TAG = "view_music";

/* ================================================================== */
/* FFT 参数常量
 *
 * FFT_SIZE=256：FFT 点数，越大频率分辨率越高，但计算量/延迟也越大。
 *               对于 44100 Hz 采样率，256 点 FFT 频率分辨率 = 44100/256 ≈ 172 Hz。
 * FFT_BANDS=20：频段数（非线性划分，低频段窄、高频段宽，模仿人耳听觉曲线）。
 * BAR_MAX_H=80：频谱柱形最大高度（像素），对应满幅音频。
 * BAR_W=12：单个柱形宽度（像素）。
 * BAR_GAP=3：柱形间距（像素）。
 * SPECTRUM_H=100：频谱区域总高度（像素）。
 * SPECTRUM_Y=40：频谱区域顶部 y 坐标（相对于播放器容器）。
 * ================================================================== */
#define FFT_SIZE      256
#define FFT_BANDS     20
#define BAR_MAX_H     80
#define BAR_W         12
#define BAR_GAP       3
#define SPECTRUM_H    100
#define SPECTRUM_Y    40

/**
 * 频段分割点表（s_band_starts[b] ~ s_band_starts[b+1] 构成第 b 个频段的 FFT bin 范围）
 * FFT_SIZE=256 时只取前 128 个 bin（0~127 Hz 段）。
 * 低频段间隔小（2~4 个 bin），高频段间隔大（6~8 个 bin）——模拟对数频率轴。
 */
static const uint8_t s_band_starts[FFT_BANDS + 1] = {
    0, 2, 4, 6, 9, 12, 16, 21, 27, 34,
    43, 53, 64, 76, 89, 96, 102, 108, 114, 120, 128
};

/* ================================================================== */
/* 静态变量
 *
 * 说明：所有界面对象指针都用 NULL 初始化，便于在销毁时安全检查。
 * LVGL 的对象树：icon_in_obj（根容器）→ s_lib_cont 或 s_player_cont（子页面）
 * ================================================================== */

/**
 * 用户正在拖动进度条的标志。
 * 拖动期间暂停进度定时器的自动更新，防止滑动条被后台计算值"抢走"。
 */
static bool       s_user_seeking      = false;

/* ——— 文件库界面控件（s_show_library 创建，切换时销毁）——— */
static lv_obj_t  *s_lib_cont          = NULL;  /**< 文件库全屏容器 */
static lv_obj_t  *s_music_list        = NULL;  /**< 文件列表下拉框（lv_dropdown）*/
static lv_obj_t  *s_label_folder_select = NULL;/**< 显示当前选定文件夹路径 */
static lv_obj_t  *s_lbl_vol_val       = NULL;  /**< 当前音量数值标签（橙色）*/
static lv_obj_t  *s_volume_slider_lib = NULL;  /**< 文件库音量滑动条 0-100 */

/* ——— 播放器界面控件（s_show_player 创建，切换时销毁）——— */
static lv_obj_t  *s_player_cont       = NULL;  /**< 播放器全屏深色容器 */
static lv_obj_t  *s_lbl_track_name    = NULL;  /**< 当前曲目名（标题栏滚动字幕）*/
static lv_obj_t  *s_label_play_pause  = NULL;  /**< 播放/暂停图标（LV_SYMBOL_PLAY/PAUSE）*/
static lv_obj_t  *s_progress_slider   = NULL;  /**< 播放进度条（0..1000）*/
static lv_obj_t  *s_label_time_cur    = NULL;  /**< 当前播放时间 "M:SS" */
static lv_obj_t  *s_label_time_total  = NULL;  /**< 总时长 "M:SS"（由文件大小估算）*/
static lv_obj_t  *s_bars[FFT_BANDS];           /**< 20 个频谱柱形对象数组 */

/* ——— LVGL 定时器（在 s_show_player 中创建，返回文件库时销毁）——— */
/**
 * s_progress_timer（500 ms）：每 0.5 s 拉取 pcm_bytes_written 计算播放进度。
 * s_fft_timer     （100 ms）：每 0.1 s 做一轮 FFT 并更新柱形高度。
 * 注意：LVGL 定时器回调运行在 LVGL 任务上下文，无需手动上锁。
 */
static lv_timer_t *s_progress_timer   = NULL;
static lv_timer_t *s_fft_timer        = NULL;

/* ——— 文件夹选择覆盖层控件（s_open_folder_select 创建，确认/取消时销毁）——— */
static lv_obj_t  *s_folder_page       = NULL;  /**< 全屏文件夹选择浮层 */
static lv_obj_t  *s_folder_list       = NULL;  /**< 文件夹列表（lv_list）*/
static lv_obj_t  *s_folder_path_label = NULL;  /**< 标题栏当前路径标签 */
static lv_obj_t  *s_bottom_bar        = NULL;  /**< 底部"进入/选择"操作栏（默认隐藏）*/
static lv_obj_t  *s_selected_btn      = NULL;  /**< 当前高亮选中的文件夹按钮 */

/**
 * 文件夹导航状态：记录当前路径和进入深度，用于"返回"操作时截断路径。
 * depth=0 表示在根目录（SD_MOUNT_POINT），depth++ 表示进入子目录。
 */
static struct {
    int32_t depth;       /**< 当前导航深度（0=根目录）*/
    char    current[256];/**< 当前目录绝对路径字符串 */
} s_folder_nav;

/* ================================================================== */
/* FFT 缓冲区
 *
 * 双缓冲无锁交换：audio 任务写 s_pcm_buf[s_pcm_write_idx]，
 * FFT 定时器读 s_pcm_buf[s_pcm_write_idx ^ 1]。
 * 缓冲区满时（s_pcm_filled >= FFT_SIZE）用 XOR 切换写指针并清零计数。
 * ================================================================== */
static int16_t           s_pcm_buf[2][FFT_SIZE]; /**< 双缓冲 PCM：各存 256 个 int16 采样 */
static volatile uint8_t  s_pcm_write_idx = 0;    /**< 当前写缓冲索引（0 或 1），volatile 保证对 FFT 侧可见 */
static volatile int32_t  s_pcm_filled    = 0;    /**< 当前写缓冲已填充采样数，满后切换缓冲 */
static float             s_fft_buf[FFT_SIZE * 2];/**< FFT 输入：交织实部/虚部（实部=PCM×Hann，虚部=0）*/
static float             s_hann_table[FFT_SIZE]; /**< 预计算 Hann 窗系数，s_fft_init 中一次性生成 */
static float             s_band_mag[FFT_BANDS];  /**< 各频段归一化幅值（0.0~1.0），每帧更新 */

/* ================================================================== */
/* 按钮样式
 *
 * LVGL 的 lv_style_t 结构体不可在栈上临时创建后传给按钮——按钮只保存
 * 指针，若样式在栈上被释放则行为未定义。因此这里用 static 结构体一次
 * 初始化，整个音乐模块生命周期内复用。
 * style_no_outline：按钮获得焦点时去掉默认蓝色轮廓（改善深色主题观感）。
 * style_white_bg：  用于需要纯白底的按钮（文件库中的卡片式按钮）。
 * ================================================================== */
typedef struct {
    lv_style_t style_no_outline; /**< 无焦点轮廓样式，用于所有播放控制按钮 */
    lv_style_t style_white_bg;   /**< 纯白底样式，用于文件库卡片按钮 */
} s_btn_style_t;

static s_btn_style_t s_btn_styles;

/**
 * @brief 初始化按钮公共样式（在 view_music_show 最开始调用一次）
 *
 * 在模块进入时统一初始化，避免 s_show_player / s_show_library
 * 多次重复 lv_style_init。
 */
static void s_init_btn_styles(void)
{
    lv_style_init(&s_btn_styles.style_no_outline);
    lv_style_set_outline_width(&s_btn_styles.style_no_outline, 0); /* 隐藏焦点轮廓 */

    lv_style_init(&s_btn_styles.style_white_bg);
    lv_style_set_bg_opa(&s_btn_styles.style_white_bg, LV_OPA_100);
    lv_style_set_bg_color(&s_btn_styles.style_white_bg, lv_color_make(255, 255, 255));
    lv_style_set_shadow_width(&s_btn_styles.style_white_bg, 0);   /* 去掉按钮阴影 */
}

/* ================================================================== */
/* 工具函数                                                            */
/* ================================================================== */

/**
 * @brief 将秒数格式化为 "M:SS" 字符串（如 125 → "2:05"）
 *
 * 选用 "M:SS" 而非 "MM:SS"：对于 0~59 分钟的音乐文件，前导零没有必要，
 * 视觉上更简洁（参考 iOS 音乐播放器风格）。
 *
 * @param seconds 总秒数（非负）
 * @param buf     输出缓冲区
 * @param len     缓冲区大小
 */
static void s_format_time(int32_t seconds, char *buf, size_t len)
{
    int32_t m = seconds / 60;
    int32_t s = seconds % 60;
    snprintf(buf, len, "%d:%02d", (int)m, (int)s); /* %02d 保证秒始终两位，如 "2:05" */
}

/**
 * @brief 根据归一化幅值（0.0~1.0）返回频谱柱形颜色
 *
 * 颜色分三段，模仿 VU Meter 经典配色：
 *   0.00 ~ 0.50 → 绿色  #4caf50（正常音量）
 *   0.50 ~ 0.75 → 黄色  #ffeb3b（较高，需注意）
 *   0.75 ~ 1.00 → 红色  #f44336（峰值区，过载警告色）
 *
 * @param ratio 归一化幅值（s_band_mag[b]）
 * @return lv_color_t 对应颜色
 */
static lv_color_t s_spectrum_color(float ratio)
{
    if (ratio < 0.5f) {
        return lv_color_make(0x4c, 0xaf, 0x50); /* 绿色：安全区 */
    } else if (ratio < 0.75f) {
        return lv_color_make(0xff, 0xeb, 0x3b); /* 黄色：警告区 */
    } else {
        return lv_color_make(0xf4, 0x43, 0x36); /* 红色：过载区 */
    }
}

/* ================================================================== */
/* FFT 初始化与 PCM 钩子
 *
 * 【FFT 流程概述】
 *   1. s_fft_init()：预计算 Hann 窗系数（cos 公式），初始化 ESP-DSP FFT 状态机。
 *   2. s_pcm_hook()：audio 任务每次解码出一批 PCM 样本时回调，负责填充双缓冲。
 *   3. s_fft_timer_cb()：每 100ms 在 LVGL 任务中读缓冲、做 FFT、更新柱形。
 * ================================================================== */

/**
 * @brief FFT 一次性初始化（在 view_music_show 调用）
 *
 * Hann 窗：w(n) = 0.5 × (1 - cos(2π·n/(N-1)))
 * 作用：减少 FFT 的频谱泄漏（将时域窗口两端平滑衰减到 0，
 *       避免矩形窗造成的频率"扩散"现象）。
 *
 * dsps_fft2r_init_fc32(NULL, FFT_SIZE)：向 ESP-DSP 申请旋转因子表（twiddle factor）。
 * 传 NULL 让库自行分配内部缓冲，FFT_SIZE 必须是 2 的幂（256=2^8）。
 */
static void s_fft_init(void)
{
    /* 预计算 Hann 窗，避免每帧重复 cosf 运算 */
    for (int32_t i = 0; i < FFT_SIZE; i++) {
        s_hann_table[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i / (float)(FFT_SIZE - 1)));
    }
    memset(s_band_mag, 0, sizeof(s_band_mag));       /* 幅值清零，避免残留上次播放数据 */
    memset(s_pcm_buf,  0, sizeof(s_pcm_buf));        /* PCM 缓冲清零，防止噪声首帧 */
    s_pcm_write_idx = 0;                             /* 从缓冲 0 开始写 */
    s_pcm_filled    = 0;                             /* 已填充数量清零 */
    dsps_fft2r_init_fc32(NULL, FFT_SIZE);            /* 初始化旋转因子表（内部 malloc, AES3 加速）*/
}

/**
 * @brief PCM 钩子函数（运行于 audio 任务，必须极短，不可调用 LVGL API）
 *
 * 每次 audio_player 解码一批 PCM 后调用此函数，将样本写入当前写缓冲。
 *
 * 立体声抽取：输入 samples[] 为交织 L/R 格式（L[0],R[0],L[1],R[1]...），
 * 此处 i+=2 只取左声道，足以反映音频内容且节省一半 FFT 计算量。
 *
 * 双缓冲切换：缓冲满（s_pcm_filled >= FFT_SIZE）时，用 XOR 切换写指针，
 * FFT 定时器随即从另一个缓冲读数据，无需互斥锁（单写单读）。
 *
 * @param samples     交织立体声 int16 PCM 数组（L,R,L,R...）
 * @param num_samples 总样本数（包括左右声道，是实际音频帧数的 2 倍）
 */
static void s_pcm_hook(const int16_t *samples, int32_t num_samples)
{
    int32_t i = 0;
    while (i < num_samples && s_pcm_filled < FFT_SIZE) {
        s_pcm_buf[s_pcm_write_idx][s_pcm_filled] = samples[i];
        s_pcm_filled++;
        i += 2; /* 双声道取左声道，跳过右声道 */
    }
    if (s_pcm_filled >= FFT_SIZE) {
        /* 缓冲已满：切换写指针，让 FFT 定时器读旧缓冲，当前任务继续写新缓冲 */
        s_pcm_write_idx ^= 1;
        s_pcm_filled = 0;
    }
}

/* ================================================================== */
/* 进度定时器（500ms）
 *
 * 以 PCM 字节流量反推播放时间，而不依赖解码器的时间戳 API，原因：
 *   - esp-audio-player 未暴露精确的 PTS 接口
 *   - PCM 原始数据以固定比特率（CBR of WAV） 或 近似比特率（MP3 平均）输出
 *   - 对于进度条这类低精度展示场景（误差 <1s 用户无感知），此方法足够
 *
 * 公式说明：
 *   bytes_per_sec = sample_rate × channels × (bits / 8)
 *   elapsed_s     = pcm_bytes_written / bytes_per_sec        ← 实际已播放
 *   duration_s    = file_size × 8 / bit_rate (128000 bps)   ← 由文件大小估算总长
 *   progress      = elapsed_s * 1000 / duration_s           ← 进度条范围 0..1000
 *
 * ================================================================== */

/**
 * @brief 进度定时器回调（每 500ms 由 LVGL 任务调用）
 *
 * 运行在 LVGL 任务中，可直接操作 LVGL 对象，无需加锁。
 * 用户拖动（s_user_seeking=true）期间跳过，避免手动拖动被覆盖。
 */
static void s_progress_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_user_seeking) return; /* 用户正在拖动时，不自动推进进度 */
    audio_player_state_t state = audio_player_get_state();
    if (state != AUDIO_PLAYER_STATE_PLAYING) return; /* 未在播放则进度不变 */

    /* 从 music_ctrl 获取音频格式参数：声道数、位深、采样率 */
    uint8_t  channels    = music_ctrl_get_channels();
    uint8_t  bits        = music_ctrl_get_bits();
    uint32_t sr          = music_ctrl_get_sample_rate();
    /* 已向 I2S DMA 写入的原始 PCM 字节数（累计值，重新播放会清零）*/
    size_t   pcm_written = music_ctrl_get_pcm_bytes_written();
    /* MP3 文件原始大小（字节），用于估算总时长 */
    size_t   file_size   = music_ctrl_get_file_size();

    /* PCM 每秒字节数：例如 44100Hz×2ch×16bit/8 = 176400 B/s */
    int32_t bytes_per_sec = (int32_t)((uint32_t)sr * channels * (bits / 8));
    if (bytes_per_sec == 0) return; /* 尚未获取到格式信息，跳过本次 */

    int32_t elapsed_s  = (int32_t)(pcm_written / (size_t)bytes_per_sec);
    /* 按 128kbps CBR MP3 估算总时长：file_size × 8 bit / 128000 bps */
    int32_t duration_s = (int32_t)((int64_t)file_size * 8 / 128000);
    if (duration_s <= 0) duration_s = 1; /* 防止除零 */

    /* 将进度映射到 0..1000（LVGL slider 量程），保证不超过最大值 */
    int32_t progress = (int32_t)((int64_t)elapsed_s * 1000 / duration_s);
    if (progress > 1000) progress = 1000;

    if (s_progress_slider) {
        lv_slider_set_value(s_progress_slider, progress, LV_ANIM_ON); /* LV_ANIM_ON：用动画平滑移动滑块 */
    }

    char buf[16];
    if (s_label_time_cur) {
        s_format_time(elapsed_s, buf, sizeof(buf));
        lv_label_set_text(s_label_time_cur, buf);
    }
    if (s_label_time_total) {
        s_format_time(duration_s, buf, sizeof(buf));
        lv_label_set_text(s_label_time_total, buf);
    }
}

/* ================================================================== */
/* FFT 定时器（100ms）
 *
 * 完整 FFT 管线（每 100ms 执行一次）：
 *   1. 非播放状态：所有 s_band_mag[b] × 0.85 -> 缓慢衰减，柱形自然落下
 *   2. 播放状态：
 *      a. 从"读缓冲"（write_idx ^ 1）拷贝 256 个 int16 样本
 *      b. 将每个样本归一化为 float（/32768）并乘 Hann 窗
 *      c. 交织写入 s_fft_buf（实部=样本×窗，虚部=0）
 *      d. dsps_fft2r_fc32_aes3：原地 radix-2 Cooley-Tukey FFT（AES3 硬件加速）
 *      e. dsps_bit_rev2r_fc32：bit-reversal（FFT 输出地址重排）
 *      f. 遍历 20 个频段，在 bin 范围内取幅值峰值
 *      g. 转 dB（20log10(mag)），归一化到 0..1（假设动态范围 -72~0 dB）
 *      h. 更新 s_band_mag[b]: 上升取峰值，下降乘 0.75（慢衰减平滑视觉）
 *      i. 根据高度和幅值更新柱形颜色（绿/黄/红）
 *
 * dB 归一化：norm = (dB + 72) / 72
 *   -72 dB → norm=0（无声）
 *     0 dB → norm=1（全幅）
 *   常见语音/音乐峰值约 -20~-6 dB，对应 norm ≈ 0.72~0.92，柱形基本满幅。
 * ================================================================== */

/**
 * @brief FFT 定时器回调（每 100ms，LVGL 任务上下文）
 */
static void s_fft_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (audio_player_get_state() != AUDIO_PLAYER_STATE_PLAYING) {
        /* 非播放：缓慢衰减，所有柱形逐渐落到最小高度 2px */
        for (int32_t b = 0; b < FFT_BANDS; b++) {
            s_band_mag[b] *= 0.85f; /* 每帧 × 0.85，约 1.6s 衰减到 10% */
            int32_t bar_h = (int32_t)(s_band_mag[b] * (float)BAR_MAX_H);
            if (bar_h < 2) bar_h = 2; /* 最小 2px，保持柱形可见 */
            if (s_bars[b]) {
                lv_obj_set_height(s_bars[b], bar_h);
                lv_obj_align(s_bars[b], LV_ALIGN_BOTTOM_LEFT,
                             b * (BAR_W + BAR_GAP) + 10, 0); /* 对齐底部，高度向上生长 */
            }
        }
        return;
    }

    /* 从"读缓冲"取数据（读写缓冲通过 XOR 分离，无需互斥锁）*/
    uint8_t read_idx = s_pcm_write_idx ^ 1;
    for (int32_t i = 0; i < FFT_SIZE; i++) {
        /* int16 (-32768~32767) 归一化为 float (-1.0~1.0) 并加 Hann 窗 */
        float sample = (float)s_pcm_buf[read_idx][i] / 32768.0f;
        s_fft_buf[2 * i]     = sample * s_hann_table[i]; /* 实部 = 加窗样本 */
        s_fft_buf[2 * i + 1] = 0.0f;                     /* 虚部 = 0（实信号）*/
    }

    /* ESP-DSP 原地 FFT：输入交织复数 [re0,im0,re1,im1,...] */
    dsps_fft2r_fc32_aes3(s_fft_buf, FFT_SIZE);   /* AES3 硬件加速 radix-2 FFT */
    dsps_bit_rev2r_fc32(s_fft_buf, FFT_SIZE);     /* bit-reversal 重排，使输出按频率升序 */

    for (int32_t b = 0; b < FFT_BANDS; b++) {
        /* 在当前频段的 bin 范围内找最大幅值（峰值检测，比平均值更符合视觉直觉）*/
        float peak = 0.0f;
        for (int32_t k = s_band_starts[b]; k < s_band_starts[b + 1]; k++) {
            float re  = s_fft_buf[2 * k];
            float im  = s_fft_buf[2 * k + 1];
            /* 幅值 = sqrt(re^2+im^2)，除以 (FFT_SIZE/2) 归一化（消除 FFT 增益）*/
            float mag = sqrtf(re * re + im * im) / (FFT_SIZE / 2.0f);
            if (mag > peak) peak = mag;
        }

        /* 转 dB，归一化到 0..1（-72dB 为地板，避免 log10(0)=−∞）*/
        float db   = 20.0f * log10f(peak + 1e-6f); /* +1e-6 防止 log10(0) */
        float norm = (db + 72.0f) / 72.0f;         /* 动态范围假设 -72dB ~ 0dB */
        if (norm < 0.0f) norm = 0.0f;
        if (norm > 1.0f) norm = 1.0f;

        /* 幅值更新：快速上升（直接取新峰值），缓慢下降（混合旧值，平滑视觉）*/
        if (norm > s_band_mag[b]) {
            s_band_mag[b] = norm;             /* 上升：立即跟随，贴合音乐节拍 */
        } else {
            s_band_mag[b] = s_band_mag[b] * 0.75f + norm * 0.25f; /* 下降：EMA 平滑 */
        }

        /* 映射到像素高度（最小 2px 保持可见）*/
        int32_t bar_h = (int32_t)(s_band_mag[b] * (float)BAR_MAX_H);
        if (bar_h < 2) bar_h = 2;

        if (s_bars[b]) {
            lv_obj_set_height(s_bars[b], bar_h);
            /* LV_ALIGN_BOTTOM_LEFT + 手动偏移：左起第 b 列，从容器底部向上生长 */
            lv_obj_align(s_bars[b], LV_ALIGN_BOTTOM_LEFT,
                         b * (BAR_W + BAR_GAP) + 10, 0);
            /* 根据幅值动态切换颜色（绿/黄/红）*/
            lv_obj_set_style_bg_color(s_bars[b],
                                      s_spectrum_color(s_band_mag[b]),
                                      LV_PART_MAIN);
        }
    }
}

/* ================================================================== */
/* music_ctrl 事件回调
 *
 * music_ctrl 在 Controller 层，当播放状态发生变化时通过此回调通知 View 层
 * 更新界面。此回调通常在 audio 任务中被调用，但 music_ctrl 内部保证切换
 * 到 LVGL 任务（通过 lv_async_call）后再调用，因此可以直接操作 LVGL 对象。
 * ================================================================== */

/**
 * @brief music_ctrl 事件回调（由 music_ctrl 保证在 LVGL 上下文中调用）
 *
 * @param evt   事件类型（TRACK_CHANGED / PLAYING / PAUSED）
 * @param param 附加数据（TRACK_CHANGED 时为 int32_t* 曲目索引指针）
 */
static void s_on_music_evt(music_evt_t evt, void *param)
{
    switch (evt) {
    case MUSIC_EVT_TRACK_CHANGED: {
        /* 曲目切换：同步更新下拉列表选中项和标题栏曲名 */
        int32_t idx = *(int32_t *)param;
        if (s_music_list) {
            lv_dropdown_set_selected(s_music_list, (uint16_t)idx); /* 同步文件库下拉选中 */
        }
        if (s_lbl_track_name) {
            const char *name = music_ctrl_get_filename(idx);
            if (name) lv_label_set_text(s_lbl_track_name, name);
        }
        if (s_label_play_pause) {
            /* 切换曲目即代表开始播放，更新为暂停图标（表示"可以暂停"）*/
            lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PAUSE);
        }
        break;
    }
    case MUSIC_EVT_PLAYING:
        /* 恢复播放事件：更新为暂停图标 */
        if (s_label_play_pause) {
            lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PAUSE);
        }
        break;
    case MUSIC_EVT_PAUSED:
        /* 暂停事件：更新为播放图标 */
        if (s_label_play_pause) {
            lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PLAY);
        }
        break;
    default:
        break;
    }
}

/* ================================================================== */
/* 文件夹选择覆盖层
 *
 * 设计思路：
 *   文件夹浏览器是完全独立的全屏浮层（s_folder_page），叠加在文件库之上。
 *   用户导航目录时原地重建 s_folder_list 内容（s_refresh_folder_list），
 *   不使用 lv_win 或 lv_tabview，以最小化内存占用。
 *
 * 用户操作流程：
 *   ① 点击"选择音乐文件夹"按钮 → s_open_folder_select
 *   ② 浏览目录 → 单击文件夹按钮高亮（s_folder_btn_cb），底部操作栏出现
 *   ③ 点击"进入" → 进入子目录（s_btn_folder_enter_cb）
 *   ④ 点击"选择" → 以当前路径为音乐目录（s_btn_folder_confirm_cb）
 *   ⑤ 点击"←"  → 返回上级/关闭浮层（s_btn_folder_back_cb）
 *   ⑥ 点击空白区域 → 取消选中但不关闭（s_folder_list_bg_cb）
 * ================================================================== */

/* 前向声明（函数之间互相调用）*/
static void s_btn_folder_enter_cb(lv_event_t *e);
static void s_refresh_folder_list(void);
static void s_show_library(void);
static void s_show_player(void);
static void s_rebuild_dropdown(void);

/**
 * @brief 文件夹列表背景点击回调：取消高亮选中，隐藏底部操作栏
 */
static void s_folder_list_bg_cb(lv_event_t *e)
{
    (void)e;
    if (s_selected_btn) {
        lv_obj_set_style_bg_opa(s_selected_btn, LV_OPA_TRANSP, 0); /* 去掉蓝色半透明高亮 */
        s_selected_btn = NULL;
    }
    lv_obj_add_flag(s_bottom_bar, LV_OBJ_FLAG_HIDDEN); /* 无选中时隐藏操作栏 */
}

/**
 * @brief 文件夹列表项（单个文件夹按钮）点击回调：高亮选中并显示操作栏
 */
static void s_folder_btn_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    /* 先去掉上次选中项的高亮 */
    if (s_selected_btn) {
        lv_obj_set_style_bg_opa(s_selected_btn, LV_OPA_TRANSP, 0);
    }
    s_selected_btn = btn;
    lv_obj_set_style_bg_opa(s_selected_btn, LV_OPA_50, 0);          /* 50% 不透明蓝色高亮 */
    lv_obj_set_style_bg_color(s_selected_btn, lv_color_hex(0x4fc3f7), 0);
    lv_obj_clear_flag(s_bottom_bar, LV_OBJ_FLAG_HIDDEN);            /* 显示"进入/选择"操作栏 */
}

/**
 * @brief "进入子目录"回调：将选中文件夹名追加到当前路径并重建列表
 */
static void s_btn_folder_enter_cb(lv_event_t *e)
{
    (void)e;
    if (!s_selected_btn) return;
    const char *name = lv_list_get_btn_text(s_folder_list, s_selected_btn);
    if (!name) return;
    size_t cur_len  = strlen(s_folder_nav.current);
    size_t name_len = strlen(name);
    /* 防止路径溢出（current[] 长度 256）*/
    if (cur_len + 1 + name_len >= sizeof(s_folder_nav.current)) return;
    /* 追加 "/" + 文件夹名 */
    snprintf(s_folder_nav.current + cur_len,
             sizeof(s_folder_nav.current) - cur_len, "/%s", name);
    s_folder_nav.depth++;     /* 深度+1，便于"返回"时知道是否需要截断路径 */
    lvgl_port_lock(0);        /* 进入 LVGL 临界区（此回调已在 LVGL 上下文，理论上无需锁，但s_refresh含有条件分支） */
    s_refresh_folder_list();
    lvgl_port_unlock();
}

/**
 * @brief 重建音乐文件下拉列表（目录切换后调用）
 *
 * music_ctrl_scan_dir 扫描完成后，从 music_ctrl 拉取文件名重建 lv_dropdown。
 * 若无 MP3 文件则显示提示文本，并重置进度/时间标签。
 */
static void s_rebuild_dropdown(void)
{
    int32_t cnt = music_ctrl_get_file_count();
    if (cnt > 0) {
        if (s_music_list) {
            lv_dropdown_clear_options(s_music_list);
            for (int32_t i = 0; i < cnt; i++) {
                lv_dropdown_add_option(s_music_list, music_ctrl_get_filename(i), (uint16_t)i);
            }
            lv_dropdown_set_selected(s_music_list, 0); /* 默认选中第一首 */
        }
    } else {
        if (s_music_list) {
            lv_dropdown_set_options(s_music_list, "（无 MP3 文件）");
        }
        if (s_label_folder_select) {
            lv_label_set_text(s_label_folder_select, "该文件夹无 MP3 文件");
        }
    }
    /* 无论是否有文件，重置播放状态指示 */
    if (s_label_play_pause) {
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PLAY);
    }
    if (s_progress_slider) {
        lv_slider_set_value(s_progress_slider, 0, LV_ANIM_OFF);
    }
    if (s_label_time_cur)   lv_label_set_text(s_label_time_cur,   "0:00");
    if (s_label_time_total) lv_label_set_text(s_label_time_total, "0:00");
}

/**
 * @brief "选择此目录"回调：停止当前播放，扫描新目录，关闭浮层并重建列表
 */
static void s_btn_folder_confirm_cb(lv_event_t *e)
{
    (void)e;
    char target[512];
    if (s_selected_btn) {
        /* 选中了某个文件夹：路径 = current + "/" + name */
        const char *name = lv_list_get_btn_text(s_folder_list, s_selected_btn);
        if (name) {
            snprintf(target, sizeof(target), "%s/%s", s_folder_nav.current, name);
        } else {
            strncpy(target, s_folder_nav.current, sizeof(target) - 1);
        }
    } else {
        /* 未选中子文件夹：直接使用当前路径 */
        strncpy(target, s_folder_nav.current, sizeof(target) - 1);
    }
    target[sizeof(target) - 1] = '\0';

    /* 先暂停，防止切目录时旧文件继续播放 */
    if (audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING) {
        audio_player_pause();
    }
    music_ctrl_scan_dir(target); /* 扫描目标目录（会填充 music_ctrl 内部文件列表）*/

    lvgl_port_lock(0);
    lv_obj_del(s_folder_page);  /* 销毁浮层及其所有子控件 */
    s_folder_page = NULL;
    if (s_label_folder_select) {
        lv_label_set_text(s_label_folder_select, target); /* 显示已选路径 */
    }
    s_rebuild_dropdown(); /* 用新目录的文件重建下拉列表 */
    lvgl_port_unlock();
}

/**
 * @brief "返回上级"回调
 *
 * depth > 0：截断路径末尾 "/" 后的目录名（strrchr 找最后一个斜杠），返回上层。
 * depth = 0：已在根目录，直接关闭浮层。
 */
static void s_btn_folder_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_folder_nav.depth > 0) {
        /* 找到路径最后一个 '/'，截断 */
        char *slash = strrchr(s_folder_nav.current, '/');
        if (slash && slash != s_folder_nav.current) *slash = '\0';
        s_folder_nav.depth--;
        lvgl_port_lock(0);
        s_refresh_folder_list(); /* 重新列出上级目录内容 */
        lvgl_port_unlock();
    } else {
        /* 根目录再往回就是关闭浮层 */
        lvgl_port_lock(0);
        lv_obj_del(s_folder_page);
        s_folder_page = NULL;
        lvgl_port_unlock();
    }
}

/**
 * @brief 刷新文件夹列表（进入子目录或返回上级时调用）
 *
 * 使用 POSIX opendir/readdir 遍历 s_folder_nav.current 目录，
 * 将所有子目录（d_type == DT_DIR）作为按钮添加到 lv_list。
 * 跳过 "." 和 ".." 以防止导航错误。
 *
 * 注意：调用者必须在此调用前后持有 LVGL 锁（已由调用方负责）。
 */
static void s_refresh_folder_list(void)
{
    lv_obj_clean(s_folder_list);       /* 清空旧列表 */
    s_selected_btn = NULL;
    lv_obj_add_flag(s_bottom_bar, LV_OBJ_FLAG_HIDDEN); /* 刷新时隐藏操作栏 */
    lv_label_set_text(s_folder_path_label, s_folder_nav.current); /* 更新标题栏路径 */

    DIR *dir = opendir(s_folder_nav.current);
    if (!dir) {
        lv_list_add_text(s_folder_list, "无法打开目录");
        return;
    }

    struct dirent *ent;
    bool has_folder = false;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_type != DT_DIR) continue;               /* 只显示目录 */
        if (strcmp(ent->d_name, ".") == 0 ||
            strcmp(ent->d_name, "..") == 0) continue;      /* 跳过特殊目录 */
        lv_obj_t *btn = lv_list_add_btn(s_folder_list, LV_SYMBOL_DIRECTORY, ent->d_name);
        /* 文件夹图标放大到 24px */
        lv_obj_t *icon = lv_obj_get_child(btn, 0);
        lv_obj_set_style_text_font(icon, &lv_font_montserrat_24, 0);
        lv_obj_add_event_cb(btn, s_folder_btn_cb, LV_EVENT_CLICKED, NULL);
        has_folder = true;
    }
    closedir(dir);

    if (!has_folder) {
        lv_list_add_text(s_folder_list, "（无子文件夹）"); /* 无子目录时提示 */
    }
}

/**
 * @brief 打开文件夹选择浮层（文件库中"选择音乐文件夹"按钮的回调）
 *
 * 创建全屏浮层（lv_obj_create 直接挂在 lv_scr_act），包含：
 *   - 橙色标题栏（带"←"返回按钮和当前路径标签）
 *   - 文件夹列表（LV_LIST，可滚动）
 *   - 底部操作栏（默认隐藏，选中后显示"进入/选择"按钮）
 */
static void s_open_folder_select(lv_event_t *e)
{
    (void)e;
    s_folder_nav.depth = 0;
    strncpy(s_folder_nav.current, SD_MOUNT_POINT, sizeof(s_folder_nav.current) - 1);
    s_folder_nav.current[sizeof(s_folder_nav.current) - 1] = '\0';
    s_selected_btn = NULL;

    lvgl_port_lock(0);

    s_folder_page = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_folder_page, 320, 240);
    lv_obj_set_style_radius(s_folder_page, 0, 0);
    lv_obj_set_style_pad_all(s_folder_page, 0, 0);
    lv_obj_set_style_border_width(s_folder_page, 0, 0);
    lv_obj_set_style_bg_color(s_folder_page, lv_color_hex(0xffffff), 0);

    lv_obj_t *title_bar = lv_obj_create(s_folder_page);
    lv_obj_set_size(title_bar, 320, 40);
    lv_obj_set_style_pad_all(title_bar, 0, 0);
    lv_obj_align(title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0xf87c30), 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);

    lv_obj_t *btn_back = lv_btn_create(title_bar);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_folder_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_back, LV_ALIGN_CENTER, -10, 0);

    s_folder_path_label = lv_label_create(title_bar);
    lv_label_set_text(s_folder_path_label, s_folder_nav.current);
    lv_obj_set_style_text_color(s_folder_path_label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_folder_path_label, &font_alipuhui20, 0);
    lv_label_set_long_mode(s_folder_path_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(s_folder_path_label, 200);
    lv_obj_align(s_folder_path_label, LV_ALIGN_CENTER, 20, 0);

    s_folder_list = lv_list_create(s_folder_page);
    lv_obj_set_size(s_folder_list, 320, 160);
    lv_obj_align(s_folder_list, LV_ALIGN_TOP_LEFT, 0, 40);
    lv_obj_set_style_border_width(s_folder_list, 0, 0);
    lv_obj_set_style_text_font(s_folder_list, &font_alipuhui20, 0);
    lv_obj_set_scrollbar_mode(s_folder_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_folder_list, s_folder_list_bg_cb, LV_EVENT_CLICKED, NULL);

    s_bottom_bar = lv_obj_create(s_folder_page);
    lv_obj_set_size(s_bottom_bar, 320, 40);
    lv_obj_align(s_bottom_bar, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_pad_all(s_bottom_bar, 5, 0);
    lv_obj_set_style_bg_color(s_bottom_bar, lv_color_hex(0xeeeeee), 0);
    lv_obj_set_style_border_width(s_bottom_bar, 0, 0);
    lv_obj_add_flag(s_bottom_bar, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *btn_enter = lv_btn_create(s_bottom_bar);
    lv_obj_set_size(btn_enter, 100, 30);
    lv_obj_align(btn_enter, LV_ALIGN_LEFT_MID, 20, 0);
    lv_obj_set_style_bg_color(btn_enter, lv_color_hex(0xf87c30), 0);
    lv_obj_add_event_cb(btn_enter, s_btn_folder_enter_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_enter = lv_label_create(btn_enter);
    lv_label_set_text(lbl_enter, "进入");
    lv_obj_set_style_text_font(lbl_enter, &font_alipuhui20, 0);
    lv_obj_center(lbl_enter);

    lv_obj_t *btn_confirm = lv_btn_create(s_bottom_bar);
    lv_obj_set_size(btn_confirm, 100, 30);
    lv_obj_align(btn_confirm, LV_ALIGN_RIGHT_MID, -20, 0);
    lv_obj_set_style_bg_color(btn_confirm, lv_color_hex(0x4caf50), 0);
    lv_obj_add_event_cb(btn_confirm, s_btn_folder_confirm_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_confirm = lv_label_create(btn_confirm);
    lv_label_set_text(lbl_confirm, "选择");
    lv_obj_set_style_text_font(lbl_confirm, &font_alipuhui20, 0);
    lv_obj_center(lbl_confirm);

    s_refresh_folder_list();
    lvgl_port_unlock();
}

/* ================================================================== */
/* 界面一：文件库
 *
 * 布局 (320×240)：
 *   y=0   ~39  │ 橙色标题栏（"音乐播放器" + 返回主页按钮）
 *   y=52  ~87  │ 文件夹选择按钮（显示当前路径）
 *   y=96  ~138 │ 音乐文件下拉列表（lv_dropdown）
 *   y=144 ~168 │ 音量标题 + 数值
 *   y=170 ~180 │ 音量滑动条
 *   y=188 ~240 │ "进入播放器" 大按钮
 * ================================================================== */

/**
 * @brief 音量滑动条回调：读取滑动条当前值，调用 music_ctrl 设置硬件音量
 */
static void s_volume_lib_cb(lv_event_t *e)
{
    (void)e;
    if (!s_volume_slider_lib) return;
    int32_t vol = lv_slider_get_value(s_volume_slider_lib);
    music_ctrl_set_volume((uint8_t)vol);         /* 通过 ctrl 层设置 ES8311 DAC 音量 */
    if (s_lbl_vol_val) {
        lv_label_set_text_fmt(s_lbl_vol_val, "%d", (int)vol); /* 同步更新数值标签 */
    }
}

/**
 * @brief "进入播放器"按钮回调：销毁文件库界面，创建播放器界面
 *
 * 注意：销毁时需将所有 s_lib_cont 相关指针清 NULL，
 * 否则 s_on_music_evt 等回调中的空指针检查将失效。
 */
static void s_btn_enter_player_cb(lv_event_t *e)
{
    (void)e;
    if (s_lib_cont) {
        lv_obj_del(s_lib_cont);   /* 删除文件库容器及其所有子控件 */
        s_lib_cont            = NULL;
        s_music_list          = NULL;
        s_label_folder_select = NULL;
        s_lbl_vol_val         = NULL;
        s_volume_slider_lib   = NULL;
    }
    s_show_player(); /* 切换到播放器 */
}

/**
 * @brief 下拉列表选曲回调：选中/切换歌曲
 *
 * 若当前正在播放（AUDIO_PLAYER_STATE_PLAYING），立即切换并继续播放。
 * 若当前未播放，切换到对应曲目但保持暂停状态（用户可在播放器中点播放）。
 */
static void s_music_list_cb(lv_event_t *e)
{
    (void)e;
    if (!s_music_list) return;
    uint16_t idx = lv_dropdown_get_selected(s_music_list);
    audio_player_state_t state = audio_player_get_state();
    if (state == AUDIO_PLAYER_STATE_PLAYING) {
        music_ctrl_play_index((int32_t)idx); /* 当前播放中：直接切歌 */
    } else {
        music_ctrl_play_index((int32_t)idx); /* 当前未播放：加载曲目 */
        music_ctrl_pause();                  /* 加载后立即暂停，等用户手动开始 */
    }
}

/**
 * @brief 返回主页按钮回调：释放所有音乐资源，销毁整个音乐模块界面
 *
 * 清理顺序：
 *   1. 删除 lv_timer（防止后续 tick 访问已销毁对象）
 *   2. 取消 PCM 钩子（防止 audio 任务继续写已释放的缓冲）
 *   3. 释放 ESP-DSP FFT 旋转因子表
 *   4. 关闭 music_ctrl（停止播放、释放文件句柄）
 *   5. 删除 icon_in_obj 根容器（连带删除所有 LVGL 子对象）
 *   6. 清除全局状态（icon_flag=0 表示返回主界面）
 */
static void s_btn_back_to_main_cb(lv_event_t *e)
{
    (void)e;
    if (s_folder_page) {              /* 先关闭未关闭的浮层 */
        lv_obj_del(s_folder_page);
        s_folder_page = NULL;
    }
    if (s_progress_timer) {           /* 删除进度更新定时器 */
        lv_timer_del(s_progress_timer);
        s_progress_timer = NULL;
    }
    if (s_fft_timer) {                /* 删除 FFT 定时器 */
        lv_timer_del(s_fft_timer);
        s_fft_timer = NULL;
    }
    music_ctrl_set_pcm_hook(NULL);    /* 取消 PCM 钩子，audio 任务不再写缓冲 */
    dsps_fft2r_deinit_fc32();         /* 释放 ESP-DSP 旋转因子内存 */
    music_ctrl_deinit();              /* 停止播放，关闭文件，释放列表内存 */

    /* 删除整个音乐界面根容器（会自动删除所有子对象）*/
    lv_obj_del(icon_in_obj);
    icon_in_obj           = NULL;
    icon_flag             = 0;        /* 标记已回到主界面 */

    /* 清空所有控件指针（防止野指针）*/
    s_lib_cont            = NULL;
    s_player_cont         = NULL;
    s_music_list          = NULL;
    s_label_folder_select = NULL;
    s_lbl_vol_val         = NULL;
    s_volume_slider_lib   = NULL;
    s_lbl_track_name      = NULL;
    s_label_play_pause    = NULL;
    s_progress_slider     = NULL;
    s_label_time_cur      = NULL;
    s_label_time_total    = NULL;
}

/**
 * @brief 构建文件库（Library）界面
 *
 * 挂载到 icon_in_obj（LVGL 根容器），包含：
 *   - 橙色标题栏 + 返回主页按钮
 *   - 文件夹选择按钮（显示实际路径或提示文字）
 *   - 音乐文件下拉列表（lv_dropdown）
 *   - 音量滑动条（0~100 映射到 ES8311 DAC 驱动）
 *   - "进入播放器"大按钮
 *
 * 若之前已扫描过目录（file_count > 0），在此恢复文件列表。
 */
static void s_show_library(void)
{
    s_lib_cont = lv_obj_create(icon_in_obj);
    lv_obj_set_size(s_lib_cont, 320, 240);
    lv_obj_set_style_pad_all(s_lib_cont, 0, 0);
    lv_obj_set_style_border_width(s_lib_cont, 0, 0);
    lv_obj_set_style_radius(s_lib_cont, 0, 0);
    lv_obj_set_style_bg_color(s_lib_cont, lv_color_hex(0xffffff), 0);
    lv_obj_align(s_lib_cont, LV_ALIGN_TOP_LEFT, 0, 0);

    /* 标题栏 */
    lv_obj_t *title_bar = lv_obj_create(s_lib_cont);
    lv_obj_set_size(title_bar, 320, 40);
    lv_obj_set_style_pad_all(title_bar, 0, 0);
    lv_obj_align(title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0xf87c30), 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);

    lv_obj_t *title_label = lv_label_create(title_bar);
    lv_label_set_text(title_label, "音乐播放器");
    lv_obj_set_style_text_color(title_label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(title_label, &font_alipuhui20, 0);
    lv_obj_align(title_label, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t *btn_back = lv_btn_create(title_bar);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_back_to_main_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_back, LV_ALIGN_CENTER, -10, 0);

    /* 文件夹选择按钮 */
    lv_obj_t *btn_folder = lv_btn_create(s_lib_cont);
    lv_obj_set_size(btn_folder, 280, 36);
    lv_obj_align(btn_folder, LV_ALIGN_TOP_MID, 0, 52);
    lv_obj_set_style_bg_color(btn_folder, lv_color_hex(0xf0f0f0), 0);
    lv_obj_set_style_shadow_width(btn_folder, 0, 0);
    lv_obj_add_event_cb(btn_folder, s_open_folder_select, LV_EVENT_CLICKED, NULL);

    s_label_folder_select = lv_label_create(btn_folder);
    lv_label_set_text(s_label_folder_select, "点击选择音乐文件夹");
    lv_obj_set_style_text_font(s_label_folder_select, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(s_label_folder_select, lv_color_hex(0x333333), 0);
    lv_label_set_long_mode(s_label_folder_select, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_label_folder_select, 260);
    lv_obj_center(s_label_folder_select);

    /* 选曲下拉列表 */
    s_music_list = lv_dropdown_create(s_lib_cont);
    lv_obj_set_style_text_font(s_music_list, &font_alipuhui20, LV_STATE_ANY);
    lv_obj_set_width(s_music_list, 280);
    lv_obj_align(s_music_list, LV_ALIGN_TOP_MID, 0, 96);
    lv_dropdown_set_options(s_music_list, "（请先选择文件夹）");
    lv_obj_add_event_cb(s_music_list, s_music_list_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* 音量标题 */
    lv_obj_t *lbl_vol_title = lv_label_create(s_lib_cont);
    lv_label_set_text(lbl_vol_title, "音量");
    lv_obj_set_style_text_font(lbl_vol_title, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(lbl_vol_title, lv_color_hex(0x555555), 0);
    lv_obj_align(lbl_vol_title, LV_ALIGN_TOP_LEFT, 20, 144);

    /* 音量数值 */
    s_lbl_vol_val = lv_label_create(s_lib_cont);
    lv_label_set_text_fmt(s_lbl_vol_val, "%d", (int)music_ctrl_get_volume());
    lv_obj_set_style_text_font(s_lbl_vol_val, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(s_lbl_vol_val, lv_color_hex(0xf87c30), 0);
    lv_obj_align(s_lbl_vol_val, LV_ALIGN_TOP_RIGHT, -20, 144);

    /* 音量滑动条 */
    s_volume_slider_lib = lv_slider_create(s_lib_cont);
    lv_obj_set_size(s_volume_slider_lib, 220, 10);
    lv_obj_set_ext_click_area(s_volume_slider_lib, 15);
    lv_obj_align(s_volume_slider_lib, LV_ALIGN_TOP_MID, 15, 170);
    lv_slider_set_range(s_volume_slider_lib, 0, 100);
    lv_slider_set_value(s_volume_slider_lib, (int32_t)music_ctrl_get_volume(), LV_ANIM_OFF);
    lv_obj_add_event_cb(s_volume_slider_lib, s_volume_lib_cb, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *lbl_vol_min = lv_label_create(s_lib_cont);
    lv_label_set_text_static(lbl_vol_min, LV_SYMBOL_VOLUME_MID);
    lv_obj_set_style_text_font(lbl_vol_min, &lv_font_montserrat_20, 0);
    lv_obj_align_to(lbl_vol_min, s_volume_slider_lib, LV_ALIGN_OUT_LEFT_MID, -8, 0);

    lv_obj_t *lbl_vol_max = lv_label_create(s_lib_cont);
    lv_label_set_text_static(lbl_vol_max, LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_text_font(lbl_vol_max, &lv_font_montserrat_20, 0);
    lv_obj_align_to(lbl_vol_max, s_volume_slider_lib, LV_ALIGN_OUT_RIGHT_MID, 8, 0);

    /* 进入播放器大按钮 */
    lv_obj_t *btn_enter = lv_btn_create(s_lib_cont);
    lv_obj_set_size(btn_enter, 280, 44);
    lv_obj_align(btn_enter, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_set_style_bg_color(btn_enter, lv_color_hex(0xf87c30), 0);
    lv_obj_set_style_shadow_width(btn_enter, 0, 0);
    lv_obj_add_event_cb(btn_enter, s_btn_enter_player_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_enter = lv_label_create(btn_enter);
    lv_label_set_text(lbl_enter, LV_SYMBOL_PLAY "  进入播放器");
    lv_obj_set_style_text_font(lbl_enter, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(lbl_enter, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl_enter);

    /* 若之前已扫描过目录，恢复文件列表 */
    if (music_ctrl_get_file_count() > 0) {
        s_rebuild_dropdown();
    }
}

/* ================================================================== */
/* 界面二：播放器
 *
 * 布局 (320×240，深色主题 #1a1a2e)：
 *   y=0   ~39  │ 橙色标题栏（"←库" 返回按钮 + 曲名滚动字幕）
 *   y=40  ~139 │ 频谱图容器（深色 #0d0d1a，20 个 FFT 柱形）
 *   y=140 ~141 │ 分隔线
 *   y=148 ~162 │ 进度条（时间标签 + 滑动条 + 总时长）
 *   y=172 ~226 │ 控制区（上一首 + 播放/暂停（54px圆形） + 下一首）
 *
 * 进入播放器时：
 *   - 清零 s_band_mag（FFT 柱形从底部重新生长）
 *   - 注册 PCM 钩子
 *   - 创建进度定时器（500ms）和 FFT 定时器（100ms）
 * ================================================================== */

/**
 * @brief "返回文件库"按钮回调：停止 FFT/进度定时器，删除播放器界面，重建文件库界面
 */
static void s_btn_back_to_lib_cb(lv_event_t *e)
{
    (void)e;
    /* 先删定时器，防止定时器对已删除控件的访问 */
    if (s_progress_timer) {
        lv_timer_del(s_progress_timer);
        s_progress_timer = NULL;
    }
    if (s_fft_timer) {
        lv_timer_del(s_fft_timer);
        s_fft_timer = NULL;
    }
    music_ctrl_set_pcm_hook(NULL); /* 取消钩子，audio 任务不再写 PCM 缓冲 */

    if (s_player_cont) {
        lv_obj_del(s_player_cont); /* 删除播放器容器（所有子控件被级联删除）*/
        s_player_cont      = NULL;
        s_lbl_track_name   = NULL;
        s_label_play_pause = NULL;
        s_progress_slider  = NULL;
        s_label_time_cur   = NULL;
        s_label_time_total = NULL;
        for (int32_t i = 0; i < FFT_BANDS; i++) {
            s_bars[i] = NULL; /* 频谱柱形已被级联删除，清空指针 */
        }
    }

    memset(s_band_mag, 0, sizeof(s_band_mag)); /* 重置幅值，下次进入播放器从零开始 */
    s_show_library(); /* 重建文件库界面 */
}

/**
 * @brief 播放/暂停按钮回调
 *
 * 三种状态机跳转：
 *   IDLE    → 播放（play_index 用当前 current_index）
 *   PAUSED  → 恢复（music_ctrl_resume）
 *   PLAYING → 暂停（music_ctrl_pause）
 */
static void s_btn_play_pause_cb(lv_event_t *e)
{
    (void)e;
    if (music_ctrl_get_file_count() == 0) return; /* 无文件则忽略 */
    audio_player_state_t state = audio_player_get_state();
    if (state == AUDIO_PLAYER_STATE_IDLE) {
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PAUSE);
        music_ctrl_play_index(music_ctrl_get_current_index()); /* IDLE → 播放 */
    } else if (state == AUDIO_PLAYER_STATE_PAUSE) {
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PAUSE);
        music_ctrl_resume(); /* PAUSED → 恢复 */
    } else if (state == AUDIO_PLAYER_STATE_PLAYING) {
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PLAY);
        music_ctrl_pause();  /* PLAYING → 暂停 */
    }
}

/**
 * @brief 上一首/下一首公共回调
 *
 * user_data 传布尔值区分方向（true=下一首，false=上一首）。
 * 切歌后同步更新标题栏曲名和文件库下拉列表的选中项。
 *
 * @note user_data 用 (void*)(uintptr_t) 强转传递 bool，这是 LVGL 事件传
 *       递轻量值的惯用写法，在 32/64 位 ILP32 平台均安全。
 */
static void s_btn_prev_next_cb(lv_event_t *e)
{
    bool is_next = (bool)(uintptr_t)lv_event_get_user_data(e);
    if (is_next) {
        music_ctrl_next(); /* 跳到下一首（到末尾后循环到第一首）*/
    } else {
        music_ctrl_prev(); /* 跳到上一首（到第一首后循环到末尾）*/
    }
    if (s_label_play_pause) {
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PAUSE);
    }
    /* 同步文件库下拉选中（即使当前界面是播放器，以便返回文件库时状态一致）*/
    if (s_music_list) {
        lv_dropdown_set_selected(s_music_list,
                                 (uint16_t)music_ctrl_get_current_index());
    }
    if (s_lbl_track_name) {
        const char *name = music_ctrl_get_filename(music_ctrl_get_current_index());
        if (name) lv_label_set_text(s_lbl_track_name, name);
    }
}

/** @brief 进度条按下：标记用户正在拖动（禁止定时器自动推进进度）*/
static void s_progress_pressed_cb(lv_event_t *e)  { (void)e; s_user_seeking = true; }

/**
 * @brief 进度条释放：读取拖动后的值，调用 music_ctrl_seek 跳转播放位置
 *
 * seek 值范围 0..1000（与 lv_slider 量程相同），music_ctrl 内部按比例换算字节偏移。
 */
static void s_progress_released_cb(lv_event_t *e)
{
    (void)e;
    if (!s_progress_slider) { s_user_seeking = false; return; }
    int32_t val = lv_slider_get_value(s_progress_slider);
    music_ctrl_seek(val); /* 按比例跳转到指定播放位置 */
    if (s_label_play_pause) {
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PAUSE); /* seek 后自动播放 */
    }
    s_user_seeking = false;
}

/**
 * @brief 构建播放器界面（在 s_btn_enter_player_cb 中调用）
 *
 * 创建深色（#1a1a2e）全屏容器，包含频谱图、进度条和控制按钮。
 * 最后启动定时器和 PCM 钩子，开始实时更新。
 */
static void s_show_player(void)
{
    memset(s_band_mag, 0, sizeof(s_band_mag)); /* FFT 幅值清零，避免上次数据残留 */
    s_user_seeking = false;

    /* 播放器深色全屏容器（#1a1a2e 深蓝黑色，营造沉浸感）*/
    s_player_cont = lv_obj_create(icon_in_obj);
    lv_obj_set_size(s_player_cont, 320, 240);
    lv_obj_set_style_pad_all(s_player_cont, 0, 0);
    lv_obj_set_style_border_width(s_player_cont, 0, 0);
    lv_obj_set_style_radius(s_player_cont, 0, 0);
    lv_obj_set_style_bg_color(s_player_cont, lv_color_hex(0x1a1a2e), 0);
    lv_obj_align(s_player_cont, LV_ALIGN_TOP_LEFT, 0, 0);

    /* ---------- 标题栏 ---------- */
    lv_obj_t *title_bar = lv_obj_create(s_player_cont);
    lv_obj_set_size(title_bar, 320, 40);
    lv_obj_set_style_pad_all(title_bar, 0, 0);
    lv_obj_align(title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0xf87c30), 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);

    lv_obj_t *btn_back = lv_btn_create(title_bar);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_size(btn_back, 70, 30);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_back_to_lib_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_back_icon = lv_label_create(btn_back);
    lv_label_set_text(lbl_back_icon, LV_SYMBOL_LEFT "库");
    lv_obj_set_style_text_font(lbl_back_icon, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(lbl_back_icon, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl_back_icon);

    s_lbl_track_name = lv_label_create(title_bar);
    const char *cur_name = music_ctrl_get_filename(music_ctrl_get_current_index());
    lv_label_set_text(s_lbl_track_name, cur_name ? cur_name : "\xe2\x80\x94");
    lv_obj_set_style_text_color(s_lbl_track_name, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_lbl_track_name, &font_alipuhui20, 0);
    lv_label_set_long_mode(s_lbl_track_name, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(s_lbl_track_name, 230);
    lv_obj_align(s_lbl_track_name, LV_ALIGN_CENTER, 20, 0);

    /* ---------- 频谱图容器（y=40, h=100）
     * clip_corner=true：防止高频柱形溢出容器边界
     * scrollable=false：容器不可滚动，柱形通过 lv_obj_align 手动定位
     * ---------- */
    lv_obj_t *spectrum_cont = lv_obj_create(s_player_cont);
    lv_obj_set_size(spectrum_cont, 320, SPECTRUM_H);
    lv_obj_set_style_pad_all(spectrum_cont, 0, 0);
    lv_obj_set_style_border_width(spectrum_cont, 0, 0);
    lv_obj_set_style_radius(spectrum_cont, 0, 0);
    lv_obj_set_style_bg_color(spectrum_cont, lv_color_hex(0x0d0d1a), 0);
    lv_obj_set_style_clip_corner(spectrum_cont, true, 0);
    lv_obj_align(spectrum_cont, LV_ALIGN_TOP_LEFT, 0, SPECTRUM_Y);
    lv_obj_set_scrollbar_mode(spectrum_cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(spectrum_cont, LV_OBJ_FLAG_SCROLLABLE);

    for (int32_t i = 0; i < FFT_BANDS; i++) {
        s_bars[i] = lv_obj_create(spectrum_cont);
        lv_obj_set_size(s_bars[i], BAR_W, 2);           /* 初始高度 2px（最小值）*/
        lv_obj_set_style_radius(s_bars[i], 2, 0);        /* 轻微圆角，视觉更柔和 */
        lv_obj_set_style_border_width(s_bars[i], 0, 0);
        lv_obj_set_style_bg_color(s_bars[i], lv_color_make(0x4c, 0xaf, 0x50), LV_PART_MAIN);
        lv_obj_set_style_pad_all(s_bars[i], 0, 0);
        /* LV_ALIGN_BOTTOM_LEFT + x 偏移：第 i 个柱形从左起间隔 (BAR_W+BAR_GAP) 排列，高度从底向上生长 */
        lv_obj_align(s_bars[i], LV_ALIGN_BOTTOM_LEFT,
                     i * (BAR_W + BAR_GAP) + 10, 0);
    }

    /* ---------- 分隔线 ---------- */
    lv_obj_t *sep = lv_obj_create(s_player_cont);
    lv_obj_set_size(sep, 320, 1);
    lv_obj_set_style_bg_color(sep, lv_color_hex(0x333355), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_set_style_radius(sep, 0, 0);
    lv_obj_align(sep, LV_ALIGN_TOP_LEFT, 0, SPECTRUM_Y + SPECTRUM_H);

    /* ---------- 进度条（y=148）
     * 量程 0..1000（比 0..100 精度高 10 倍，对于 5 分钟歌曲 = 0.3s 精度）
     * ext_click_area=15：扩大可点击区域，方便在小屏幕上触摸拖动
     * ---------- */
    s_label_time_cur = lv_label_create(s_player_cont);
    lv_label_set_text(s_label_time_cur, "0:00");
    lv_obj_set_style_text_font(s_label_time_cur, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_label_time_cur, lv_color_hex(0xcccccc), 0);
    lv_obj_align(s_label_time_cur, LV_ALIGN_TOP_LEFT, 10, 148);

    s_progress_slider = lv_slider_create(s_player_cont);
    lv_obj_set_size(s_progress_slider, 210, 8);
    lv_obj_set_ext_click_area(s_progress_slider, 15);
    lv_obj_align(s_progress_slider, LV_ALIGN_TOP_MID, 5, 152);
    lv_slider_set_range(s_progress_slider, 0, 1000);
    lv_slider_set_value(s_progress_slider, 0, LV_ANIM_OFF);
    lv_obj_add_event_cb(s_progress_slider, s_progress_pressed_cb,  LV_EVENT_PRESSED,  NULL);
    lv_obj_add_event_cb(s_progress_slider, s_progress_released_cb, LV_EVENT_RELEASED, NULL);

    s_label_time_total = lv_label_create(s_player_cont);
    lv_label_set_text(s_label_time_total, "0:00");
    lv_obj_set_style_text_font(s_label_time_total, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_label_time_total, lv_color_hex(0xcccccc), 0);
    lv_obj_align(s_label_time_total, LV_ALIGN_TOP_RIGHT, -10, 148);

    /* ---------- 控制按钮（y=172）
     * 布局：[上一首 50px] ← 40px ← [播放/暂停 54px 圆形] → 40px → [下一首 50px]
     * 使用 LV_OBJ_FLAG_CHECKABLE 使播放按钮有"按下"态 toggle 效果
     * ---------- */
    static lv_style_t s_ctrl_btn_style;
    lv_style_init(&s_ctrl_btn_style);
    lv_style_set_bg_color(&s_ctrl_btn_style, lv_color_hex(0x2a2a4a));
    lv_style_set_shadow_width(&s_ctrl_btn_style, 0);

    /* 播放/暂停（居中）*/
    lv_obj_t *btn_play = lv_btn_create(s_player_cont);
    lv_obj_set_size(btn_play, 54, 54);
    lv_obj_set_style_radius(btn_play, 27, 0);
    lv_obj_add_style(btn_play, &s_ctrl_btn_style, 0);
    lv_obj_add_style(btn_play, &s_btn_styles.style_no_outline, LV_STATE_FOCUSED);
    lv_obj_add_flag(btn_play, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_align(btn_play, LV_ALIGN_TOP_MID, 0, 172);
    lv_obj_add_event_cb(btn_play, s_btn_play_pause_cb, LV_EVENT_VALUE_CHANGED, NULL);

    s_label_play_pause = lv_label_create(btn_play);
    if (audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING) {
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PAUSE);
    } else {
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PLAY);
    }
    lv_obj_set_style_text_font(s_label_play_pause, &lv_font_montserrat_24, 0);
    lv_obj_center(s_label_play_pause);

    /* 上一首 */
    lv_obj_t *btn_prev = lv_btn_create(s_player_cont);
    lv_obj_set_size(btn_prev, 50, 50);
    lv_obj_set_style_radius(btn_prev, 25, 0);
    lv_obj_add_style(btn_prev, &s_ctrl_btn_style, 0);
    lv_obj_add_style(btn_prev, &s_btn_styles.style_no_outline, LV_STATE_FOCUSED);
    lv_obj_align_to(btn_prev, btn_play, LV_ALIGN_OUT_LEFT_MID, -40, 0);
    lv_obj_add_event_cb(btn_prev, s_btn_prev_next_cb, LV_EVENT_CLICKED, (void *)false);
    lv_obj_t *lbl_prev = lv_label_create(btn_prev);
    lv_label_set_text_static(lbl_prev, LV_SYMBOL_PREV);
    lv_obj_set_style_text_font(lbl_prev, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl_prev, lv_color_hex(0xe0e0e0), 0);
    lv_obj_center(lbl_prev);

    /* 下一首 */
    lv_obj_t *btn_next = lv_btn_create(s_player_cont);
    lv_obj_set_size(btn_next, 50, 50);
    lv_obj_set_style_radius(btn_next, 25, 0);
    lv_obj_add_style(btn_next, &s_ctrl_btn_style, 0);
    lv_obj_add_style(btn_next, &s_btn_styles.style_no_outline, LV_STATE_FOCUSED);
    lv_obj_align_to(btn_next, btn_play, LV_ALIGN_OUT_RIGHT_MID, 40, 0);
    lv_obj_add_event_cb(btn_next, s_btn_prev_next_cb, LV_EVENT_CLICKED, (void *)true);
    lv_obj_t *lbl_next = lv_label_create(btn_next);
    lv_label_set_text_static(lbl_next, LV_SYMBOL_NEXT);
    lv_obj_set_style_text_font(lbl_next, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl_next, lv_color_hex(0xe0e0e0), 0);
    lv_obj_center(lbl_next);

    /* 启动定时器与 PCM 钩子——必须在所有控件创建完毕后才注册，
     * 防止定时器在控件未初始化时触发回调引起空指针 */
    music_ctrl_set_pcm_hook(s_pcm_hook);                         /* 注册 PCM 钩子，开始填充双缓冲 */
    s_progress_timer = lv_timer_create(s_progress_timer_cb, 500, NULL); /* 进度：每 0.5s 更新一次 */
    s_fft_timer      = lv_timer_create(s_fft_timer_cb,      100, NULL); /* FFT：每 0.1s 刷新柱形 */
}

/* ================================================================== */
/* 公共入口
 * ================================================================== */

/**
 * @brief 音乐模块公共入口（从主界面点击音乐图标时调用）
 *
 * 初始化顺序：
 *   1. bsp_sdcard_mount()     — 挂载 SD 卡（若已挂载则幂等）
 *   2. music_ctrl_init()      — 初始化播放控制器，注册 s_on_music_evt 回调
 *   3. s_init_btn_styles()    — 初始化公共按钮样式
 *   4. 清零所有控件指针        — 防止上次（已销毁）指针残留
 *   5. s_fft_init()           — 预计算 Hann 窗，初始化 ESP-DSP FFT
 *   6. s_show_library()       — 显示文件库界面
 *
 * 注意：此函数由 LVGL 事件回调触发（lv_event_t *e），运行在 LVGL 任务中，
 * 不需要手动加锁。
 *
 * @param e LVGL 事件（来自主界面图标点击，本函数不使用该值）
 */
void view_music_show(lv_event_t *e)
{
    (void)e;

    bsp_sdcard_mount();             /* 确保 SD 卡已挂载（VFS 路径 /sdcard）*/
    music_ctrl_init(s_on_music_evt);/* 初始化 Controller，传入 View 回调 */
    s_init_btn_styles();            /* 初始化公共样式（static，只需初始化一次）*/

    /* 清零所有控件指针，防止向旧指针操作 */
    s_lib_cont            = NULL;
    s_player_cont         = NULL;
    s_music_list          = NULL;
    s_label_folder_select = NULL;
    s_lbl_vol_val         = NULL;
    s_volume_slider_lib   = NULL;
    s_lbl_track_name      = NULL;
    s_label_play_pause    = NULL;
    s_progress_slider     = NULL;
    s_label_time_cur      = NULL;
    s_label_time_total    = NULL;
    s_folder_page         = NULL;
    s_progress_timer      = NULL;
    s_fft_timer           = NULL;
    s_user_seeking        = false;

    for (int32_t i = 0; i < FFT_BANDS; i++) {
        s_bars[i] = NULL;
    }

    /* 创建音乐模块根容器（全屏，圆角 10px，白色背景）
     * 使用 static style 避免 lv_style_t 在栈上被释放 */
    static lv_style_t s_root_style;
    lv_style_init(&s_root_style);
    lv_style_set_radius(&s_root_style, 10);
    lv_style_set_bg_opa(&s_root_style, LV_OPA_COVER);
    lv_style_set_bg_color(&s_root_style, lv_color_hex(0xffffff));
    lv_style_set_border_width(&s_root_style, 0);
    lv_style_set_pad_all(&s_root_style, 0);
    lv_style_set_width(&s_root_style, 320);
    lv_style_set_height(&s_root_style, 240);

    /* icon_in_obj：所有子界面的根节点（全局变量，由 app_ui_common.h 声明）
     * icon_flag=2：标记当前打开的是音乐模块（主界面用此值区分各应用）*/
    icon_in_obj = lv_obj_create(lv_scr_act());
    lv_obj_add_style(icon_in_obj, &s_root_style, 0);
    icon_flag = 2;

    s_fft_init();    /* 预计算 Hann 窗 + 初始化 ESP-DSP FFT 状态机 */
    s_show_library();/* 显示文件库界面（第一个子界面）*/
}
