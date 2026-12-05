#include "ReadProgressReporter.h"

#include <WiFi.h>   // WiFi.mode(WIFI_OFF): 上报完归还低功耗(关射频)
#include <ctime>    // time(nullptr): 当前 Unix 秒, 作为 data 字段
#include <pthread.h>  // pthread 相关类型保留(worker 本体在 pthread 上下文运行); 启动统一改走 TaskWorker
#include "network/TaskWorker.h"  // TaskWorker::instance().submit()：常驻后台线程, 承接所有 pthread 网络任务
#include <string>
#include <atomic>   // std::atomic<bool>: 跨线程(主循环 <=> TaskWorker 线程)同步"上传完成"标志

#include <Logging.h>  // LOG_DBG / LOG_ERR(printf 宏, 需 const char*)

#include "HalStorage.h"       // Storage(=HalStorage::getInstance) / HalFile: 枚举书籍目录找 bookId_<id> 标记
#include "ReaderApi.h"        // ReaderApi::getDeviceId / setBookProgress
#include "WifiReconnect.h"     // connectSavedWifiBlocking: 用已存凭据阻塞连网(可安全用于 pthread worker)
#include "util/DeviceUtils.h"  // DeviceUtils::getSerialNumber(): 设备序列号, 作 getDeviceId 入参
#include "util/FeatureCode.h"   // FeatureCode::computeFileFeatureCode(): 图书内容特征码, 作 setBookProgress 的 book_id(epub/txt/pdf 通用)
#include "util/TaskWatchdog.h" // resetTaskWatchdogIfSubscribed(): 阻塞等待期间喂 loopTask 的 TWDT, 防 5s panic(未订阅时静默 no-op)
#include "NvsStore.h"           // NvsStore::instance().getReadCountForBook()/setReadCountForBook(): per-book 阅读次数节流计数器(NVS 持久)
#include "CrossPointSettings.h"  // SETTINGS.uploadBookProgress: 阅读进度上传开关(2026-10-26, 默认 0=关闭; 闸门见三处提交点判定)

