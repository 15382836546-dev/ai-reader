/*
 * =============================================================================
 *  OtaUpdateExample.cpp — ESP32-S3 (e39p1) 流式 OTA 升级示例
 * =============================================================================
 *  本文件演示「网络下载固件 .bin -> 直接写入空闲 ota 槽 -> 校验 -> 设 otadata -> 重启」
 *  的最小可运行示例, 与 crosspoint-reader 现有代码风格一致:
 *    - HTTPS 走 freeink::SecureHttpClient (wolfSSL, 由 -DFREEINK_NET_WOLFSSL=1 启用)
 *    - 下载在 detached pthread 里跑 (狼SSL/TLS 不能跑在 raw-FreeRTOS 任务, 必须 pthread/loopTask)
 *    - 流式写 ota 槽, 不把整包固件 malloc 进堆 (本板无 PSRAM, 内部 DRAM 仅 ~320KB)
 *
 *  ⚠ 前置条件: 分区表必须含 ota_0 / ota_1 / otadata (参考 partitions_c3.csv 布局)。
 *    当前 e39p1 用的 partitions.csv 是 factory-only, 本示例在其上「无法工作」,
 *    需先换分区表 + 全量重刷才有 ota 槽。
 *
 *  引入的头文件及其提供的【宏 / 类型 / 函数】:
 *    - <pthread.h>
 *        类型: pthread_t, pthread_attr_t
 *        函数: pthread_attr_init / pthread_attr_setdetachstate / pthread_attr_setstacksize / pthread_create
 *        -> 提供 POSIX 线程, 用于把狼SSL 下载放到 pthread 上下文 (避开 raw-FreeRTOS 任务的 TLS 崩溃)。
 *    - "freertos/FreeRTOS.h" / "freertos/task.h"
 *        类型: StackType_t (栈单元类型, 本板为 uint8_t)
 *        函数: uxTaskGetStackHighWaterMark(NULL)
 *        -> 读当前任务栈高水位 (历史最小剩余字节), 用于栈探针, 确认 16KB 够用。
 *    - "SecureHttpClient.h" (freeink-sdk/libs/network/SecureNet)
 *        类型: freeink::SecureHttpClient, DataCallback, AbortCallback
 *        函数: SecureHttpClient::begin / setTimeout / setInsecure / GET
 *        -> wolfSSL HTTPS 客户端; GET(onData, shouldAbort) 以回调方式流式收响应体。
 *    - "esp_ota_ops.h"
 *        类型: esp_partition_t, esp_ota_handle_t, esp_err_t, esp_ota_img_states_t
 *        宏:   OTA_SIZE_UNKNOWN (= (size_t)-1, 表示流式、下载前未知总大小)
 *        函数: esp_ota_get_next_update_partition / esp_ota_begin / esp_ota_write /
 *              esp_ota_end / esp_ota_set_boot_partition /
 *              esp_ota_mark_app_valid_cancel_rollback / esp_ota_get_state
 *        -> ESP-IDF OTA 核心 API: 选空闲槽 / 开写 / 写块 / 收尾校验 / 设启动槽 / 确认有效。
 *    - "esp_partition.h"
 *        宏:   ESP_PARTITION_TYPE_APP
 *        类型: esp_partition_t (含 address / size / label / subtype 字段)
 *        函数: esp_partition_read (读已写内容做校验, 本示例未用)
 *        -> 分区描述与底层读写。
 *    - "esp_system.h"
 *        函数: esp_restart()
 *        -> 软件重启, 让 bootloader 按 otadata 选槽启动新固件。
 *    - "esp_err.h"
 *        宏:   ESP_OK / ESP_FAIL / ESP_ERR_NOT_FOUND / ESP_ERR_INVALID_ARG / ESP_ERR_OTA_VALIDATE_FAILED
 *        函数: esp_err_to_name(err)
 *        -> 错误码与可读名转换。
 *    - "esp_log.h"
 *        宏:   ESP_LOGE / ESP_LOGI / ESP_LOGW
 *        -> 日志输出。
 *    - <string> / <memory> / <cstdint> / <cstddef>
 *        类型: std::string, std::unique_ptr, uint8_t, size_t 等。
 * =============================================================================
 */

