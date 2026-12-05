// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   TaskWorker.h  → TaskWorker 类声明: instance()/begin()/submit() 及静态成员声明。
//   <pthread.h>   → pthread_t / pthread_attr_t / pthread_attr_init / pthread_attr_setdetachstate /
//                   pthread_attr_setstacksize / pthread_create / pthread_attr_destroy /
//                   pthread_mutex_t / pthread_mutex_lock / pthread_mutex_unlock /
//                   pthread_cond_t / pthread_cond_wait / pthread_cond_signal: 常驻线程与队列同步原语。
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <freertos/FreeRTOS.h> → 必须先于 task.h: 定义 UBaseType_t / portDONT_DISCARD 等类型与宏;
//                          task.h 开头用 `#ifndef INC_FREERTOS_H #error` 强制要求 FreeRTOS.h 先被包含,
//                          否则整片 "UBaseType_t 未声明" 级联报错。
//   <freertos/task.h>     → uxTaskGetStackHighWaterMark(nullptr): 测算 pthread 底层 FreeRTOS 任务栈高水位。
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "network/TaskWorker.h"
#include <Logging.h>        // LOG_INF/LOG_ERR：栈高水位与错误日志
#include <pthread.h>

// ── 静态成员定义(BSS 零初始化) ───────────────────────────────────────────────
std::array<std::function<void()>, TaskWorker::kQueueDepth> TaskWorker::s_queue_{};
size_t TaskWorker::s_head_   = 0;
size_t TaskWorker::s_tail_   = 0;
size_t TaskWorker::s_count_  = 0;
pthread_mutex_t TaskWorker::s_mtx_  = PTHREAD_MUTEX_INITIALIZER;  // 静态初始化互斥锁
pthread_cond_t  TaskWorker::s_cond_ = PTHREAD_COND_INITIALIZER;  // 静态初始化条件变量
pthread_t TaskWorker::s_tid_        = 0;
bool     TaskWorker::s_started_     = false;

// 【作用】取单例: 函数内 static, 保证进程唯一、线程安全(C++11 起 static 局部初始化加锁)。
// 【入参】无。【返回值】TaskWorker& 单例引用。
TaskWorker& TaskWorker::instance() {
  static TaskWorker inst;
  return inst;
}

// 【作用】懒建常驻线程(由 submit() 首次调用触发, 不再在 setup() 开机预分配)。
//        pthread_attr_setstacksize(kStackSize=8KB) 分配栈, 之后所有网络任务复用此线程。
//        懒建失败(pthread_create 返回非0, 典型 rc=12 ENOMEM 堆碎片)由 submit() 兜底退化(调用方线程直跑)。
// 【入参】无。【返回值】true=已起或已存在; false=创建失败。
bool TaskWorker::begin() {
  if (s_started_) return true;  // 幂等: 已起则直接返回
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);  // detached: 结束自动回收(常驻线程不结束)
  pthread_attr_setstacksize(&attr, kStackSize);                // 8KB 栈, 由 TaskWorker.h 的 kStackSize 决定
  const int rc = pthread_create(&s_tid_, &attr, taskEntry, nullptr);
  pthread_attr_destroy(&attr);
  if (rc != 0) return false;
  s_started_ = true;
  return true;
}

// 【作用】提交任务到队列。首次提交时持锁懒建线程(分配 8KB 栈 + 起 pthread), 之后加锁 push + 唤醒。
//        队列满直接返回 false(不阻塞调用方)。
// 【入参】fn — 任务闭包(值语义, 内部移动进队列)。
// 【返回值】true=已入队(或懒建失败已退化直跑); false=队列满。
bool TaskWorker::submit(std::function<void()> fn) {
  pthread_mutex_lock(&s_mtx_);
  // 【2026-10-27 按需懒建】首帧 submit 才真正分配 8KB 栈 + 起线程(不再在 setup() 开机预分配)。
  // s_mtx_ 已持有 → 天然串行化首次创建, 消除多线程并发首调的竞态。
  if (!s_started_) {
    if (!begin()) {                                  // 堆碎片导致 pthread_create 失败(rc=12)的兜底
      pthread_mutex_unlock(&s_mtx_);
      LOG_ERR("TW", "TaskWorker lazy begin failed; run job inline (degraded)");
      fn();                                          // 退化: 调用方线程直跑, 保证任务不丢(可能短暂阻塞 UI)
      return true;
    }
  }
  if (s_count_ >= static_cast<size_t>(kQueueDepth)) {  // 队列满 → 拒绝, 调用方兜底
    pthread_mutex_unlock(&s_mtx_);
    return false;
  }
  s_queue_[s_tail_] = std::move(fn);               // 移动进队列(调用方侧 fn 析构)
  s_tail_ = (s_tail_ + 1) % static_cast<size_t>(kQueueDepth);
  ++s_count_;
  pthread_cond_signal(&s_cond_);                  // 唤醒线程取任务
  pthread_mutex_unlock(&s_mtx_);
  return true;
}

// 【作用】线程主循环: 无任务则 pthread_cond_wait 挂起(0 CPU), 有任务则取出来执行。
//        job 在 pthread 上下文运行, 可安全跑 TLS/HTTPS(wolfSSL 依赖 pthread-local-storage)。
//        job 出作用域析构 → 释放闭包捕获的参数(如 shared_ptr 副本计数 -1)。
// 【入参】arg — 未用(传 nullptr)。【返回值】nullptr(常驻, 不返回)。
void* TaskWorker::taskEntry(void* /*arg*/) {
  for (;;) {
    std::function<void()> job;
    pthread_mutex_lock(&s_mtx_);
    while (s_count_ == 0) pthread_cond_wait(&s_cond_, &s_mtx_);  // 队列空 → 挂起, 被 signal 唤醒
    job = std::move(s_queue_[s_head_]);                         // 取出任务(移出队列槽)
    s_queue_[s_head_] = std::function<void()>();                // 复位槽位, 释放原闭包
    s_head_ = (s_head_ + 1) % static_cast<size_t>(kQueueDepth);
    --s_count_;
    pthread_mutex_unlock(&s_mtx_);
    if (job) job();  // 在 pthread 上下文执行(可安全跑 TLS/HTTPS)

    // [2026-08-27 内存优化] 每 60s 打印一次 TaskWorker pthread 栈高水位, 指导后续缩栈。
    {
      static unsigned long lastHwmMs = 0;
      const unsigned long now = millis();
      if (now - lastHwmMs >= 60000) {
        lastHwmMs = now;
        LOG_INF("TW", "TaskWorker pthread stack HWM = %u bytes (configured = %u)",
                (unsigned)uxTaskGetStackHighWaterMark(nullptr), (unsigned)kStackSize);
      }
    }
  }
  return nullptr;
}
