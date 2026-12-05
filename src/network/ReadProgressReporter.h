#pragma once

#include <string>

// [2026-09-24] 阅读进度上报节流周期(以"阅读次数"计): 每 READ_PROGRESS_CYCLE 次阅读触发一次 setBookProgress,
//   周期内仅首次(第 1 / 1+CYCLE / 1+2*CYCLE ... 次)才连网上报, 其余仅推进 NVS 计数。
//   计数按"每本书"独立(key = "rc_" + 图书内容特征码), 故新书有自己独立的周期(第 1 读即上报),
//   不会因全局计数而永远对不上上报边界(用户明确否决全局计数)。
//   周期值定义为宏, 可经 -DREAD_PROGRESS_CYCLE=N 在 platformio.ini / 构建命令全局覆盖(默认 5)。
//   [2026-10-26 闸门] SETTINGS.uploadBookProgress(默认 0=关闭): 关闭时提交点判定恒为"非提交"——
//     不连网/不阻塞/不弹 toast, 但 NVS 计数与时长缓存照常推进; 重新开启后下个 %5==0 提交点一并 flush。
#ifndef READ_PROGRESS_CYCLE
#define READ_PROGRESS_CYCLE 5
#endif

// 【作用】阅读时长上报：打开一本书开始阅读时记起点(startReadingTimer)，退出阅读界面时
//   关闭计时器并按"当前书目录内是否存在 bookId_<id> 标记文件(或父文件夹名是否纯数字)"决定
//   是否连网调用 ReaderApi::setBookProgress(deviceId, time, pages, totalPage, book_id, book_name)
//   上报阅读分钟数 + 已读/总页数 + 书名。
//   - book_id 来源(2026-09-23 改): 统一用图书"内容特征码"(FeatureCode::computeFileFeatureCode), 见 ReadProgressReporter.cpp。
//   - book_name 来源(2026-09-24 新增): 由各阅读器在退出时经 stopAndReportReadingProgress / Blocking 的 bookName
//     入参透传(epub->getTitle()/pdf->getTitle()/txt->getTitle()/xtc->getTitle()), 最终拼进 setBookProgress 的 &bookName= 查询参数。
//   - 上报闸门(2026-09-23 改): 仅当"图书内容特征码非空"才启动 Wi-Fi 并上报(特征码为空=文件缺失/读不到字节, 跳过);
//     不再用"纯数字"判定(旧逻辑已移除)。
//   - 节流(2026-09-24 新增): 阅读次数存 NVS, 每 5 次阅读为一周期, 仅周期内首次阅读(计数%5==0)才连网上报,
//     其余 4 次仅推进计数不连网。计数跨静默重启/断电有效(NVS 持久), 避免内存计数器归零使节流失效。
//   - time: 阅读分钟数(向上取整, 不足 1 分钟按 1 分钟计)。[2026-09-24] 该值 = "各非提交周期的待提交分钟缓存
//     + 本次会话分钟"之和: 每个阅读会话结束先把本次分钟累加进该书 NVS 缓存(key "rt_<特征码>"), 仅当该读为
//     周期内首次(提交点)才把"缓存+本次"一并提交并清零缓存; 每本书独立缓存, 跨静默重启/断电不丢。
//   - pages: 该书已阅读页数(>=1, 来自阅读器当前页, 0-based 索引 +1)。
//   - totalPage: 该书总页数(来自阅读器 totalPages / getPageCount / estimatedTotalPages)。
//   - deviceId: ReaderApi::getDeviceId(DeviceUtils::getSerialNumber())。
//   网络上报在 detached pthread(16KB 栈)内执行: HttpDownloader 的 TLS 用 pthread-local-storage,
//   禁止在 raw-FreeRTOS 任务里直连(否则 LoadProhibited), 故放 pthread worker。
namespace ReadProgressReporter {

// 【作用】记录当前书的文件路径(供退出时提取父文件夹名)。由 ReaderActivity 在分派到具体阅读器前调用。
void setBookPath(const std::string& path);

// 【作用】标记阅读开始时刻(millis())。全局单例, 同一时刻只有一个阅读会话。
void startReadingTimer();

// 【作用】阅读退出时调用(异步, 不阻塞退出路径): 关闭计时器, 计算分钟 + 特征码(book_id),
//   再按"5 周期节流"判定本读是否上报——仅当 NVS 阅读计数%5==0(周期内首次阅读)才后台连网上报,
//   否则仅推进计数不连网。pages/totalPage 由阅读器在退出时按其当前页 / 总页数传入(已读页数=当前页 0-based +1)。
//   计时器未运行 / 特征码为空 → 直接返回, 不连网。
// 【入参】pages —— 该书已阅读页数(>=1); totalPage —— 该书总页数(>=1);
//         bookName —— 书名(来自阅读器 getTitle(), EPUB/PDF/TXT/XTC 通用), 透传给 setBookProgress 的 book_name。
void stopAndReportReadingProgress(int pages, int totalPage, const std::string& bookName);

// 【作用】peek: 仅判断"本次退出是否会发起上报", 不消费计时器/不推进计数。供 EPUB 在阻塞上报【之前】决定
//   是否先弹"正在跳转"toast。判定 = 计时器在跑 + 特征码非空 + 周期内首次(NVS 计数%5==0, 即本读为 5 周期内首次)。
// 【入参】pages —— 该书已阅读页数(>=1); totalPage —— 该书总页数(>=1)。
// 【返回值】true=会发起上报(计时器在跑 + 特征码非空 + 周期内首次); false=不会(计时器未跑 / 特征码为空 / 周期内非首次)。
bool shouldReportReadingProgress(int pages, int totalPage);

// 【作用】stopAndReportReadingProgress 的**同步**版, 供 EPUB 退出流程使用:
//   先把 setBookProgress 提交到常驻 TaskWorker pthread(满足 TLS 必须 pthread 上下文约束),
//   然后**阻塞主循环**等到上传结果返回(成功或失败)才返回。返回前会周期喂 TWDT(防 5s panic)
//   并 delay 让出 CPU 给上传线程。
//   语义与异步版一致: 计时器未运行 / 特征码为空 / 周期内非首次 / TaskWorker 队列满 → 不连网, 返回 false。
//   仅在"确实发起过一次上报(无论成功失败)"时返回 true, 调用方据此决定要不要走
//   "toast + 静默重启恢复上一界面"路径。注意: 上传实际跑在 TaskWorker 线程, 本函数只负责在主循环侧等待。
// 【入参】pages —— 该书已阅读页数(>=1); totalPage —— 该书总页数(>=1);
//         bookName —— 书名(来自阅读器 getTitle(), EPUB/PDF/TXT/XTC 通用), 透传给 setBookProgress 的 book_name。
// 【返回值】true=已发起并等待完一次上报(成功或失败); false=无需上报(计时器未跑/非数字目录/队列满)。
bool stopAndReportReadingProgressBlocking(int pages, int totalPage, const std::string& bookName);

// 【作用】仅推进 NVS 阅读计数、不连网: 供 EPUB 退出时"本读周期内非首次 / 特征码无效"的正常退出分支调用。
//   若不上报也不推进计数, 5 周期会永远卡在 skip 态, 后续阅读再也不会触发上报。
//   仅当计时器在跑(确为一次阅读会话)时才推进; 计时器未跑(本就没在读书)则不动。
// 【入参】无。【返回值】无。
void consumeReadSlotIfActive();

}  // namespace ReadProgressReporter
