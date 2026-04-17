/**
 * @file flip_sim.cpp
 * @brief FLIP 粒子流体模拟服务层实现。
 *
 * 改自 bottle_of_ocean5-main/flip.cpp（MIT 许可）。
 * 本版本将所有内部内存分配改为 ESP32 PSRAM（MALLOC_CAP_SPIRAM），
 * 不依赖 Arduino，只需 ESP-IDF 标准库。
 * CFL 自适应子步：每帧根据 vmax 动态拆分为 1~FLIP_MAX_SUBSTEPS 子步，
 * 确保每子步 CFL < FLIP_CFL_MAX，防止速度场发散爆炸。
 */
/* ================================================================
 * FLIP 流体模拟算法总览
 * ================================================================
 *
 * FLIP = Fluid Implicit Particle（粒子-网格混合方法）
 * 算法起源：Brackbill & Ruppel 1986，游戏/动画仿真广泛使用。
 *
 * 基本思想：
 *   - 粒子（Particle）负责携带规质量（位置、速度），不产生数字扩散
 *   - 网格（MAC Grid）负责求解不可压缩条件（压力泊松方程）
 *   - 每帧交替执行 P2G 和 G2P 速度传输
 *
 * MAC 网格（Marker-And-Cell Staggered Grid）交错网格：
 *   - u（水平速度）存在单元格左边界
 *   - v（垂直速度）存在单元格下边界
 *   这种布局使散度计算自然对称，避免奇偶振荡。
 *
 * 每帧 6 个算法步骤（在 flip_substep 中执行）：
 *
 *   步骤 1：integrate_particles()
 *     粒子受重力加速，欧拉积分更新位置和速度：
 *       vel += gravity * dt
 *       pos += vel * dt
 *
 *   步骤 2：push_particles_apart()
 *     粒子间距分离，防止重叠。算法：
 *       构建粒子网格桶（签到单元格）方便随机访问邻域
 *       对每对邻近粒子：若距离 < 2r 则沿连线方向推开
 *       迭代 push_iters 次（默认 2）
 *
 *   步骤 3：handle_particle_collisions()
 *     边界碰撞处理：粒子超出容器范围时，
 *       将位置首先限制在内，水平方向速度反向，
 *       高度方向非弹性（容器下填满）
 *
 *   步骤 4：transfer_velocities(to_grid=1)  P2G
 *     粒子速度 → 网格（皮塔丹式表面内插提权重）：
 *       标记 cell_type：AIR / FLUID / SOLID
 *       对每个粒子：计算双线性中点权重 w0~w3，
 *         u[nr] += vel_x * w;  du[nr] += w;
 *       语义：席权平均到网格点
 *
 *   步骤 5：solve_incompressibility()
 *     压力泊松方程求解（Gauss-Seidel + over-relaxation）：
 *       对每个 FLUID 单元格：
 *         div = (u[right]-u[center]) + (v[top]-v[center])   初散度
 *         d = sum(s[neighbor])                              有效邻居数
 *         压力平衡量：p[c] += overrelaxation * div / d
 *         将 div 均分到隐式方程负  divergence
 *       迭代 pressure_iters 次（默认 10）
 *
 *   步骤 6：transfer_velocities(to_grid=0)  G2P
 *     网格速度 → 粒子（FLIP/PIC 混合策略）：
 *       PIC  粗率但有隐上断：vel = grid_updated
 *       FLIP 简洁但容易发散：vel += delta_grid_vel
 *       混合：vel = (1-flip_ratio) * PIC + flip_ratio * FLIP
 *       flip_ratio 典型值 0.97（大部分 FLIP + 少量 PIC 阻尼）
 *
 *   步骤 7：限幅阻尼
 *     vel *= 0.97（阻尼系数），并将速度大小限制在 v_max=6 m/s 内。
 *
 * CFL 自适应子步梯度：
 *   n_subs = ceil((vmax + |g|*dt) * dt / (CFL_MAX * h))
 *   n_subs = min(n_subs, FLIP_MAX_SUBSTEPS)
 *   dt_sub = dt / n_subs
 *   对每个子步执行上述 7 个步骤
 *
 * PSRAM 分配说明：
 *   所有大型数组（u/v/cell_type/particle_pos/particle_vel 等）均分配在
 *   PSRAM 中（MALLOC_CAP_SPIRAM），避免占用 520KB 内部 DRAM。
 *   粗统计：典型 60x60 网格 + 1000 粒子 ≈ 200 KB PSRAM。
 * ================================================================ */
#include "flip_sim.h"
#include "esp_heap_caps.h"
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ---- PSRAM 分配辅助宏 ---- */
#define PSRAM_MALLOC(sz)        heap_caps_malloc((sz), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define PSRAM_FREE(p)           heap_caps_free(p)

