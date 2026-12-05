/*
 * SPDX-FileCopyrightText: 2015-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

// =============================================================================
// 【作用】本文件是 ESP-IDF release/v5.5 (commit 87912cd291, 与本机
//   framework-arduinoespressif32-libs 的 5.5.0+sha.87912cd291 对应) 中
//   components/esp_system/esp_ipc.c 的源码级 shadow(影子实现)。
//   除"IPC 任务栈深度"一处外, 逻辑与上游原文逐字一致。
//
// 【为什么需要 shadow】预编译框架把 IPC 任务栈砍成 1024 字节
//   (esp32s3/dio_qspi/include/sdkconfig.h:1118 CONFIG_ESP_IPC_TASK_STACK_SIZE 1024,
//   IDF 上游默认是 1536)。ipc_task 会在自己的栈上直接执行 esp_ipc_call_blocking
//   派发过来的回调; BT 控制器 init 的 interrupt_alloc_wrapper -> btdm_intr_alloc
//   -> esp_intr_alloc(S3 的 SOC_CPU_HAS_FLEXIBLE_INTC 分支 + shared 中断分支 + 堆分配)
//   这条调用链在 1KB 栈上擦线越线, 触发 "Stack canary watchpoint triggered (ipc0)"
//   panic(VRCodeActivity 打开配对时闪退)。同型病灶在 main.cpp:1125-1149 已有实录:
//   2026-08-07 开机随机重启是 ipc1 + gpio_isr_register -> esp_intr_alloc, 当时靠
//   setup 早期 gpio_install_isr_service(0) 绕开 GPIO 路径, 但绕不开 BT 这条路径。
//   改 sdkconfig.h 或加编译期 -D 都无效 —— 预编译库已按 1024 编译固化, 只能从源码替换。
//
// 【替换机理】本文件编出的 src/esp_ipc.c.o 无条件参与链接, 提供上游 obj 的全部
//   3 个全局符号(esp_ipc_call / esp_ipc_call_blocking / esp_ipc_call_nonblocking);
//   链接器因此不再从 dio_qspi/libesp_system.a 拉入 esp_ipc.c.obj(它仅在这 3 个符号
//   未解析时才被拉入)。所以不会 multiple definition, 且本文件的 DRAM_ATTR 静态缓冲
//   与库 obj 的等量互换, DRAM 静态占用净变化为 0(不违反本项目 DRAM 铁律)。
//   esp_ipc_init 带 __attribute__((constructor)), 由启动代码自动执行, 与库版本一致。
//
// 【代价】ipc0/ipc1 任务栈是 xTaskCreatePinnedToCore 的运行时堆分配:
//   1024 -> 4096 字节/核, 双核共多占 (4096-1024)*2 = 6144 字节运行时堆;
//   heap_caps_get_total_size(8BIT) 不变(总量是链接期静态量), 仅 free heap 减少。
//   如需微调, 在 platformio.ini 的 build_flags 加
//   -DCROSSPOINT_IPC_TASK_STACK_SIZE=<字节数> 即可, 不必改本文件。
//
// 【验证方法(编译后)】
//   1) grep -n "esp_ipc.c.obj" .pio/build/e39p1/firmware.map
//      -> 不应再出现 dio_qspi/libesp_system.a(esp_ipc.c.obj);
//   2) xtensa-esp32s3-elf-size -A .pio/build/e39p1/firmware.elf | grep -E '\.bss|\.data|\.noinit'
//      -> 三段之和与改动前一致;
//   3) 实机反复打开 VRCodeActivity 配对, 不再出现 ipc0 canary panic。
//
// -----------------------------------------------------------------------------
// 【本文件引入的头文件及其提供的 宏 / 类型 / 函数】
//   sdkconfig.h                       -> CONFIG_ESP_IPC_ENABLE, CONFIG_ESP_IPC_TASK_STACK_SIZE,
//                                       CONFIG_ESP_IPC_ISR_ENABLE, CONFIG_ESP_IPC_USES_CALLERS_PRIORITY,
//                                       CONFIG_COMPILER_OPTIMIZATION_NONE, CONFIG_FREERTOS_NUMBER_OF_CORES
//   stddef.h                          -> NULL, size_t
//   stdlib.h                          -> abort()
//   string.h                          -> (上游原文保留, 本文件未直接调用)
//   assert.h                          -> assert()
//   esp_err.h                         -> esp_err_t, ESP_OK, ESP_ERR_INVALID_ARG,
//                                       ESP_ERR_INVALID_STATE, ESP_FAIL
//   esp_ipc.h                         -> esp_ipc_func_t (void (*)(void*)), 三个 esp_ipc_call_* 公开声明
//   esp_private/esp_ipc_isr.h         -> esp_ipc_isr_init()
//   esp_private/esp_system_attr.h     -> ESP_SYSTEM_IRAM_ATTR
//   esp_cpu.h                         -> esp_cpu_compare_and_set()
//   freertos/FreeRTOS.h               -> BaseType_t / UBaseType_t / TickType_t, pdTRUE, pdFALSE,
//                                       portMAX_DELAY, configMAX_PRIORITIES, portNUM_PROCESSORS,
//                                       xPortGetCoreID(), xPortInIsrContext() (port 层间接引入)
//   freertos/task.h                   -> TaskHandle_t, taskSCHEDULER_RUNNING,
//                                       xTaskCreatePinnedToCore(), ulTaskNotifyTake(),
//                                       xTaskNotifyGive(), vTaskNotifyGiveFromISR(),
//                                       xTaskGetSchedulerState(), xTaskGetCurrentTaskHandle(),
//                                       uxTaskPriorityGet(), vTaskPrioritySet()
//   freertos/semphr.h                 -> SemaphoreHandle_t, StaticSemaphore_t,
//                                       xSemaphoreCreateMutexStatic(), xSemaphoreCreateBinaryStatic(),
//                                       xSemaphoreTake(), xSemaphoreGive()
//   (由上述 IDF 头链间接引入)          -> DRAM_ATTR
// =============================================================================

#include "sdkconfig.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "esp_err.h"
#include "esp_ipc.h"
#include "esp_private/esp_ipc_isr.h"
#include "esp_private/esp_system_attr.h"
#include "esp_cpu.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#define IPC_MAX_PRIORITY (configMAX_PRIORITIES - 1)

#if CONFIG_ESP_IPC_ENABLE

// -----------------------------------------------------------------------------
// 【本 shadow 唯一的功能性改动】把 IPC 任务栈深度从预编译 sdkconfig 的 1024 提到 4096。
// 【作用】给 ipc_task 上的 esp_intr_alloc 调用链留出余量, 消除 canary 越线。
// 【入参】无(编译期常量)。单位: 字节 —— ESP-IDF FreeRTOS 的
//   xTaskCreatePinnedToCore() 的 usStackDepth 按字节计(task.h 文档 "stack size
//   DEFINED IN BYTES"), 不是原生 FreeRTOS 的"字数"。
// 【返回值】无。
// 【上游原文】
//   #if CONFIG_COMPILER_OPTIMIZATION_NONE
//   #define IPC_STACK_SIZE (CONFIG_ESP_IPC_TASK_STACK_SIZE + 0x100)
//   #else
//   #define IPC_STACK_SIZE (CONFIG_ESP_IPC_TASK_STACK_SIZE)
//   #endif
// 【改动后】仅把 CONFIG_ESP_IPC_TASK_STACK_SIZE 换成可 -D 覆盖的本工程常量,
//   CONFIG_COMPILER_OPTIMIZATION_NONE 时 +0x100 的原有补偿逻辑原样保留。
// -----------------------------------------------------------------------------
#ifndef CROSSPOINT_IPC_TASK_STACK_SIZE
#define CROSSPOINT_IPC_TASK_STACK_SIZE 4096
#endif

#if CONFIG_COMPILER_OPTIMIZATION_NONE
#define IPC_STACK_SIZE (CROSSPOINT_IPC_TASK_STACK_SIZE + 0x100)
#else
#define IPC_STACK_SIZE (CROSSPOINT_IPC_TASK_STACK_SIZE)
#endif //CONFIG_COMPILER_OPTIMIZATION_NONE

static DRAM_ATTR StaticSemaphore_t s_ipc_mutex_buffer[CONFIG_FREERTOS_NUMBER_OF_CORES];
static DRAM_ATTR StaticSemaphore_t s_ipc_ack_buffer[CONFIG_FREERTOS_NUMBER_OF_CORES];

static TaskHandle_t s_ipc_task_handle[CONFIG_FREERTOS_NUMBER_OF_CORES];
static SemaphoreHandle_t s_ipc_mutex[CONFIG_FREERTOS_NUMBER_OF_CORES];    // This mutex is used as a global lock for esp_ipc_* APIs
static SemaphoreHandle_t s_ipc_ack[CONFIG_FREERTOS_NUMBER_OF_CORES];      // Semaphore used to acknowledge that task was woken up,
static volatile esp_ipc_func_t s_func[CONFIG_FREERTOS_NUMBER_OF_CORES] = { 0 };   // Function which should be called by high priority task
static void * volatile s_func_arg[CONFIG_FREERTOS_NUMBER_OF_CORES];       // Argument to pass into s_func
typedef enum {
    IPC_WAIT_NO = 0,
    IPC_WAIT_FOR_START,
    IPC_WAIT_FOR_END,
} esp_ipc_wait_t;

static esp_ipc_wait_t volatile s_wait_for[portNUM_PROCESSORS];

static volatile esp_ipc_func_t s_no_block_func[portNUM_PROCESSORS] = { 0 };
static volatile bool s_no_block_func_and_arg_are_ready[portNUM_PROCESSORS] = { 0 };
static void * volatile s_no_block_func_arg[portNUM_PROCESSORS];

// -----------------------------------------------------------------------------
// 【方法】ipc_task
// 【作用】每个核一个的高优先级 IPC 服务任务; 被 task notification 唤醒后, 在
//   "自己的任务栈"上直接执行 esp_ipc_call_* 派发过来的回调函数。本 shadow 修复的
//   就是这条 (*func)(func_arg) 路径的栈深度(BT 中断分配即在此执行)。
// 【入参】void* arg: 创建任务时传入的核编号(0/1), 强转为 int cpuid;
//   取值由 esp_ipc_init 的循环变量 i 决定, 范围 [0, CONFIG_FREERTOS_NUMBER_OF_CORES)。
// 【返回值】void。函数体是 while(true) 死循环, 永不返回。
// -----------------------------------------------------------------------------
static void ESP_SYSTEM_IRAM_ATTR ipc_task(void* arg)
{
    const int cpuid = (int) arg;

    assert(cpuid == xPortGetCoreID());
#ifdef CONFIG_ESP_IPC_ISR_ENABLE
    // 作用: 初始化本核的 IPC ISR(高速 cross-core 调用/stall 其他核)支持。
    //   sdkconfig.h:1120 CONFIG_ESP_IPC_ISR_ENABLE=1, 与预编译库同配置, 必须保留此调用。
    //   签名: void esp_ipc_isr_init(void); 入参: 无; 返回值: 无。
    esp_ipc_isr_init();
#endif

    while (true) {
        // 作用: 带清零地等待 task notification, 收到后返回通知计数值; 用作 IPC 任务的休眠/唤醒闸门。
        //   签名: uint32_t ulTaskNotifyTake(BaseType_t xClearCountOnExit, TickType_t xTicksToWait);
        //   入参: pdTRUE=返回前把计数清零, portMAX_DELAY=无通知则永久阻塞;
        //   返回值: 清零前的通知计数值(本文件未使用)。
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        if (s_no_block_func_and_arg_are_ready[cpuid] && s_no_block_func[cpuid]) {
            (*s_no_block_func[cpuid])(s_no_block_func_arg[cpuid]);
            s_no_block_func_and_arg_are_ready[cpuid] = false;
            s_no_block_func[cpuid] = NULL;
        }

#ifndef CONFIG_FREERTOS_UNICORE
        if (s_func[cpuid]) {
            // we need to cache s_func, s_func_arg and ipc_ack variables locally
            // because they can be changed by a subsequent IPC call (after xTaskNotify(caller_task_handle)).
            esp_ipc_func_t func = s_func[cpuid];
            void* func_arg = s_func_arg[cpuid];
            esp_ipc_wait_t ipc_wait = s_wait_for[cpuid];
            SemaphoreHandle_t ipc_ack = s_ipc_ack[cpuid];
            s_func[cpuid] = NULL;

            if (ipc_wait == IPC_WAIT_FOR_START) {
                xSemaphoreGive(ipc_ack);
                (*func)(func_arg);
            } else if (ipc_wait == IPC_WAIT_FOR_END) {
                // 作用: 同步式 IPC —— 在本 ipc 任务栈上执行目标回调后才 give ack 放行调用方。
                //   BT 控制器的 interrupt_alloc_wrapper 走的就是这一支(esp_ipc_call_blocking)。
                //   签名: void (*esp_ipc_func_t)(void*); 入参: func_arg(由调用方透传);
                //   返回值: 无。栈溢出点即在此调用链内部, 故 IPC_STACK_SIZE 必须给足。
                (*func)(func_arg);
                xSemaphoreGive(ipc_ack);
            } else {
                abort();
            }
        }
#endif // !CONFIG_FREERTOS_UNICORE
    }
}

/*
 * Initialize inter-processor call module. This function is called automatically
 * on CPU start and should not be called from the application.
 *
 * This function start two tasks, one on each CPU. These tasks are started
 * with high priority. These tasks are normally inactive, waiting until one of
 * the esp_ipc_call_* functions to be used. One of these tasks will be
 * woken up to execute the callback provided to esp_ipc_call_nonblocking or
 * esp_ipc_call_blocking.
 */
