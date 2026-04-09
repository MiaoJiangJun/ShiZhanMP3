# ESP32 项目代码与开发规范

## 0. 引言
制定本规范的目的在于统一团队代码风格，提高代码的易读性、可维护性与可移植性，并规避 ESP32/FreeRTOS 嵌入式开发中常见的内存泄漏、系统崩溃等陷阱。**所有提交到主分支的代码均需严格遵守本规范。**

## 1. 命名规范 (Naming Conventions)

### 1.1 文件命名
* 文件名全部使用**小写字母**，单词间使用下划线 `_` 分隔。
* 文件名应能清晰表达模块功能。
* 示例：`wifi_manager.c`, `sensor_bme280.h`。

### 1.2 变量命名
* **局部变量**：使用全小写字母加下划线（Snake Case）。示例：`uint8_t buffer_size = 0;`
* **全局变量**：尽量避免使用。必须使用时，加前缀 `g_`。示例：`uint8_t g_system_state;`
* **静态变量**：文件级静态变量加前缀 `s_`。示例：`static bool s_is_connected = false;`

### 1.3 函数命名
* 使用全小写字母加下划线，采用 `模块名_动词_宾语` 的格式。
* 示例：`wifi_init()`, `mqtt_send_message()`, `sensor_read_temperature()`。
* 仅在当前文件内使用的内部函数，必须加上 `static` 修饰符，并可选择加上 `_` 前缀，如 `static void _process_data() `。

### 1.4 宏、常量与枚举
* **宏和常量**：全部大写，单词间用下划线分隔。示例：`MAX_RETRY_COUNT`, `DEFAULT_TIMEOUT_MS`。
* **枚举类型与结构体**：类型定义加上 `_t` 后缀。
```c
typedef enum {
    WIFI_STATE_DISCONNECTED,
    WIFI_STATE_CONNECTING,
    WIFI_STATE_CONNECTED
} wifi_state_t;

typedef struct {
    uint8_t id;
    float temp;
} sensor_data_t;
```

## 2. 代码格式 (Formatting)

### 2.1 缩进与换行
* **禁止使用 Tab，统一使用 4 个空格进行缩进。**
* 每行代码长度尽量**不超过 100 个字符**，超长应折行。
* 大括号 `{` 放置：
  * 函数定义：`{` 放在下一行。
  * 控制语句（if, for, while）：`{` 放在同一行。
```c
// 函数定义
void system_init(void)
{
    // 控制语句
    if (status == OK) {
        start_task();
    } else {
        report_error();
    }
}
```

### 2.2 空格的使用
* 运算符（`+`, `-`, `=`, `==`, `&&` 等）两边必须加空格。
* 逗号 `,` 和分号 `;`（在 for 循环中）后面加空格。
* 关键字（`if`, `while`, `for`）与括号之间加空格。
* 示例：`if (a == b) { c = d + 1; }`

## 3. C/C++ 语言规范

### 3.1 数据类型
* **禁止直接使用 `int`, `long`, `short`**（由于跨平台长度不一致）。
* **必须使用 `<stdint.h>` 定义的标准类型**：`uint8_t`, `int8_t`, `uint16_t`, `int32_t`, `uint64_t` 等。
* 仅在循环计数器等无关紧要的场合可使用 `int`。

### 3.2 变量初始化与作用域
* 变量应在声明时立即初始化。
* 变量的作用域应尽可能小，尽量在靠近使用的地方声明。

### 3.3 `#define` vs `const`
* 尽量使用 `const` 或 `constexpr` (C++) 代替 `#define` 定义常量，以保留类型检查。
* 示例：`static const uint32_t TIMEOUT_MS = 1000;`

## 4. ESP32 & RTOS 特有规范（核心重点）