static inline void* psram_calloc(size_t count, size_t sz) {
    size_t bytes = count * sz;
    void *p = PSRAM_MALLOC(bytes);
    if (p) memset(p, 0, bytes);
    return p;
}

#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

static const float LED_VAL_MAX_F    = 20.0f;  /**< 密度输出上限 */
static const float DENSITY_CLAMP_F  = 1.2f;   /**< 密度归一化夹紧值 */
static const float GAMMA_F          = 0.6f;   /**< 显示 gamma 矫正系数 */

/* gamma LUT（内部 RAM，仅 256 字节） */
static bool s_gamma_inited = false;
static uint8_t s_gamma_lut[256];

static void gamma_init_once(void) {
    if (s_gamma_inited) return;
    for (int i = 0; i < 256; i++) {
        float x = (float)i / 255.0f;
        s_gamma_lut[i] = (uint8_t)lrintf(powf(x, GAMMA_F) * 255.0f);
    }
    s_gamma_inited = true;
}

static inline int clamp_i(int x, int lo, int hi) {
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}
static inline float clamp_f(float x, float lo, float hi) {
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

struct FlipFluid {
    float density;
    int f_num_x, f_num_y;
    float h;
    float f_inv_spacing;
    int f_num_cells;

    float *u, *v, *du, *dv, *prev_u, *prev_v, *p, *s;
    int32_t* cell_type;

    int max_particles;
    int num_particles;
    int base_particles;
    float* particle_pos;
    float* particle_vel;
    float* particle_density;
    float particle_rest_density;

    float particle_radius;
    float p_inv_spacing;
    int p_num_x, p_num_y, p_num_cells;
    int32_t* num_cell_particles;
    int32_t* first_cell_particle;
    int32_t* cell_particle_ids;

    int AIR_CELL, FLUID_CELL, SOLID_CELL;

    float gravity_scale;
    int push_iters;
    int pressure_iters;
    float flip_ratio;

    /* 容器实际物理尺寸（与 flip_create 参数一致，经过方格对齐调整），供坐标归一化使用 */
    float sim_w;
    float sim_h;
};

static float rand01(void) {
    return (float)rand() / (float)RAND_MAX;
}

/* ------------------------------------------------------------------ */
/* 内部辅助分配函数（PSRAM）                                           */
/* ------------------------------------------------------------------ */
static int alloc_floats(float** p, int count) {
    size_t bytes = (size_t)count * sizeof(float);
    *p = (float*)PSRAM_MALLOC(bytes);
    if (*p) {
        memset(*p, 0, bytes);
        return 1;
    }
    return 0;
}

static int alloc_i32(int32_t** p, int count) {
    *p = (int32_t*)psram_calloc((size_t)count, sizeof(int32_t));
    return (*p != NULL);
}

/* ------------------------------------------------------------------ */
/* 粒子积分（步骤 1）                                                   */
/* 欧拉法：vel += g*dt, pos += vel*dt                                  */
/* 重力动态梯度 (gx, gy) 均乘以 dt 后加到每个粒子速度分量。             */
/* ------------------------------------------------------------------ */
static void integrate_particles(int n, float* pos, float* vel, float dt, float gx, float gy) {
    const float dgx = gx * dt;
    const float dgy = gy * dt;
    for (int i = 0; i < n; i++) {
        vel[2 * i + 0] += dgx;
        vel[2 * i + 1] += dgy;
        pos[2 * i + 0] += vel[2 * i + 0] * dt;
        pos[2 * i + 1] += vel[2 * i + 1] * dt;
    }
}

/* ------------------------------------------------------------------ */
/* 粒子间距分离（步骤 2）                                               */
/* 算法：网格桶排序加速邻域查询，对 dist < 2r 的粒子对沿连线推开。    */
/* 迭代 num_iters 次（次数越多粒子越规则，负载越重）。                 */
/* ------------------------------------------------------------------ */
static void push_particles_apart(int num_particles, float* pos,
                                 float particle_radius, float p_inv_spacing,
                                 int p_num_x, int p_num_y,
                                 int32_t* num_cell_particles,
                                 int32_t* first_cell_particle,
                                 int32_t* cell_particle_ids, int num_iters) {
    const float min_dist = 2.0f * particle_radius;
    const float min_dist2 = min_dist * min_dist;
    const int p_num_cells = p_num_x * p_num_y;

    memset(num_cell_particles, 0, sizeof(int32_t) * p_num_cells);

    for (int i = 0; i < num_particles; i++) {
        float x = pos[2 * i + 0];
        float y = pos[2 * i + 1];
        int xi = clamp_i((int)(x * p_inv_spacing), 0, p_num_x - 1);
        int yi = clamp_i((int)(y * p_inv_spacing), 0, p_num_y - 1);
        int cell = xi * p_num_y + yi;
        num_cell_particles[cell]++;
    }

    int first = 0;
    for (int i = 0; i < p_num_cells; i++) {
        first += num_cell_particles[i];
        first_cell_particle[i] = first;
    }
    first_cell_particle[p_num_cells] = first;

    for (int i = 0; i < num_particles; i++) {
        float x = pos[2 * i + 0];
        float y = pos[2 * i + 1];
        int xi = clamp_i((int)(x * p_inv_spacing), 0, p_num_x - 1);
        int yi = clamp_i((int)(y * p_inv_spacing), 0, p_num_y - 1);
        int cell = xi * p_num_y + yi;
        first_cell_particle[cell]--;
        cell_particle_ids[first_cell_particle[cell]] = i;
    }

    for (int it = 0; it < num_iters; it++) {
        for (int i = 0; i < num_particles; i++) {
            float px = pos[2 * i + 0];
            float py = pos[2 * i + 1];

            int pxi = (int)(px * p_inv_spacing);
            int pyi = (int)(py * p_inv_spacing);

            int x0 = MAX(pxi - 1, 0);
            int y0 = MAX(pyi - 1, 0);
            int x1 = MIN(pxi + 1, p_num_x - 1);
            int y1 = MIN(pyi + 1, p_num_y - 1);

            for (int xi = x0; xi <= x1; xi++) {
                for (int yi = y0; yi <= y1; yi++) {
                    int cell = xi * p_num_y + yi;
                    int a = first_cell_particle[cell];
                    int b = first_cell_particle[cell + 1];

                    for (int k = a; k < b; k++) {
                        int id = cell_particle_ids[k];
                        if (id == i) continue;

                        float qx = pos[2 * id + 0];
                        float qy = pos[2 * id + 1];

                        float dx = qx - px;
                        float dy = qy - py;
                        float d2 = dx * dx + dy * dy;

                        if (d2 > min_dist2 || d2 == 0.0f) continue;

                        float d = sqrtf(d2);
                        float s = (0.5f * (min_dist - d)) / d;
                        dx *= s;
                        dy *= s;

                        pos[2 * i + 0] -= dx;
                        pos[2 * i + 1] -= dy;
                        pos[2 * id + 0] += dx;
                        pos[2 * id + 1] += dy;
                    }
                }
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* 边界碰撞                                                             */
/* ------------------------------------------------------------------ */
static void handle_particle_collisions(int n, float* pos, float* vel,
                                       float f_inv_spacing, int f_num_x,
                                       int f_num_y, float particle_radius) {
    float h = 1.0f / f_inv_spacing;
    float r = particle_radius;

    float min_x = h + r;
    float max_x = (f_num_x - 1) * h - r;
    float min_y = h + r;
    float max_y = (f_num_y - 1) * h - r;

    for (int i = 0; i < n; i++) {
        float x = pos[2 * i + 0];
        float y = pos[2 * i + 1];

        if (x < min_x) { x = min_x; vel[2 * i + 0] = 0.0f; }
        if (x > max_x) { x = max_x; vel[2 * i + 0] = 0.0f; }
        if (y < min_y) { y = min_y; vel[2 * i + 1] = 0.0f; }
        if (y > max_y) { y = max_y; vel[2 * i + 1] = 0.0f; }

        pos[2 * i + 0] = x;
        pos[2 * i + 1] = y;
    }
}

/* ------------------------------------------------------------------ */
/* 粒子密度更新                                                         */
/* ------------------------------------------------------------------ */
static void update_particle_density(int num_particles, float* pos,
                                    float* particle_density, int f_num_x,
                                    int f_num_y, float h, float f_inv_spacing) {
    const int n = f_num_y;
    const float h2 = 0.5f * h;
    memset(particle_density, 0, sizeof(float) * (f_num_x * f_num_y));

    for (int i = 0; i < num_particles; i++) {
        float x = pos[2 * i + 0];
        float y = pos[2 * i + 1];

        x = clamp_f(x, h, (f_num_x - 1) * h);
        y = clamp_f(y, h, (f_num_y - 1) * h);

        int x0 = (int)((x - h2) * f_inv_spacing);
        float tx = (x - h2 - x0 * h) * f_inv_spacing;
        int x1 = MIN(x0 + 1, f_num_x - 2);

        int y0 = (int)((y - h2) * f_inv_spacing);
        float ty = (y - h2 - y0 * h) * f_inv_spacing;
        int y1 = MIN(y0 + 1, f_num_y - 2);

        float sx = 1.0f - tx;
        float sy = 1.0f - ty;

        particle_density[x0 * n + y0] += sx * sy;
        particle_density[x1 * n + y0] += tx * sy;
        particle_density[x1 * n + y1] += tx * ty;
        particle_density[x0 * n + y1] += sx * ty;
    }
}

static float calculate_rest_density(int f_num_cells, const int32_t* cell_type,
                                    const float* particle_density,
                                    int FLUID_CELL) {
    float sum = 0.0f;
    for (int i = 0; i < f_num_cells; i++) {
        sum += particle_density[i];
    }
    int cnt = 0;
    for (int i = 0; i < f_num_cells; i++) {
        if (cell_type[i] == FLUID_CELL) cnt++;
    }
    return (cnt > 0) ? (sum / (float)cnt) : 0.0f;
}

/* ------------------------------------------------------------------ */
/* 速度传输（步骤 4 P2G 和 步骤 6 G2P）                               */
/* to_grid=1: 将粒子速度按双线性权重拥挤到网格（P2G）。               */
/* to_grid=0: 用 FLIP/PIC 混合策略从网格速度更新粒子（G2P）。        */
/*   PIC 路径：vel = grid_updated（有隐式阻尼）                       */
/*   FLIP 路径：vel += grid_delta（无隐式阻尼，即增量传输）           */
/*   混合公式：vel = (1-r)*PIC + r*FLIP  (r=flip_ratio≈0.97)       */
/* ------------------------------------------------------------------ */
static void transfer_velocities(int to_grid, float flip_ratio,
                                int num_particles, float* pos, float* vel,
                                float* u, float* v, float* du, float* dv,
                                float* prev_u, float* prev_v,
                                int32_t* cell_type, const float* s, int f_num_x,
                                int f_num_y, float h, float f_inv_spacing,
                                int AIR_CELL, int FLUID_CELL, int SOLID_CELL) {
    const int n = f_num_y;
    const float h2 = 0.5f * h;

    if (to_grid) {
        size_t bytes = sizeof(float) * (size_t)f_num_x * (size_t)f_num_y;
        memcpy(prev_u, u, bytes);
        memcpy(prev_v, v, bytes);
        memset(du, 0, bytes);
        memset(dv, 0, bytes);
        memset(u, 0, bytes);
        memset(v, 0, bytes);

        for (int i = 0; i < f_num_x * f_num_y; i++) {
            cell_type[i] = (s[i] == 0.0f) ? SOLID_CELL : AIR_CELL;
        }
        for (int i = 0; i < num_particles; i++) {
            float x = pos[2 * i + 0];
            float y = pos[2 * i + 1];
            int xi = clamp_i((int)(x * f_inv_spacing), 0, f_num_x - 1);
            int yi = clamp_i((int)(y * f_inv_spacing), 0, f_num_y - 1);
            int cell = xi * n + yi;
            if (cell_type[cell] == AIR_CELL)
                cell_type[cell] = FLUID_CELL;
        }
    }

    for (int component = 0; component < 2; component++) {
        float dx = (component == 0) ? 0.0f : h2;
        float dy = (component == 0) ? h2 : 0.0f;

        float* f = (component == 0) ? u : v;
        float* prev_f = (component == 0) ? prev_u : prev_v;
        float* d = (component == 0) ? du : dv;

        for (int i = 0; i < num_particles; i++) {
            float x = pos[2 * i + 0];
            float y = pos[2 * i + 1];

            x = clamp_f(x, h, (f_num_x - 1) * h);
            y = clamp_f(y, h, (f_num_y - 1) * h);

            int x0 = MIN((int)((x - dx) * f_inv_spacing), f_num_x - 2);
            float tx = (x - dx - x0 * h) * f_inv_spacing;
            int x1 = MIN(x0 + 1, f_num_x - 2);

            int y0 = MIN((int)((y - dy) * f_inv_spacing), f_num_y - 2);
            float ty = (y - dy - y0 * h) * f_inv_spacing;
            int y1 = MIN(y0 + 1, f_num_y - 2);

            float sx = 1.0f - tx;
            float sy = 1.0f - ty;

            float w0 = sx * sy;
            float w1 = tx * sy;
            float w2 = tx * ty;
            float w3 = sx * ty;

            int nr0 = x0 * n + y0;
            int nr1 = x1 * n + y0;
            int nr2 = x1 * n + y1;
            int nr3 = x0 * n + y1;

            if (to_grid) {
                float pv = vel[2 * i + component];
                f[nr0] += pv * w0;
                d[nr0] += w0;
                f[nr1] += pv * w1;
                d[nr1] += w1;
                f[nr2] += pv * w2;
                d[nr2] += w2;
                f[nr3] += pv * w3;
                d[nr3] += w3;
            } else {
                int offset = (component == 0) ? n : 1;
                float valid0 = (cell_type[nr0] != AIR_CELL || cell_type[nr0 - offset] != AIR_CELL) ? 1.0f : 0.0f;
                float valid1 = (cell_type[nr1] != AIR_CELL || cell_type[nr1 - offset] != AIR_CELL) ? 1.0f : 0.0f;
                float valid2 = (cell_type[nr2] != AIR_CELL || cell_type[nr2 - offset] != AIR_CELL) ? 1.0f : 0.0f;
                float valid3 = (cell_type[nr3] != AIR_CELL || cell_type[nr3 - offset] != AIR_CELL) ? 1.0f : 0.0f;

                float v_curr = vel[2 * i + component];
                float d_sum = valid0 * w0 + valid1 * w1 + valid2 * w2 + valid3 * w3;

                if (d_sum > 0.0f) {
                    float pic_v = (valid0 * w0 * f[nr0] + valid1 * w1 * f[nr1] +
                                   valid2 * w2 * f[nr2] + valid3 * w3 * f[nr3]) / d_sum;

                    float corr = (valid0 * w0 * (f[nr0] - prev_f[nr0]) +
                                  valid1 * w1 * (f[nr1] - prev_f[nr1]) +
                                  valid2 * w2 * (f[nr2] - prev_f[nr2]) +
                                  valid3 * w3 * (f[nr3] - prev_f[nr3])) / d_sum;

                    float flip_v = v_curr + corr;
                    vel[2 * i + component] = (1.0f - flip_ratio) * pic_v + flip_ratio * flip_v;
                }
            }
        }

        if (to_grid) {
            for (int i = 0; i < f_num_x * f_num_y; i++) {
                if (d[i] > 0.0f)
                    f[i] /= d[i];
            }

            for (int i = 0; i < f_num_x; i++) {
                for (int j = 0; j < f_num_y; j++) {
                    int idx = i * n + j;
                    int is_solid = (cell_type[idx] == SOLID_CELL);
                    if (is_solid || (i > 0 && cell_type[(i - 1) * n + j] == SOLID_CELL)) {
                        u[idx] = prev_u[idx];
                    }
                    if (is_solid || (j > 0 && cell_type[i * n + (j - 1)] == SOLID_CELL)) {
                        v[idx] = prev_v[idx];
                    }
                }
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* 不可压缩求解（步骤 5）                                              */
/* Gauss-Seidel 迭代求解压力泊松方程（离散 Poisson）。                */
/* over_relaxation > 1 加速收敛（常用 1.5 ~ 1.9）。                  */
/* compensate_drift：开启则利用局部粒子密度补偿散度偏差。             */
/* 所有单元格类型为 AIR 或 SOLID 的跳过；                            */
/* 完成后 u/v 网格满足无散条件。                                      */
/* ------------------------------------------------------------------ */
static void solve_incompressibility(
    int num_iters, float dt, float over_relaxation, int compensate_drift,
    float* p, float* u, float* v, float* prev_u, float* prev_v, const float* s,
    const int32_t* cell_type, const float* particle_density,
    float particle_rest_density, int f_num_x, int f_num_y, float h,
    float density, int FLUID_CELL) {
    const int n = f_num_y;
    size_t bytes = sizeof(float) * (size_t)f_num_x * (size_t)f_num_y;
    memset(p, 0, bytes);
    memcpy(prev_u, u, bytes);
    memcpy(prev_v, v, bytes);

    float cp = (density * h) / dt;

    for (int it = 0; it < num_iters; it++) {
        for (int i = 1; i < f_num_x - 1; i++) {
            for (int j = 1; j < f_num_y - 1; j++) {
                int center = i * n + j;
                if (cell_type[center] != FLUID_CELL)
                    continue;

                int left = (i - 1) * n + j;
                int right = (i + 1) * n + j;
                int bottom = i * n + (j - 1);
                int top = i * n + (j + 1);

                float sx0 = s[left], sx1 = s[right];
                float sy0 = s[bottom], sy1 = s[top];
                float s_sum = sx0 + sx1 + sy0 + sy1;
                if (s_sum == 0.0f)
                    continue;

                float div = (u[right] - u[center]) + (v[top] - v[center]);

                if (particle_rest_density > 0.0f && compensate_drift) {
                    float compression = particle_density[center] - particle_rest_density;
                    if (compression > 0.0f) {
                        div -= 1.0f * compression;
                    }
                }

                float p_val = -div / s_sum;
                p_val *= over_relaxation;
                p[center] += cp * p_val;

                u[center] -= sx0 * p_val;
                u[right] += sx1 * p_val;
                v[center] -= sy0 * p_val;
                v[top] += sy1 * p_val;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* LED 网格输出                                                         */
/* ------------------------------------------------------------------ */
static void get_led_grid(const FlipFluid* f, float* out_grid, int visible_x, int visible_y) {
    const int padding = 1;
    const int n = f->f_num_y;

    for (int i = 0; i < visible_x; i++) {
        for (int j = 0; j < visible_y; j++) {
            int sim_i = i + padding;
            int sim_j = j + padding;
            int idx = sim_i * n + sim_j;

            float d = f->particle_density[idx];
            if (f->particle_rest_density > 0.0f) {
                d /= f->particle_rest_density;
            }

            float b = d / DENSITY_CLAMP_F;
            if (b < 0.0f) b = 0.0f;
            if (b > 1.0f) b = 1.0f;

            uint8_t bi = (uint8_t)lrintf(b * 255.0f);
            uint8_t bg = s_gamma_lut[bi];
            out_grid[i * visible_y + j] = (float)bg * (LED_VAL_MAX_F / 255.0f);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 公共接口                                                             */
/* ------------------------------------------------------------------ */
void flip_set_gravity_scale(FlipFluid* f, float gravity_scale) {
    if (!f) return;
    f->gravity_scale = gravity_scale;
}

void flip_set_solver_quality(FlipFluid *f, int32_t push_iters,int32_t pressure_iters, float flip_ratio) {
    if (!f) return;
    if (push_iters < 1) push_iters = 1;
    if (push_iters > 4) push_iters = 4;
    if (pressure_iters < 4) pressure_iters = 4;
    if (pressure_iters > 40) pressure_iters = 40;
    if (flip_ratio < 0.0f) flip_ratio = 0.0f;
    if (flip_ratio > 1.0f) flip_ratio = 1.0f;
    f->push_iters = push_iters;
    f->pressure_iters = pressure_iters;
    f->flip_ratio = flip_ratio;
}

FlipFluid* flip_create(float sim_w, float sim_h, int32_t visible_w, int32_t visible_h, float fill_ratio) {
    if (visible_w < 1) visible_w = 1;
    if (visible_h < 1) visible_h = 1;

    const int sim_num_x = visible_w + 2;
    const int sim_num_y = visible_h + 2;

    float tank_w = sim_w;
    float tank_h = sim_h;

    float hx = tank_w / (float)(sim_num_x - 1);
    float hy = tank_h / (float)(sim_num_y - 1);
    float h = MIN(hx, hy);
    if (!(h > 0.0f) || !isfinite(h)) return NULL;

    tank_w = h * (float)(sim_num_x - 1);
    tank_h = h * (float)(sim_num_y - 1);

    float density = 1000.0f;
    float rel_water_h = fill_ratio;
    float rel_water_w = 0.8f;

    float r = 1.2f * h;   /* 物理碰撞半径：1.2×h → 屏幕间距 ~9.5px，225粒子底部堆积高度约 80px */
    float dx = 2.0f * r;
    float dy = (sqrtf(3.0f) / 2.0f) * dx;

    int num_x = (int)floorf((rel_water_w * tank_w - 2.0f * h - 2.0f * r) / dx);
    int num_y = (int)floorf((rel_water_h * tank_h - 2.0f * h - 2.0f * r) / dy);
    int base_particles = MAX(num_x * num_y, 1);
    int max_particles = MAX(base_particles + 256, base_particles * 2);

    /* FlipFluid 结构体本身也放 PSRAM */
    FlipFluid* f = (FlipFluid*)psram_calloc(1, sizeof(FlipFluid));
    if (!f) return NULL;

    f->density = density;
    f->f_num_x = sim_num_x;
    f->f_num_y = sim_num_y;
    f->h = h;
    f->f_inv_spacing = 1.0f / f->h;
    f->f_num_cells = f->f_num_x * f->f_num_y;

    f->max_particles = max_particles;
    f->num_particles = 0;

    f->particle_radius = r;
    f->p_inv_spacing = 1.0f / (2.2f * r);
    f->p_num_x = (int)floorf(tank_w * f->p_inv_spacing) + 1;
    f->p_num_y = (int)floorf(tank_h * f->p_inv_spacing) + 1;
    f->p_num_cells = f->p_num_x * f->p_num_y;

    f->AIR_CELL = 0;
    f->FLUID_CELL = 1;
    f->SOLID_CELL = 2;

    f->gravity_scale = 9.81f;
    f->push_iters = 1;
    f->pressure_iters = 12;
    f->flip_ratio = 0.9f;
    f->sim_w = tank_w;
    f->sim_h = tank_h;

    if (!alloc_floats(&f->u, f->f_num_cells) ||
        !alloc_floats(&f->v, f->f_num_cells) ||
        !alloc_floats(&f->du, f->f_num_cells) ||
        !alloc_floats(&f->dv, f->f_num_cells) ||
        !alloc_floats(&f->prev_u, f->f_num_cells) ||
        !alloc_floats(&f->prev_v, f->f_num_cells) ||
        !alloc_floats(&f->p, f->f_num_cells) ||
        !alloc_floats(&f->s, f->f_num_cells) ||
        !alloc_i32(&f->cell_type, f->f_num_cells) ||
        !alloc_floats(&f->particle_pos, 2 * f->max_particles) ||
        !alloc_floats(&f->particle_vel, 2 * f->max_particles) ||
        !alloc_floats(&f->particle_density, f->f_num_cells) ||
        !alloc_i32(&f->num_cell_particles, f->p_num_cells) ||
        !alloc_i32(&f->first_cell_particle, f->p_num_cells + 1) ||
        !alloc_i32(&f->cell_particle_ids, f->max_particles)) {
        flip_destroy(f);
        return NULL;
    }

    f->num_particles = num_x * num_y;
    int p_idx = 0;
    for (int i = 0; i < num_x; i++) {
        for (int j = 0; j < num_y; j++) {
            f->particle_pos[p_idx + 0] = h + r + dx * i + ((j % 2 == 0) ? 0.0f : r);
            f->particle_pos[p_idx + 1] = h + r + dy * j;
            p_idx += 2;
        }
    }

    int nn = f->f_num_y;
    for (int i = 0; i < f->f_num_x; i++) {
        for (int j = 0; j < f->f_num_y; j++) {
            float ss = 1.0f;
            if (i == 0 || i == f->f_num_x - 1 || j == 0 || j == f->f_num_y - 1) {
                ss = 0.0f;
            }
            f->s[i * nn + j] = ss;
        }
    }

    f->particle_rest_density = 0.0f;
    f->base_particles = num_x * num_y;
    gamma_init_once();

    return f;
}

void flip_destroy(FlipFluid* f) {
    if (!f) return;
    PSRAM_FREE(f->u);
    PSRAM_FREE(f->v);
    PSRAM_FREE(f->du);
    PSRAM_FREE(f->dv);
    PSRAM_FREE(f->prev_u);
    PSRAM_FREE(f->prev_v);
    PSRAM_FREE(f->p);
    PSRAM_FREE(f->s);
    PSRAM_FREE(f->cell_type);
    PSRAM_FREE(f->particle_pos);
    PSRAM_FREE(f->particle_vel);
    PSRAM_FREE(f->particle_density);
    PSRAM_FREE(f->num_cell_particles);
    PSRAM_FREE(f->first_cell_particle);
    PSRAM_FREE(f->cell_particle_ids);
    PSRAM_FREE(f);
}

/* ------------------------------------------------------------------ */
/* CFL 自适应子步参数                                                   */
/* 与 Python flip_log_replay.py 中 CFL_MAX / MAX_SUBSTEPS 完全对应     */
/* ------------------------------------------------------------------ */
/** 每子步最大 CFL 数（< 1 保证稳定）。降低可提升稳定性但增加 CPU 开销 */
static const float   FLIP_CFL_MAX      = 0.5f;
/** ESP32 性能预算内允许的最大子步数 */
static const int32_t FLIP_MAX_SUBSTEPS = 4;

/* 单个子步（所有算法步骤 + 阻尼限幅） */
static void flip_substep(FlipFluid* f, float dt_sub, float Gx, float Gy) {
    integrate_particles(f->num_particles, f->particle_pos, f->particle_vel,
                        dt_sub, Gx, Gy);

    push_particles_apart(f->num_particles, f->particle_pos, f->particle_radius,
                         f->p_inv_spacing, f->p_num_x, f->p_num_y,
                         f->num_cell_particles, f->first_cell_particle,
                         f->cell_particle_ids, f->push_iters);
    handle_particle_collisions(f->num_particles, f->particle_pos, f->particle_vel,
                               f->f_inv_spacing, f->f_num_x, f->f_num_y,
                               f->particle_radius);
    transfer_velocities(1, f->flip_ratio, f->num_particles, f->particle_pos,
                        f->particle_vel, f->u, f->v, f->du, f->dv,
                        f->prev_u, f->prev_v, f->cell_type, f->s,
                        f->f_num_x, f->f_num_y, f->h, f->f_inv_spacing,
                        f->AIR_CELL, f->FLUID_CELL, f->SOLID_CELL);
    update_particle_density(f->num_particles, f->particle_pos, f->particle_density,
                            f->f_num_x, f->f_num_y, f->h, f->f_inv_spacing);

    if (f->particle_rest_density == 0.0f) {
        f->particle_rest_density = calculate_rest_density(
            f->f_num_cells, f->cell_type, f->particle_density, f->FLUID_CELL);
    }

    /* compensate_drift=0: 关闭密度补偿 */
    solve_incompressibility(f->pressure_iters, dt_sub, 1.5f, 0,
                            f->p, f->u, f->v, f->prev_u, f->prev_v,
                            f->s, f->cell_type, f->particle_density,
                            f->particle_rest_density, f->f_num_x, f->f_num_y,
                            f->h, f->density, f->FLUID_CELL);
    transfer_velocities(0, f->flip_ratio, f->num_particles, f->particle_pos,
                        f->particle_vel, f->u, f->v, f->du, f->dv,
                        f->prev_u, f->prev_v, f->cell_type, f->s,
                        f->f_num_x, f->f_num_y, f->h, f->f_inv_spacing,
                        f->AIR_CELL, f->FLUID_CELL, f->SOLID_CELL);

    /* 每子步施加阻尼 + 安全限幅（与 Python apply_damping 完全一致） */
    {
        const float damp   = 0.97f;
        const float v_max  = 6.0f;
        const float v_max2 = v_max * v_max;
        int np = f->num_particles;
        for (int i = 0; i < np; i++) {
            float vx = f->particle_vel[2 * i + 0] * damp;
            float vy = f->particle_vel[2 * i + 1] * damp;
            float v2 = vx * vx + vy * vy;
            if (v2 > v_max2) {
                float inv = v_max / sqrtf(v2);
                vx *= inv;
                vy *= inv;
            }
            f->particle_vel[2 * i + 0] = vx;
            f->particle_vel[2 * i + 1] = vy;
        }
    }
}

void flip_step(FlipFluid* f, float dt, float gx, float gy) {
    if (!f) return;

    float Gx = gx * f->gravity_scale;
    float Gy = gy * f->gravity_scale;

    /* ---- CFL 自适应子步 ------------------------------------------ *
     * 与 Python 版 step() 完全镜像：                                   *
     *   eff_vmax = vmax_current + |gravity_increment|                  *
     *   n_subs   = ceil(eff_vmax * dt / (CFL_MAX * h))                 *
     *   dt_sub   = dt / n_subs                                         *
     * ---------------------------------------------------------------- */
    float vmax2 = 0.0f;
    int np = f->num_particles;
    for (int i = 0; i < np; i++) {
        float vx = f->particle_vel[2 * i + 0];
        float vy = f->particle_vel[2 * i + 1];
        float v2 = vx * vx + vy * vy;
        if (v2 > vmax2) vmax2 = v2;
    }
    float vmax = (vmax2 > 0.0f) ? sqrtf(vmax2) : 0.0f;

    /* 本帧重力增量估算 */
    float grav_inc = sqrtf(Gx * Gx + Gy * Gy) * dt;
    float eff_vmax = vmax + grav_inc;
    if (eff_vmax < f->h) eff_vmax = f->h;  /* 至少 1 格，避免 n_subs=0 */

    int n_subs = (int)ceilf(eff_vmax * dt / (FLIP_CFL_MAX * f->h));
    if (n_subs < 1) n_subs = 1;
    if (n_subs > FLIP_MAX_SUBSTEPS) n_subs = FLIP_MAX_SUBSTEPS;

    float dt_sub = dt / (float)n_subs;
    for (int s = 0; s < n_subs; s++) {
        flip_substep(f, dt_sub, Gx, Gy);
    }
}

void flip_trim_particles(FlipFluid* f, int32_t max_count) {
    if (!f || max_count < 1) return;
    if (f->num_particles > max_count) f->num_particles = max_count;
    if (f->base_particles > max_count) f->base_particles = max_count;
}

int32_t flip_get_particles(const FlipFluid* f,
                           float* out_x, float* out_y,
                           int32_t max_count)
{
    if (!f || !out_x || !out_y || max_count <= 0) return 0;
    int32_t n = (f->num_particles < max_count) ? f->num_particles : max_count;
    float inv_w = 1.0f / f->sim_w;
    float inv_h = 1.0f / f->sim_h;
    for (int32_t i = 0; i < n; i++) {
        out_x[i] = f->particle_pos[2 * i + 0] * inv_w;
        out_y[i] = f->particle_pos[2 * i + 1] * inv_h;
    }
    return n;
}

void flip_get_led_grid(const FlipFluid* f, float* out_grid, int32_t visible_w, int32_t visible_h) {
    if (!f || !out_grid) return;
    if (visible_w < 1 || visible_h < 1) return;

    int32_t max_x = f->f_num_x - 2;
    int32_t max_y = f->f_num_y - 2;
    int32_t vx = MIN(visible_w, max_x);
    int32_t vy = MIN(visible_h, max_y);

    get_led_grid(f, out_grid, vx, vy);
}
