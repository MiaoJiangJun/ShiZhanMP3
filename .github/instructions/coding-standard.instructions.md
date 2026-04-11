---
description: "Use when writing, reviewing, or modifying any C/C++ source files for this ESP32 project. Enforces naming conventions, formatting rules, ESP32/FreeRTOS safety patterns, and logging standards defined in CODING_STANDARD.md."
applyTo: "**/*.c,**/*.h,**/*.cpp"
---

# ESP32 项目编码规范（强制执行）

本项目所有 C/C++ 代码必须严格遵守以下规范，违反将视为错误。

## 1. 命名规范

- **文件名**：全小写 + 下划线，如 `wifi_manager.c`，`sensor_bme280.h`
- **局部变量**：`snake_case`，如 `uint8_t buffer_size = 0;`
- **全局变量**：前缀 `g_`，如 `uint8_t g_system_state;`（尽量避免使用全局变量）
- **文件级静态变量**：前缀 `s_`，如 `static bool s_is_connected = false;`
- **函数**：`模块名_动词_宾语` 格式，全小写 + 下划线，如 `wifi_init()`、`mqtt_send_message()`
- **文件内部函数**：必须加 `static`，可选 `_` 前缀，如 `static void _process_data()`
- **宏/常量/枚举值**：全大写 + 下划线，如 `MAX_RETRY_COUNT`
- **枚举类型 / 结构体类型**：末尾加 `_t`，如 `wifi_state_t`，`sensor_data_t`

## 2. 代码格式

- **缩进**：4 个空格，**禁止使用 Tab**
- **每行不超过 100 个字符**，超长折行
- **大括号位置**：
  - 函数定义：`{` 单独放下一行
  - `if` / `for` / `while`：`{` 放在同一行

```c
void system_init(void)
{
    if (status == OK) {
        start_task();
    } else {
        report_error();
    }
}
```

- 运算符（`+`, `-`, `=`, `==`, `&&` 等）两边必须有空格
- 逗号与分号后加空格
- 关键字（`if`, `while`, `for`）与括号之间加空格

## 3. C 语言规范

- **禁止直接使用 `int`, `long`, `short`**；必须使用 `<stdint.h>` 标准类型：`uint8_t`, `int32_t`, `uint64_t` 等（循环计数器可用 `int`）
- 变量声明时必须立即初始化，作用域尽量小
- **优先使用 `const` 或 `constexpr` 代替 `#define` 定义常量**，如 `static const uint32_t TIMEOUT_MS = 1000;`

## 4. ESP32 & FreeRTOS 规范（核心，不得违反）

### 内存管理
- **严禁在任务 `while(1)` 循环中频繁 `malloc` / `free`**，防止内存碎片化
- 动态分配后必须检查指针是否为 `NULL`，并确保配对释放

### 任务（Task）
- 任务 `while(1)` 循环中**必须包含阻塞调用**（`vTaskDelay()`、`xQueueReceive()` 等），禁止死循环空转（否则触发 Watchdog 复位）
- 多任务间共享数据**必须使用 Queue / Semaphore / Mutex**；**严禁裸写全局变量进行多任务通信**

### 中断服务函数（ISR）
- ISR 执行时间必须极短，**禁止耗时操作和 `vTaskDelay()`**
- ISR 函数必须使用 `IRAM_ATTR` 修饰
- ISR 中调用 FreeRTOS API 必须使用 `FromISR` 后缀版本
- **严禁在 ISR 中调用 `ESP_LOGx` 或 `printf`**

### 日志打印
- **严禁使用 `printf()`**；统一使用 ESP-IDF 日志宏：`ESP_LOGE` / `ESP_LOGW` / `ESP_LOGI` / `ESP_LOGD`
- 每个文件顶部定义 TAG：

```c
static const char *TAG = "MODULE_NAME";
ESP_LOGI(TAG, "Connecting to %s", ssid);
```

## 5. 注释规范

- **每个 `.c` / `.h` 文件顶部**必须包含文件头注释：

```c
/**
 * @file module_name.c
 * @brief 模块功能简述
 */
```

- **API 函数**必须使用 Doxygen 格式注释：

```c
/**
 * @brief 初始化传感器
 * @param[in] sda_pin I2C SDA 引脚号
 * @param[in] scl_pin I2C SCL 引脚号
 * @return ESP_OK 成功，ESP_FAIL 失败
 */
esp_err_t sensor_init(uint8_t sda_pin, uint8_t scl_pin);
```

- 注释应解释**"为什么"**，而非重复代码本身
- 未完成工作标记：`// TODO(@name): 说明`

## 6. Git 提交规范

Commit message 格式：`<type>: <subject>`

| type | 用途 |
|------|------|
| `feat` | 新功能 |
| `fix` | 修复 Bug |
| `refactor` | 重构（不改变功能） |
| `docs` | 更新文档 |
| `style` | 代码格式调整 |

示例：`feat: add MQTT reconnect logic`