#include <pthread.h>
#include <string>
#include <memory>
#include <cstdint>
#include <cstddef>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "SecureHttpClient.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_err.h"
#include "esp_log.h"

static const char* TAG = "OTAEX";

// 升级上下文: 跨线程传递参数与结果 (与项目 CloudDownloadCtx 同款手法)。
struct OtaCtx {
  std::string url;                       // 固件 .bin 的完整 https 地址
  const esp_partition_t* update_part = nullptr;  // 选中的空闲 ota 槽
  esp_ota_handle_t ota_handle = 0;       // esp_ota_begin 得到的写句柄
  size_t written = 0;                    // 已写入字节数 (运行时示例: 5381744)
  bool cancel = false;                   // 中止标志 (UI 可置 true 取消)
  bool done = false;                     // 线程是否结束
  esp_err_t result = ESP_OK;             // 最终结果码
};

/*
 * 【作用】执行一次完整 OTA: 选空闲槽 -> 开写 -> HTTPS 流式下载并逐块写槽 ->
 *        收尾校验 -> 设 otadata -> 重启。无独立「安装/解包」步骤 (.bin 即 flash 镜像)。
 * 【入参】ctx — OtaCtx*; 调用前需填好 ctx->url; 其余字段由本函数填充。
 * 【返回值】esp_err_t — ESP_OK 表示已成功触发重启 (不返回);
 *                       非 ESP_OK 表示中途失败 (otadata 未改, 下次启动仍回旧槽)。
 */