// -----------------------------------------------------------------------------
// 【方法】esp_ipc_init (static, __attribute__((constructor)))
// 【作用】启动期自动执行(由 C runtime 的 .init_array 收集, 无需 app 调用): 为每个核
//   创建静态信号量缓冲 + 一个 ipcX 任务(ipc0/ipc1)。shadow 与库版本完全一致。
// 【入参】void(无)。
// 【返回值】void。内部 assert(res == pdTRUE), 任务创建失败直接断言终止。
// -----------------------------------------------------------------------------
static void esp_ipc_init(void) __attribute__((constructor));

static void esp_ipc_init(void)
{
    char task_name[] = "ipcX"; // up to 10 ipc tasks/cores (0-9)

    for (int i = 0; i < CONFIG_FREERTOS_NUMBER_OF_CORES; ++i) {
        task_name[3] = i + (char)'0';
        // 作用: 用静态缓冲创建互斥量/二值信号量, 避免从堆里再申请内核对象。
        //   签名: SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *pxMutexBuffer);
        //         SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *pxSemaphoreBuffer);
        //   入参: 本文件 DRAM_ATTR 静态数组元素的地址; 返回值: 信号量句柄(失败为 NULL)。
        s_ipc_mutex[i] = xSemaphoreCreateMutexStatic(&s_ipc_mutex_buffer[i]);
        s_ipc_ack[i] = xSemaphoreCreateBinaryStatic(&s_ipc_ack_buffer[i]);
        // 作用: 创建并钉核的 FreeRTOS 任务 —— 本修复的核心调用点, 第三个参数即任务栈深度。
        //   签名: BaseType_t xTaskCreatePinnedToCore(TaskFunction_t pvTaskCode,
        //            const char *const pcName, const configSTACK_DEPTH_TYPE usStackDepth,
        //            void *const pvParameters, UBaseType_t uxPriority,
        //            TaskHandle_t *const pvCreatedTask, const BaseType_t xCoreID);
        //   入参含义(按位置):
        //     ipc_task        : 任务入口函数;
        //     task_name       : "ipc0"/"ipc1", panic 日志里的任务名就是它;
        //     IPC_STACK_SIZE  : 栈深度, 单位字节; 上游=1024, 本 shadow=4096;
        //     (void*)i        : 传给 ipc_task 的 cpuid;
        //     IPC_MAX_PRIORITY: 最高优先级(configMAX_PRIORITIES-1), 保证 IPC 及时响应;
        //     &s_ipc_task_handle[i]: 输出型, 回写任务句柄;
        //     i               : 把任务钉在第 i 号核。
        //   返回值: pdTRUE(pdPASS) 创建成功, errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY 堆不足。
        BaseType_t res = xTaskCreatePinnedToCore(ipc_task, task_name, IPC_STACK_SIZE, (void*) i,
                                                 IPC_MAX_PRIORITY, &s_ipc_task_handle[i], i);
        assert(res == pdTRUE);
        (void)res;
    }
}