### 4.1 内存管理 (RAM)
* **严禁在 `while(1)` 任务循环中频繁使用 `malloc` 和 `free`**（或 C++ 的 `new`/`delete`），以防止内存碎片化导致系统崩溃。
* 内存分配应尽量在系统初始化（Startup）阶段完成。
* 若必须动态分配内存，必须检查指针是否为 `NULL`，并确保有对应的释放逻辑。

### 4.2 任务 (Tasks) 与并发
* 任何 RTOS Task 内的 `while(1)` 循环**必须**包含阻塞调用（如 `vTaskDelay()`、`xQueueReceive()` 等），**绝对禁止死循环霸占 CPU**，否则会触发看门狗（Watchdog）复位。
* 多任务间的数据共享必须使用 RTOS 机制（如 **队列 Queue**、**信号量 Semaphore**、**互斥锁 Mutex**），**严禁直接通过裸写全局变量进行多任务通信**（除非配合原子操作或关闭中断）。

### 4.3 中断服务函数 (ISR)
* ISR 函数执行时间必须**极短**。严禁在 ISR 中进行耗时计算、延时 (`vTaskDelay`)。
* ISR 函数须放在 IRAM 中（使用 `IRAM_ATTR` 宏修饰），以提高响应速度并防止 Flash Cache 命中失败导致的崩溃。
* 在 ISR 中调用 FreeRTOS API **必须使用带有 `FromISR` 后缀的函数**。
* **严禁在 ISR 中调用 `ESP_LOGx` 或 `printf`**（打印是阻塞/耗时操作）。

### 4.4 日志打印 (Logging)
* 严禁在生产代码中使用原生的 `printf()`。
* 统一使用 ESP-IDF 的日志库：`ESP_LOGE` (Error), `ESP_LOGW` (Warning), `ESP_LOGI` (Info), `ESP_LOGD` (Debug)。
* 每个文件顶部需定义对应的 `TAG`：
```c
static const char *TAG = "WIFI_MGR";
// ...
ESP_LOGI(TAG, "Connecting to AP: %s", ssid);
```

## 5. 注释规范 (Commenting)

### 5.1 头部注释
每个源文件（`.c`, `.cpp`）和头文件（`.h`）顶部需包含简短说明：
```c
/**
 * @file wifi_manager.c
 * @brief WiFi 连接管理与状态监控模块
 * @author 你的名字
 * @date 2023-10-25
 */
```

### 5.2 函数注释
API 函数必须在 `.h` 及 `.h` 文件中使用 Doxygen 格式注释。`.c` 文件内的内部函数视复杂程度注释，关键逻辑必须附带相应注释表明工作逻辑。
```c
/**
 * @brief 初始化传感器
 * 
 * @param[in] sda_pin I2C SDA 引脚号
 * @param[in] scl_pin I2C SCL 引脚号
 * @return 
 *      - ESP_OK: 成功
 *      - ESP_FAIL: 初始化失败
 */
esp_err_t sensor_init(uint8_t sda_pin, uint8_t scl_pin);
```

### 5.3 业务逻辑注释
* 注释应解释 **“为什么” (Why)** 这么做，而不是解释 **“是什么” (What)**（代码本身应该能表达“是什么”）。
* **TODO 注释**：如果留下未完成的工作，必须标记 TODO 并写明负责人或触发条件。示例：`// TODO(@zhangsan): 增加断网重连逻辑`。

## 6. Git 协作规范

### 6.1 分支管理
* `main` / `master`：稳定分支，随时可编译打包烧录。
* `dev`：开发分支，日常代码合并处。
* 个人开发应拉取特性分支：`feat/wifi-setup`, `bugfix/memory-leak`。

### 6.2 提交信息 (Commit Message)
遵循 Angular 规范，格式为 `<type>: <subject>`
* `feat`: 新功能
* `fix`: 修复 Bug
* `refactor`: 重构代码（不改变功能）
* `docs`: 更新文档
* `style`: 代码格式调整（缩进、空格等）
* 示例：`feat: add MQTT reconnect logic`

---