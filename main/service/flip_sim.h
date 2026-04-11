/**
 * @file flip_sim.h
 * @brief FLIP 粒子流体模拟器公共接口。
 *        纯计算服务层，不依赖 LVGL、BSP 或 FreeRTOS。
 *        所有内部内存使用 ESP32 PSRAM（MALLOC_CAP_SPIRAM）。
 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 不透明模拟器句柄，由 flip_create() 返回 */
typedef struct FlipFluid FlipFluid;

/**
 * @brief 创建 FLIP 流体模拟器实例。
 *        内部使用统一方格（cell size = min(sim_w/(NX-1), sim_h/(NY-1))），
 *        NX = visible_w + 2, NY = visible_h + 2（各边各 1 格固体边界）。
 * @param sim_w       模拟容器物理宽度（任意单位，通常为 1.0）
 * @param sim_h       模拟容器物理高度（建议 sim_w * (visible_h+1)/(visible_w+1)）
 * @param visible_w   输出网格列数（不含边界）
 * @param visible_h   输出网格行数（不含边界）
 * @param fill_ratio  初始液体填充比例，范围 (0, 1)
 * @return 成功返回句柄；PSRAM 不足时返回 NULL
 */
FlipFluid *flip_create(float sim_w, float sim_h,
                       int32_t visible_w, int32_t visible_h,
                       float fill_ratio);

/**
 * @brief 销毁模拟器并释放所有 PSRAM。
 * @param f  flip_create() 返回的句柄（NULL 安全）
 */
void flip_destroy(FlipFluid *f);

/**
 * @brief 推进一个时间步。
 *        内部自动计算 CFL 自适应子步（FLIP_MAX_SUBSTEPS 上限），
 *        确保每子步 CFL < FLIP_CFL_MAX 以防止发散爆炸。
 * @param f   模拟器句柄
 * @param dt  帧时间步长（秒），通常为 1/fps
 * @param gx  X 方向等效重力分量 = sin(AngleX)（无量纲，已作 EMA 平滑）
 * @param gy  Y 方向等效重力分量 = sin(AngleY)（无量纲，已作 EMA 平滑）
 */
void flip_step(FlipFluid *f, float dt, float gx, float gy);

/**
 * @brief 将密度场输出到 LED/显示网格。
 *        输出布局：out_grid[x * visible_h + y]，范围 [0, ~20]。
 * @param f           模拟器句柄
 * @param out_grid    调用方提供的 float 数组，大小 >= visible_w * visible_h
 * @param visible_w   列数（须与 flip_create 时一致）
 * @param visible_h   行数（须与 flip_create 时一致）
 */
void flip_get_led_grid(const FlipFluid *f, float *out_grid,
                       int32_t visible_w, int32_t visible_h);

/**
 * @brief 设置重力缩放系数（默认 9.81）。
 * @param f              模拟器句柄
 * @param gravity_scale  缩放值，正数；降低可减缓流体运动
 */
void flip_set_gravity_scale(FlipFluid *f, float gravity_scale);

/**
 * @brief 调整求解器质量参数。
 * @param f               模拟器句柄
 * @param push_iters      粒子分离迭代次数，范围 [1, 4]
 * @param pressure_iters  压力求解 Gauss-Seidel 迭代次数，范围 [4, 40]
 * @param flip_ratio      FLIP/PIC 混合比，0=纯 PIC（高阻尼），1=纯 FLIP（低阻尼）
 */
void flip_set_solver_quality(FlipFluid *f, int32_t push_iters,
                             int32_t pressure_iters, float flip_ratio);

/**
 * @brief 修剪活跃粒子数量上限（用于运行时性能调试）。
 *        调用后多余粒子被丢弃，base_particles 同步更新。
 * @param f          模拟器句柄
 * @param max_count  保留的最大粒子数，须 >= 1
 */
void flip_trim_particles(FlipFluid *f, int32_t max_count);

/**
 * @brief 获取当前活跃粒子的归一化坐标（View 层用于直接渲染粒子球形）。
 *        坐标已归一化到 [0, 1]，x=0 为容器左边界，y=0 为顶边界。
 *        该函数仅读取粒子位置数组，不做任何物理计算，调用开销极低。
 * @param f          模拟器句柄
 * @param out_x      调用方提供的 x 坐标数组，大小须 >= max_count
 * @param out_y      调用方提供的 y 坐标数组，大小须 >= max_count
 * @param max_count  out_x / out_y 容量上限
 * @return 实际写入的粒子数（<= min(num_particles, max_count)）
 */
int32_t flip_get_particles(const FlipFluid *f,
                           float *out_x, float *out_y,
                           int32_t max_count);

#ifdef __cplusplus
}
#endif