static esp_err_t OtaExample_performUpdate(OtaCtx* ctx) {
  // 作用: 选「当前没在跑的那个」app 槽作为更新目标 (绝不写正在运行的槽, 否则变砖)
  // 签名: esp_ota_get_next_update_partition(const esp_partition_t* start) -> const esp_partition_t*
  // 入参: start=nullptr 表示从第一个 app 槽开始向后找下一个可更新槽
  // 返回: 指向空闲 ota 槽的指针; 分区表无 ota 槽时返回 nullptr
  // 运行时示例: 当前跑 ota_0 -> 返回 ota_1 (label="ota_1", address=0x650000, size=0x640000=6.25MB)
  const esp_partition_t* update_part = esp_ota_get_next_update_partition(nullptr);
  if (!update_part) {
    ESP_LOGE(TAG, "no ota slot (need ota_0/ota_1/otadata in partition table)");
    return ESP_ERR_NOT_FOUND;
  }
  ctx->update_part = update_part;
  ESP_LOGI(TAG, "ota target: %s addr=0x%lx size=%u", update_part->label,
           (unsigned long)update_part->address, (unsigned)update_part->size);

  // 作用: 开始向该槽写固件; 用 OTA_SIZE_UNKNOWN 表示流式 (下载前不知道总大小)
  // 签名: esp_ota_begin(const esp_partition_t* partition, size_t image_size, esp_ota_handle_t* out_handle) -> esp_err_t
  // 入参: update_part=目标槽; image_size=OTA_SIZE_UNKNOWN(流式); &ota_handle=输出句柄
  // 返回: ESP_OK 成功; 否则失败 (槽被占用/尺寸不符等)
  esp_ota_handle_t ota_handle = 0;
  esp_err_t err = esp_ota_begin(update_part, OTA_SIZE_UNKNOWN, &ota_handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
    return err;
  }
  ctx->ota_handle = ota_handle;

  // 作用: HTTPS 下载 .bin, 每收到一块就通过回调写进 ota 槽
  // 签名: freeink::SecureHttpClient 构造 + begin/GET
  //       GET(const DataCallback& onData, const AbortCallback& shouldAbort) -> int (HTTP 状态码, 失败 -1)
  //       DataCallback    = std::function<bool(const uint8_t* data, size_t len)>
  //       AbortCallback   = std::function<bool(void)>
  freeink::SecureHttpClient http;
  http.setTimeout(60000);        // 慢服务器/大文件给足 60s
  http.setInsecure();            // 项目当前用 setInsecure; 生产应改为校验证书 (防中间人劫持固件)
  if (!http.begin(ctx->url.c_str())) {
    ESP_LOGE(TAG, "https begin failed: %s", ctx->url.c_str());
    esp_ota_end(ota_handle);     // 释放句柄 (校验会失败, 但资源回收); otadata 不变
    return ESP_ERR_INVALID_ARG;
  }

  const int status = http.GET(
    [&](const uint8_t* data, size_t len) {
      // 作用: 收到一块响应体 -> 追加写入 ota 槽
      // 签名: esp_ota_write(esp_ota_handle_t handle, const void* data, size_t size) -> esp_err_t
      // 入参: ota_handle=本次 begin 句柄; data=本块指针; len=本块字节数
      //       (len<=2KB, 由 SecureHttpClient 的 READ_CHUNK=2048 决定, 该缓冲在栈上)
      // 返回: ESP_OK 成功; ESP_ERR_OTA_VALIDATE_FAILED 等表示失败
      // 运行时示例: data 指向上一次 2KB 窗口, len=2048, 累计 written 涨到 5381744
      esp_err_t e = esp_ota_write(ota_handle, data, len);
      if (e != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(e));
        return false;            // 返回 false -> SecureHttpClient 中止传输
      }
      ctx->written += len;
      // 作用: 防止固件超过槽容量把相邻分区写穿 (写穿会破坏 otadata/其它槽)
      // 入参: ctx->written 已写字节; update_part->size 槽容量 (示例 0x640000=6.25MB)
      if (ctx->written > update_part->size) {
        ESP_LOGE(TAG, "firmware %u exceeds slot %u", (unsigned)ctx->written, (unsigned)update_part->size);
        return false;
      }
      return true;
    },
    [&]() { return ctx->cancel; }  // 作用: 中止回调, 返回 true 则 SecureHttpClient 停止传输
  );

  // GET 非 200/206 -> 下载失败, 收尾但不设 otadata (下次启动仍回旧槽)
  if (status != 200 && status != 206) {
    ESP_LOGE(TAG, "download failed with http status %d", status);
    esp_ota_end(ota_handle);      // 收尾 (校验失败, 释放句柄); otadata 不动
    return ESP_FAIL;
  }

  // 作用: 收尾并校验整包镜像 (计算 hash / 若开启签名则验签)
  // 签名: esp_ota_end(esp_ota_handle_t handle) -> esp_err_t
  // 入参: ota_handle=本次写入句柄
  // 返回: ESP_OK 校验通过; ESP_ERR_OTA_VALIDATE_FAILED 镜像损坏/签名不符
  err = esp_ota_end(ota_handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_ota_end validate failed: %s", esp_err_to_name(err));
    return err;                   // 不动 otadata, 回滚安全
  }

  // 作用: 把 otadata 标记为「下次启动用本槽」
  // 签名: esp_ota_set_boot_partition(const esp_partition_t* partition) -> esp_err_t
  // 入参: update_part=刚写好且校验通过的槽
  // 返回: ESP_OK 成功
  err = esp_ota_set_boot_partition(update_part);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "set_boot_partition failed: %s", esp_err_to_name(err));
    return err;
  }
  ESP_LOGI(TAG, "ota image written %u bytes; will boot %s after restart",
           (unsigned)ctx->written, update_part->label);

  // 作用: 重启, bootloader 读 otadata -> 起新槽 (CPU 直接从 flash 取指执行 XIP)
  // 签名: esp_restart(void) -> 不返回
  esp_restart();
  return ESP_OK;                  // 不会执行到这里
}