namespace ReadProgressReporter {

// ---- 全局会话状态(同一时刻只有一个阅读会话, 单例足够) ----
static std::string g_bookPath;        // 当前书文件路径
static unsigned long g_readStartMs = 0;  // 阅读起点(millis)
static bool g_timerRunning = false;    // 计时器是否在跑(防重复 stop / 漏 start)

// [2026-09-23 EPUB 同步上报] 同步版等待用的跨线程标志 / 超时:
//   g_uploadDone: TaskWorker 线程跑完 uploadWorker 后置 true, 主循环阻塞等待读它(atomic 保证跨线程可见)。
//   kBlockingUploadTimeoutMs: 主循环最长阻塞时长(connectSavedWifiBlocking 20s 上限 + TLS 握手余量)。
static constexpr unsigned long kBlockingUploadTimeoutMs = 30000;
static std::atomic<bool> g_uploadDone{false};

void setBookPath(const std::string& path) { g_bookPath = path; }

// 【作用】取当前书的"内容特征码"(作 per-book 计数的 key); 来自 FeatureCode::computeFileFeatureCode(g_bookPath)。
//   空串 = 文件缺失/读不到字节(无法标识本书, 无可跟踪的 per-book 计数)。
// 【入参】无。【返回值】std::string —— 8 位 hex 特征码; 失败为空串。
static std::string currentBookFeatureCode() {
  return FeatureCode::computeFileFeatureCode(g_bookPath);
}

void startReadingTimer() {
  g_readStartMs = millis();
  g_timerRunning = true;
  LOG_DBG("READPRG", "timer started, path=%s", g_bookPath.c_str());
}

// 传入 worker 的参数(值拷贝, worker 不引用全局状态)。
struct UploadArgs {
  std::string bookId;  // 图书内容特征码(8 位 hex, epub/txt/pdf/xtc 通用), 作 setBookProgress 的 book_id
  int minutes;         // 阅读分钟(>=1)
  int pages;           // 已阅读页数(>=1)
  int totalPage;       // 总页数(>=1)
  std::string bookName; // 书名(来自阅读器 getTitle(), EPUB/PDF/TXT/XTC 通用), 作 setBookProgress 的 book_name
};

// 【作用】detached pthread worker: 连网 → 取 deviceId → 组装 time/pages/totalPage → 调 setBookProgress → 关射频。
//   必须在 pthread(非 raw-FreeRTOS 任务)内跑: HttpDownloader 的 TLS 用到 pthread-local-storage,
//   在 raw-FreeRTOS 任务里直连会 LoadProhibited(见项目铁律)。
// 【入参】arg —— new 出来的 UploadArgs*(worker 负责 delete)。
// 【返回值】nullptr(无意义; detached 自动回收)。
static void* uploadWorker(void* arg) {
  std::unique_ptr<UploadArgs> a(static_cast<UploadArgs*>(arg));

  // 1) 启动 Wi-Fi(用已存凭据阻塞连网)。失败则跳过上报(并关射频归还低功耗)。
  if (!connectSavedWifiBlocking("READPRG", 20000)) {
    LOG_ERR("READPRG", "wifi connect failed, skip upload");
    WiFi.mode(WIFI_OFF);
    return nullptr;
  }

  // 2) 取 deviceId(设备未绑定 → 空串或 "-1", 跳过上报)。
  const std::string deviceId = ReaderApi::getDeviceId(DeviceUtils::getSerialNumber());
  if (deviceId.empty() || deviceId == "-1") {
    LOG_ERR("READPRG", "deviceId unavailable, skip upload");
    WiFi.mode(WIFI_OFF);
    return nullptr;
  }

  // 3) 组装参数并上报: time=阅读分钟(>=1), pages=已读页数, totalPage=总页数, book_name=书名。
  const std::string timeStr = std::to_string(a->minutes);
  const std::string pagesStr = std::to_string(a->pages);
  const std::string totalPageStr = std::to_string(a->totalPage);
  LOG_DBG("READPRG", "setBookProgress device=%s book=%s name=%s time=%s pages=%d/%d",
          deviceId.c_str(), a->bookId.c_str(), a->bookName.c_str(), timeStr.c_str(), a->pages, a->totalPage);
  ReaderApi::setBookProgress(deviceId, timeStr, pagesStr, totalPageStr, a->bookId, a->bookName);

  // 4) 上报完关射频, 归还低功耗(进入阅读界面时射频本就关)。
  WiFi.mode(WIFI_OFF);
  return nullptr;
}

// 【作用】构造上报参数; 无法计算特征码(文件缺失/读不到字节)时返回 nullptr。
//   把"算分钟 + 算 book_id(内容特征码) + 空值闸门"从两个退出分支抽出,
//   供异步 stopAndReportReadingProgress / 同步 stopAndReportReadingProgressBlocking / peek 版
//   shouldReportReadingProgress 共用, 避免重复逻辑。
//   book_id 现统一用 FeatureCode::computeFileFeatureCode(g_bookPath) 算出的内容特征码(8 位 hex),
//   不依赖文件名/路径, 同内容必同码; 与 PhonePush 删除云端记录用的 bookId_<id> 标记文件解耦(后者保留不动)。
//   【注意】本函数**不**改 g_timerRunning: 计时器的消费(置 false)由三个公开函数各自负责,
//   以便 shouldReportReadingProgress 仅做 peek(不消费), 实际要上报时再消费。
//   调用方须先确认 g_timerRunning==true(本函数假设计时已在跑, g_readStartMs 有效)。
// 【入参】pages —— 已读页数(>=1); totalPage —— 总页数(>=1)。
// 【返回值】unique_ptr<UploadArgs> —— 需上报时返回填充好的参数(调用方接管 delete); 否则 nullptr。

// 【作用】计算"本次会话"阅读分钟(向上取整, 不足 1 分钟按 1), 供 buildUploadArgs / consumeReadSlotIfActive 共用。
//   依赖 g_timerRunning==true(调用方保证 g_readStartMs 有效); unsigned 相减在 millis() 回绕时仍得正确正差。
// 【入参】无。【返回值】int —— 本次会话阅读分钟(>=1)。
static int computeSessionMinutes() {
  const unsigned long elapsedMs = millis() - g_readStartMs;
  int minutes = static_cast<int>((elapsedMs + 59999) / 60000);
  if (minutes < 1) minutes = 1;
  return minutes;
}

static std::unique_ptr<UploadArgs> buildUploadArgs(int pages, int totalPage) {
  // 计算本次会话阅读分钟(向上取整到分钟, 不足 1 按 1): 逻辑抽到 computeSessionMinutes() 共用。
  const int minutes = computeSessionMinutes();

  // [2026-09-23] book_id 改用图书"内容特征码": 对当前书文件(g_bookPath)取前 1KB + 文件大小算 8 位 hex CRC。
  //   云端书/本地书统一用特征码, 不再依赖 bookId_<id> 标记(删除云端记录仍走该标记, 见 PhonePushActivity)。
  //   例: /sd/books/abc.epub → bookId = "9e3a7c11"(示意, 实际随内容变)。
  const std::string bookId = FeatureCode::computeFileFeatureCode(g_bookPath);
  if (bookId.empty()) {
    // 特征码为空 = 文件缺失/读不到字节, 无法标识本书, 跳过上报(不连网、不浪费电量)。
    LOG_DBG("READPRG", "feature code empty (file missing/empty?), skip upload: %s", g_bookPath.c_str());
    return nullptr;
  }

  LOG_DBG("READPRG", "buildArgs: path=%s bookId=%s minutes=%d",
          g_bookPath.c_str(), bookId.c_str(), minutes);

  return std::unique_ptr<UploadArgs>(new UploadArgs{bookId, minutes, pages, totalPage});
}

// 【作用】消费一次"阅读次数"槽位(每本书独立, NVS 持久化, 跨静默重启/断电有效): 读出该书当前计数 c,
//   判断本读是否触发上报(c % READ_PROGRESS_CYCLE == 0 => 本读为该书周期内的首次, 触发; 否则跳过),
//   再把 c+1 写回 NVS。调用方须先确认 g_timerRunning==true 且 bookId 非空(本函数不重复校验,
//   仅在确有阅读会话时调用, 避免把"没在读书/特征码无效"也计成一次阅读)。
//   整型语义: 阅读计数从 0 起; 第 (c+1) 次阅读触发 iff (c+1)%CYCLE==1 iff c%CYCLE==0。
//   故某书 readCount==0/CYCLE/2*CYCLE/... 时本读触发; 每本书独立计数, 新书第 1 读即上报(用户要求)。
// 【入参】bookId —— 图书内容特征码(8 位 hex), 作 per-book 计数的 key。
// 【返回值】bool —— true=本读应触发 setBookProgress(该书周期内首次); false=周期内非首次, 跳过上报(计数已推进)。
static bool consumeReadSlot(const std::string& bookId) {
  const int c = NvsStore::instance().getReadCountForBook(bookId);
  NvsStore::instance().setReadCountForBook(bookId, c + 1);
  return (c % READ_PROGRESS_CYCLE == 0);
}

// 【作用】结算某书"待提交时间缓存"(NVS key "rt_<特征码>", 存于 crosspt 命名空间=Flash): 读缓存 cached + 本次会话 minutes。
//   —— 缓存"归零"仅限一种情形(用户 2026-09-24 补充明确要求; [2026-10-26 改] 原第②种已随"清除缓存
//      保留图书数据"移除 —— NvsStore::clearAll() 现逐键清除并保留 rc_*/rt_*, rt_ 缓存不再被清缓存抹掉):
//      ① 本函数 report==true(提交点)时: 把累计值作为本次上报 time 返回, 并把该书缓存置 0(setReadTimeForBook(bookId,0));
//   —— 其余情形(非提交周期): 仅把缓存累加(minutes)写回 NVS、不连网、返回 -1(调用方据此跳过上传), 缓存保持累加值绝不归零。
//   —— 缓存"关机/重启/静默重启后不清零": NVS 为 Flash 持久, 跨断电与 ESP.restart() 保留(与 rc_ 同策略),
//      使非提交周期的时间在多会话间累积, 等到该提交的那一次一并 flush(用户要求"没提交时 time 累积, 提交时一起提交")。
//   每本书独立(key = "rt_" + 特征码)。
// 【入参】bookId —— 图书内容特征码(8 位 hex); minutes —— 本次会话阅读分钟(>=1, 来自 computeSessionMinutes);
//         report —— 本读是否为周期内首次(consumeReadSlot 返回值): true=提交点, false=仅缓存。
// 【返回值】int —— 提交点返回"缓存+本次"总分钟(>=1, 用作 setBookProgress 的 time); 非提交点返回 -1。
static int settleReadingTime(const std::string& bookId, int minutes, bool report) {
  const int cached = NvsStore::instance().getReadTimeForBook(bookId);
  const int total = cached + minutes;
  if (report) {
    NvsStore::instance().setReadTimeForBook(bookId, 0);  // 提交后清零缓存
    return total;
  }
  NvsStore::instance().setReadTimeForBook(bookId, total);  // 仅缓存累加, 不连网
  return -1;  // 非提交点
}

bool shouldReportReadingProgress(int pages, int totalPage) {
  // 【作用】peek: 仅判断"本次退出是否会发起上报", 不消费计时器/不推进计数(留给 stopAndReportReadingProgressBlocking
  //   / consumeReadSlotIfActive 消费), 供调用方在阻塞上报【之前】决定是否先弹"正在跳转"toast。
  //   判定 = 计时器在跑 + 特征码有效 + 该书周期内首次(per-book NVS 计数 % READ_PROGRESS_CYCLE == 0)。
  // 【入参】pages / totalPage —— 同 stopAndReportReadingProgress。
  // 【返回值】true=会发起上报(计时器在跑 + 特征码有效 + 该书周期内首次); false=不会(计时器未跑 / 特征码为空 / 周期内非首次)。
  if (!g_timerRunning) return false;
  const std::string bookId = currentBookFeatureCode();
  if (bookId.empty()) return false;  // 特征码无效(peek, 不消费计时器)
  // 只读 NVS 计数做预测, 不推进(推进由 stopAndReportReadingProgressBlocking / consumeReadSlotIfActive 负责, 保证恰好一次)
  // [2026-10-26 闸门] 上传开关关闭(SETTINGS.uploadBookProgress==0, 默认)时 peek 恒 false:
  //   EPUB/PDF/TXT 退出不弹"正在跳转" toast、不进入阻塞上报, 直接走 consumeReadSlotIfActive 正常退出分支。
  return SETTINGS.uploadBookProgress != 0 &&
         (NvsStore::instance().getReadCountForBook(bookId) % READ_PROGRESS_CYCLE == 0);
}

void stopAndReportReadingProgress(int pages, int totalPage, const std::string& bookName) {
  // 异步版: 提交到常驻 TaskWorker 后台连网上报(不阻塞退出路径 / 主循环)。
  if (!g_timerRunning) return;     // 计时器未运行 → 不报
  g_timerRunning = false;          // 消费计时器, 防重复上报
  const std::string bookId = currentBookFeatureCode();
  if (bookId.empty()) return;      // 特征码无效: 无有效 per-book key, 不推进计数(也无从上报)
  // [2026-10-26 闸门] 上传开关关闭时强制按"非提交点"处理: 计数/时长缓存照常推进(纯离线),
  //   settleReadingTime 返回 -1 → 不提交 TaskWorker、不开 Wi-Fi。重新开启后下个 %5==0 提交点恢复上报。
  const bool report = consumeReadSlot(bookId) && (SETTINGS.uploadBookProgress != 0);  // 推进该书 NVS 计数; 仅周期内首次(true)才真正上报
  std::unique_ptr<UploadArgs> a = buildUploadArgs(pages, totalPage);
  if (!a) return;  // 无需上报(特征码为空, 计数已推进)
  // [2026-09-24 时间累积] 结算"待提交时间缓存": 非提交点仅累加缓存(返回 -1)不连网;
  //   提交点把"缓存+本次"总分钟写入 a->minutes 一并上报。每本书独立(key=rt_<特征码>)。
  const int submitMinutes = settleReadingTime(bookId, a->minutes, report);
  if (submitMinutes < 0) return;   // 周期内非首次阅读: 时间已累积进缓存, 跳过上报(计数已推进)
  a->minutes = submitMinutes;      // 提交点: 用"缓存+本次"总分钟作为本次上报 time
  a->bookName = bookName;  // 书名(来自阅读器 getTitle(), EPUB/PDF/TXT/XTC 通用)

  // 改[2026-08 TaskWorker]: 不再运行时 pthread_create(堆碎片会导致 rc=12), 改为提交到开机常驻线程;
  //   uploadWorker(void*) 本体不变, 仍负责 delete a; 队列满则丢弃本次上报。
  if (!TaskWorker::instance().submit(std::bind(uploadWorker, a.get()))) {
    LOG_ERR("READPRG", "TaskWorker submit failed, drop upload");
    return;  // a 析构自动 delete
  }
  a.release();  // 提交成功 → 所有权移交 worker(uploadWorker 内 unique_ptr 负责 delete)
}

bool stopAndReportReadingProgressBlocking(int pages, int totalPage, const std::string& bookName) {
  // 同步版(EPUB/TXT/PDF 退出专用): 上报必须等 setBookProgress 返回成功/失败后才继续退出。
  if (!g_timerRunning) return false;  // 计时器未运行 → 不报
  g_timerRunning = false;              // 消费计时器, 防重复上报
  const std::string bookId = currentBookFeatureCode();
  if (bookId.empty()) return false;    // 特征码无效: 无有效 per-book key, 不推进计数
  // [2026-10-26 闸门] 上传开关关闭时强制按"非提交点"处理: 计数/时长缓存照常推进(纯离线),
  //   settleReadingTime 返回 -1 → 返回 false → 调用方走正常退出分支(不阻塞、不开 Wi-Fi、不弹 toast)。
  const bool report = consumeReadSlot(bookId) && (SETTINGS.uploadBookProgress != 0);  // 推进该书 NVS 计数; 仅周期内首次(true)才真正上报
  std::unique_ptr<UploadArgs> a = buildUploadArgs(pages, totalPage);
  if (!a) return false;  // 无需上报(特征码为空) → 调用方走正常退出(计数已推进)
  // [2026-09-24 时间累积] 结算"待提交时间缓存": 非提交点仅累加缓存(返回 -1)不连网;
  //   提交点把"缓存+本次"总分钟写入 a->minutes 一并上报。每本书独立(key=rt_<特征码>)。
  const int submitMinutes = settleReadingTime(bookId, a->minutes, report);
  if (submitMinutes < 0) return false;  // 周期内非首次阅读: 时间已累积进缓存, 跳过上报(计数已推进)
  a->minutes = submitMinutes;           // 提交点: 用"缓存+本次"总分钟作为本次上报 time
  a->bookName = bookName;  // 书名(来自阅读器 getTitle(), EPUB/PDF/TXT/XTC 通用)

  // 提交到常驻 TaskWorker pthread 跑 uploadWorker(满足 HTTPS/wolfSSL 必须 pthread 上下文的约束),
  // 完成后置 g_uploadDone; uploadWorker 内部 unique_ptr 负责 delete raw。
  g_uploadDone.store(false, std::memory_order_relaxed);
  UploadArgs* raw = a.get();
  if (!TaskWorker::instance().submit([raw]() {
        uploadWorker(raw);                                  // 同步连网上报(成功/失败均返回)
        g_uploadDone.store(true, std::memory_order_release); // 通知主循环"已结束"
      })) {
    LOG_ERR("READPRG", "TaskWorker submit failed, drop upload");
    return false;  // a 析构自动 delete
  }
  a.release();  // 所有权移交 worker

  // 阻塞主循环等待结果: 期间喂 TWDT 防 5s panic, 并 delay 让出 CPU 给上传线程推进 Wi-Fi+TLS。
  const unsigned long startMs = millis();
  while (!g_uploadDone.load(std::memory_order_acquire)) {
    resetTaskWatchdogIfSubscribed();  // 仅当前任务(loopTask)已订阅 TWDT 才喂, 未订阅静默 no-op
    delay(50);                         // 让出 CPU, 使 TaskWorker 推进上传
    if (static_cast<unsigned long>(millis()) - startMs > kBlockingUploadTimeoutMs) {
      LOG_ERR("READPRG", "blocking upload wait timed out (path=%s)", g_bookPath.c_str());
      break;  // 超时也当作"已尝试上报"返回 true, 继续走 toast + 静默重启
    }
  }
  LOG_DBG("READPRG", "blocking upload finished (path=%s)", g_bookPath.c_str());
  return true;  // 已发起并等待完一次上报(无论成功/失败)
}

void consumeReadSlotIfActive() {
  // 【作用】仅推进 NVS 计数、不连网: 供 EPUB/TXT/PDF 退出时"本读周期内非首次 / 特征码无效"的正常退出分支调用。
  //   若不上报也不推进计数, 该书 5 周期会永远卡在 skip 态, 后续阅读再也不会触发上报。
  //   仅当计时器在跑(确为一次阅读会话)且特征码有效(可定位到某书)时才推进; 否则不动。
  //   [2026-09-24 时间累积] 即便本分支不连网, 本次会话的阅读分钟也要累加进该书"待提交缓存"(NVS rt_<特征码>),
  //   否则非提交周期的时间会丢失; 下一提交周期由 settleReadingTime 一并 flush。本分支强制按"非提交点"处理(只缓存不提交)。
  // 【入参】无。【返回值】无。
  if (!g_timerRunning) return;
  const std::string bookId = currentBookFeatureCode();
  if (bookId.empty()) return;
  consumeReadSlot(bookId);  // 推进该书计数, 不连网
  // 结算本会话分钟到"待提交缓存": 强制非提交(本分支从不连网), 仅累加缓存、返回 -1。
  const int minutes = computeSessionMinutes();
  settleReadingTime(bookId, minutes, false);  // 非提交点: 仅缓存累加, 不连网
  g_timerRunning = false;  // 消费计时器, 防重复结算本会话
}

}  // namespace ReadProgressReporter