// -----------------------------------------------------------------------------
// 【方法】esp_ipc_call_and_wait (static)
// 【作用】同步 IPC 的公共实现: 校验参数/调度器状态 -> 防递归 -> 拿全局互斥锁 ->
//   写入待执行函数与参数 -> 通知目标核的 ipc 任务 -> 阻塞等 ack -> 释放锁。
// 【入参】
//   uint32_t cpu_id : 目标核编号, 必须 < CONFIG_FREERTOS_NUMBER_OF_CORES;
//   esp_ipc_func_t func : 要在目标核 ipc 任务栈上执行的回调(void (*)(void*));
//   void* arg : 透传给 func 的参数;
//   esp_ipc_wait_t wait_for : IPC_WAIT_FOR_START=回调执行前就放行调用方,
//                             IPC_WAIT_FOR_END=等回调执行完才放行(blocking)。
// 【返回值】esp_err_t: ESP_OK 成功; ESP_ERR_INVALID_ARG cpu_id 越界;
//   ESP_ERR_INVALID_STATE ipc 任务未创建或调度器未运行。
// -----------------------------------------------------------------------------
static esp_err_t esp_ipc_call_and_wait(uint32_t cpu_id, esp_ipc_func_t func, void* arg, esp_ipc_wait_t wait_for)
{
    if (cpu_id >= CONFIG_FREERTOS_NUMBER_OF_CORES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_ipc_task_handle[cpu_id] == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) {
        return ESP_ERR_INVALID_STATE;
    }

    TaskHandle_t task_handler = xTaskGetCurrentTaskHandle();
    // It checks the recursion call: esp_ipc_call_... -> ipc_task -> esp_ipc_call_...
    if (task_handler == s_ipc_task_handle[cpu_id]) {
        // If the caller task is already the ipc_task, we can run the callback function immediately
        func(arg);
        return ESP_OK;
    }
#ifdef CONFIG_ESP_IPC_USES_CALLERS_PRIORITY
    UBaseType_t priority_of_current_task = uxTaskPriorityGet(task_handler);
    UBaseType_t priority_of_running_ipc_task = uxTaskPriorityGet(s_ipc_task_handle[cpu_id]);
    if (priority_of_running_ipc_task < priority_of_current_task) {
        // 作用: 临时提升目标 ipc 任务优先级到调用方水平, 防优先级反转导致 IPC 迟迟不执行。
        //   签名: void vTaskPrioritySet(TaskHandle_t xTask, UBaseType_t uxNewPriority);
        //   入参: ipc 任务句柄 / 调用方优先级; 返回值: 无。
        vTaskPrioritySet(s_ipc_task_handle[cpu_id], priority_of_current_task);
    }

    xSemaphoreTake(s_ipc_mutex[cpu_id], portMAX_DELAY);
    vTaskPrioritySet(s_ipc_task_handle[cpu_id], priority_of_current_task);
#else
    xSemaphoreTake(s_ipc_mutex[0], portMAX_DELAY);
#endif

    s_func_arg[cpu_id] = arg;
    s_wait_for[cpu_id] = wait_for;
    // s_func must be set after all other parameters. The ipc_task use this as indicator of the IPC is prepared.
    s_func[cpu_id] = func;
    xTaskNotifyGive(s_ipc_task_handle[cpu_id]);
    xSemaphoreTake(s_ipc_ack[cpu_id], portMAX_DELAY);

#ifdef CONFIG_ESP_IPC_USES_CALLERS_PRIORITY
    xSemaphoreGive(s_ipc_mutex[cpu_id]);
#else
    xSemaphoreGive(s_ipc_mutex[0]);
#endif
    return ESP_OK;
}

