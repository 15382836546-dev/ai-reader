#pragma once

#include <pthread.h>   // pthread_t / pthread_attr_* / pthread_mutex_* / pthread_cond_*：常驻后台线程本体
#include <functional>  // std::function：submit 的任务闭包载体(捕获值, 不在线程内分配大块)
#include <array>       // std::array：静态环形队列(编译期定长, 不进堆)

// 【作用】常驻单例后台线程, 统一承载所有"必须跑在 pthread 上下文"的网络/阻塞任务
//        (Wi-Fi 连接 / Wi-Fi 扫描 / 云端列表拉取 / 云端下载 / 阅读进度上报 ...)。
//
// 【设计动机】原 5 处网络操作各自"用时 pthread_create + 现分 16KB 栈"。Wi-Fi 跑过之后堆被
//        碎片切成 largest<16KB, 再 pthread_create 就 rc=12(ENOMEM) 起不来(见 2026-08 下载失败日志)。
//        本类懒建常驻 pthread(当前 kStackSize=8KB): 首次 submit() 时才分配 8KB 栈并起线程, 之后所有任务改为
//        submit(闭包), 由该线程顺序执行, 彻底绕开"运行时从堆分大栈"的碎片瓶颈。不在 setup() 开机预分配。
//
// 【关键约束 · 项目铁律】
//    • 必须是 pthread(绝不用 xTaskCreate): HTTPS/wolfSSL 依赖 pthread-local-storage,
//      进 raw-FreeRTOS 任务会 LoadProhibited(见项目铁律)。
//    • 栈在首次 submit() 时才用 pthread_attr_setstacksize 分配(沿用现有已验证写法), 不在 setup() 开机预分配;
//      懒建失败(pthread_create 返回 rc=12 ENOMEM 堆碎片)时 submit() 退化到调用方线程直跑任务, 不丢任务。
//      不依赖 pthread_attr_setstack(ESP-IDF 上行为不稳)。
//    • 空闲时 pthread_cond_wait 挂起 ≈ 0 CPU; 有任务时 pthread_cond_signal 唤醒执行。
//    • 队列满(submit 返回 false)时由调用方自行兜底(退回同步执行/丢弃), 本类不阻塞提交方。
class TaskWorker {
public:
  static constexpr size_t kStackSize  = 8 * 1024;  // 常驻线程栈(与旧 worker 一致)
  static constexpr int    kQueueDepth = 8;          // 待执行任务环形队列容量(8 个并发提交足够)

  // 【作用】取单例(进程内唯一后台线程)。
  static TaskWorker& instance();

  // 【作用】首次 submit() 时懒调用: 用 kStackSize(当前 8KB) 栈起常驻 detached pthread, 线程 pthread_cond_wait 挂起, 0 CPU 空闲。
  //        幂等: 已起则直接返回 true(深睡 resume 后 s_started_ 复位, 首帧 submit 会重建)。
  // 【返回值】true=线程已起/已存在; false=启动失败(极罕见)。
  bool begin();

  // 【作用】提交一个任务。fn 在【调用方栈】上构造(捕获所需参数并按值拷贝, 不在线程内部分配大块),
  //        加锁 push 进静态环形队列 + pthread_cond_signal 唤醒线程; 线程醒来后执行 fn()。
  // 【入参】fn — void(void) 可调用对象(λ / std::bind / 函数指针); 通常封装"原 worker + 其参数"。
  // 【返回值】true=已入队; false=队列满(调用方需自行兜底)。
  bool submit(std::function<void()> fn);

private:
  TaskWorker() = default;
  TaskWorker(const TaskWorker&) = delete;
  TaskWorker& operator=(const TaskWorker&) = delete;

  // 【作用】线程入口: 循环 pthread_cond_wait(挂起) → 取任务 → 执行 → 回到等待。
  static void* taskEntry(void* arg);

  static std::array<std::function<void()>, kQueueDepth> s_queue_;  // 静态环形队列(任务闭包)
  static size_t s_head_;    // 出队索引
  static size_t s_tail_;    // 入队索引
  static size_t s_count_;   // 当前队列长度
  static pthread_mutex_t s_mtx_;   // 保护队列的互斥锁
  static pthread_cond_t  s_cond_;  // 挂起/唤醒条件变量(比 sem_t 在 ESP-IDF 上更稳)
  static pthread_t s_tid_;         // 常驻线程句柄
  static bool s_started_;          // begin() 幂等标志
};