/*
 * 【作用】pthread worker: 在 pthread 上下文跑升级 (狼SSL 必须如此, 见上)。
 * 【入参】arg — OtaCtx* (由 pthread_create 传入, 本函数接管所有权)。
 * 【返回值】nullptr (线程退出)。
 */
static void* OtaExample_worker(void* arg) {
  std::unique_ptr<OtaCtx> ctx(reinterpret_cast<OtaCtx*>(arg));

  ctx->result = OtaExample_performUpdate(ctx.get());
  ctx->done = true;

  // —— 栈探针 (与项目同款): 打印峰值已用, 确认 16KB 够 ——
  UBaseType_t freeWords = uxTaskGetStackHighWaterMark(NULL);
  uint32_t freeBytes = freeWords * sizeof(StackType_t);
  ESP_LOGI(TAG, "worker stack: total=%uKB free(min)=%uKB used(peak)=%uKB",
           (unsigned)(16), (unsigned)(freeBytes / 1024),
           (unsigned)((16 * 1024 - freeBytes) / 1024));

  return nullptr;
}

/*
 * 【作用】对外入口: 起一个 detached pthread 跑升级 (下载必须在 pthread 上下文)。
 * 【入参】url — 固件 .bin 的完整 https 地址 (如 "https://host/firmware.bin")。
 * 【返回值】true=线程已起; false=失败 (如内存不足 pthread_create 返回非 0)。
 */
static bool OtaExample_start(const char* url) {
  OtaCtx* ctx = new OtaCtx();
  ctx->url = url;

  pthread_t tid;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);  // detached: 退出自动回收
  pthread_attr_setstacksize(&attr, 16 * 1024);                  // 16KB: 含 2KB 栈缓冲 + 狼SSL 帧, 实测峰值 ~5KB 富余

  // 作用: 创建并启动升级线程
  // 签名: pthread_create(pthread_t* tid, const pthread_attr_t* attr, void*(*fn)(void*), void* arg) -> int
  // 入参: &tid=线程句柄; &attr=含 detached+16KB 栈; OtaExample_worker=入口; ctx=参数
  // 返回: 0 成功; 非 0 (如 rc=12 ENOMEM) 表示栈分配失败
  const int rc = pthread_create(&tid, &attr, OtaExample_worker, ctx);
  if (rc != 0) {
    ESP_LOGE(TAG, "pthread_create failed rc=%d", rc);
    delete ctx;
    return false;
  }
  return true;
}

/*
 * 【作用】新版固件「首次成功启动」后调用一次, 确认本槽有效、取消回滚保护。
 *        若不调用且本槽连续崩溃, bootloader 会自动回滚到旧槽 (防变砖机制)。
 * 【入参】无。
 * 【返回值】无 (esp_err_t 仅打日志)。
 * 调用时机: setup()/app_main 初始化成功 (如 WiFi 起得来、关键外设 OK) 后调用一次。
 */
static void OtaExample_confirmRunningSlotValid(void) {
  // 签名: esp_ota_mark_app_valid_cancel_rollback(void) -> esp_err_t
  esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "mark valid failed: %s", esp_err_to_name(err));
  }
}

/*
 * =============================================================================
 *  用法示例 (伪代码, 不要直接编进固件):
 *
 *  // 1) 收到「检查更新」指令时, 起升级 (在 loopTask / 其它上下文调用均可,
 *  //    因为 OtaExample_start 内部自己起了 pthread):
 *  OtaExample_start("https://read.ai-calendar.cn/firmware/e39p1.bin");
 *
 *  // 2) 新版固件在自己的 setup() 末尾、初始化成功后调用一次:
 *  OtaExample_confirmRunningSlotValid();
 *
 *  // 3) 若想支持「UI 取消」, 在循环里 (需访问 ctx) 置 ctx->cancel=true 即可;
 *     本示例为简洁未把 ctx 暴露给外部, 实际可存入类静态指针 (参考项目 sActiveDl_ 手法)。
 * =============================================================================
 */