// -----------------------------------------------------------------------------
// 【方法】esp_ipc_call (导出符号之一, 与库 obj 同名同类, C linkage)
// 【作用】异步 IPC: 回调在目标核开始执行前(IPC_WAIT_FOR_START)即返回给调用方。
// 【入参】cpu_id 目标核; func 回调; arg 回调参数。
// 【返回值】esp_err_t, 见 esp_ipc_call_and_wait。
// -----------------------------------------------------------------------------
esp_err_t esp_ipc_call(uint32_t cpu_id, esp_ipc_func_t func, void* arg)
{
    return esp_ipc_call_and_wait(cpu_id, func, arg, IPC_WAIT_FOR_START);
}

// -----------------------------------------------------------------------------
// 【方法】esp_ipc_call_blocking (导出符号之一)
// 【作用】同步 IPC: 等目标核把回调执行完(IPC_WAIT_FOR_END)才返回。
//   BT 控制器的 interrupt_alloc_wrapper 用本函数把 esp_intr_alloc 派发到 ipc 任务,
//   即本次 canary panic 的入口。
// 【入参】cpu_id 目标核; func 回调; arg 回调参数。
// 【返回值】esp_err_t, 见 esp_ipc_call_and_wait。
// -----------------------------------------------------------------------------
esp_err_t esp_ipc_call_blocking(uint32_t cpu_id, esp_ipc_func_t func, void* arg)
{
    return esp_ipc_call_and_wait(cpu_id, func, arg, IPC_WAIT_FOR_END);
}

// -----------------------------------------------------------------------------
// 【方法】esp_ipc_call_nonblocking (导出符号之一)
// 【作用】可在中断上下文/调度器挂起时调用的免等待 IPC: 用原子 CAS 抢占本核的
//   nonblocking 槽位, 只投递回调 + 发 task notification, 不等待执行结果。
// 【入参】cpu_id 目标核(必须 < portNUM_PROCESSORS 且 ipc 任务已创建);
//   func 回调; arg 回调参数。
// 【返回值】esp_err_t: ESP_OK 投递成功; ESP_ERR_INVALID_ARG cpu_id 越界/任务未建;
//   ESP_ERR_INVALID_STATE 同核且调度器未运行; ESP_FAIL 上一次投递尚未完成(槽位被占)。
// -----------------------------------------------------------------------------
esp_err_t esp_ipc_call_nonblocking(uint32_t cpu_id, esp_ipc_func_t func, void* arg)
{
    if (cpu_id >= portNUM_PROCESSORS || s_ipc_task_handle[cpu_id] == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (cpu_id == xPortGetCoreID() && xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) {
        return ESP_ERR_INVALID_STATE;
    }

    // Since it can be called from an interrupt or Scheduler is Suspened, it can not wait for a mutex to be released.
    // 作用: 原子比较并交换 —— 仅当槽位为空(0)时才把 func 写入, 避免与上一次投递竞争。
    //   签名: bool esp_cpu_compare_and_set(volatile uint32_t *addr,
    //            uint32_t compare_value, uint32_t new_value);  (esp_cpu.h:635)
    //   入参: 槽位地址 / 期望值 0 / 新值 func(函数指针强转为 u32);
    //   返回值: true=交换成功(本调用获得槽位), false=槽位已被占用。
    if (esp_cpu_compare_and_set((volatile uint32_t *)&s_no_block_func[cpu_id], 0, (uint32_t)func)) {
        s_no_block_func_arg[cpu_id] = arg;
        s_no_block_func_and_arg_are_ready[cpu_id] = true;

        if (xPortInIsrContext()) {
            // 作用: 在 ISR 上下文里给目标 ipc 任务发通知(ISR 安全版本), 唤醒它取走回调。
            //   签名: void vTaskNotifyGiveFromISR(TaskHandle_t xTaskToNotify,
            //            BaseType_t *pxHigherPriorityTaskWoken);
            //   入参: 目标 ipc 任务句柄 / NULL(不请求上下文切换标志); 返回值: 无。
            vTaskNotifyGiveFromISR(s_ipc_task_handle[cpu_id], NULL);
        } else {
#ifdef CONFIG_ESP_IPC_USES_CALLERS_PRIORITY
            vTaskPrioritySet(s_ipc_task_handle[cpu_id], IPC_MAX_PRIORITY);
#endif
            // 作用: 任务上下文里给目标 ipc 任务发通知, 唤醒它取走回调。
            //   签名: void xTaskNotifyGive(TaskHandle_t xTaskToNotify); 入参: 目标句柄; 返回值: 无。
            xTaskNotifyGive(s_ipc_task_handle[cpu_id]);
        }
        return ESP_OK;
    }

    // the previous call was not completed
    return ESP_FAIL;
}

#endif // CONFIG_ESP_IPC_ENABLE
