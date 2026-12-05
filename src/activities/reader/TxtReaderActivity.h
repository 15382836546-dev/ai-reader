#pragma once

#include <Encoding.h>
#include <Txt.h>

#include <atomic>
#include <deque>
#include <mutex>
#include <vector>

#include "CrossPointSettings.h"
#include "activities/Activity.h"
#include "TxtReaderMenuActivity.h"  // onReaderMenuConfirm 的形参用到 TxtReaderMenuActivity::MenuAction(enum class 按值传参需完整类型)

class TxtReaderActivity final : public Activity {
  std::unique_ptr<Txt> txt;

  int currentPage = 0;
  int totalPages = 1;
  int pagesUntilFullRefresh = 0;

  // Streaming text reader - stores file offsets for each page
  // [2026-10-26 优化] 由 std::deque<size_t> 改回 std::vector<size_t>: 原 deque 为规避"reserve(numPages)
  //   一次性分配 32KB 连续块"的 OOM, 但流式构建(buildIndexStreaming)已删除 reserve、改为边建边落盘 SD,
  //   该 OOM 触发条件已不存在; 仅 loadPageIndexCache 回读(~22KB 连续)与懒扩展用得到。
  //   改 vector 后 pageOffsets 为单块连续存储, 不再把紧堆搅成碎片 → 构建后 ensurePrevFrameBuffer() 更易
  //   拿到 52KB 连续块重建 _prevFb, 根除"开书借帧→重建失败→静默重启(正在跳转+重开+重刷)"。
  //   访问(.empty/.clear/.push_back/.back/.size/operator[]/range-for)与 deque 兼容, index.bin 格式不变。
  std::vector<size_t> pageOffsets;  // 每页起点文件偏移(连续存储: 少碎片 → 利于 _prevFb 重建, 免开书重启)
  // [2026-11-05 并发修复·"两页内容一样"真根因] 索引互斥锁:
  //   ensurePageBuilt 会被两个任务【并发】调用 —— loopTask 按键翻页预建 currentPage+1(:478/:499/:522)
  //   与 render 任务尾部预取 doPrefetchNextPage(:1700)/恢复页续建(:1572)。二者同时进入扩索引 while
  //   循环: 都从 lastIndexOffset() 读到同一起点、各自 loadPageAtOffset 排版同一页、各自 indexAppend
  //   追加同一条"下一页起点" → ①裸 push_back 同一 vector 是数据竞争(UB); ②产生重复页起点
  //   (相邻两页 offset 相同 → 页号变了内容不变, 实测 log p35=p36=9665、p41=p42=11162)。
  //   recursive: 构建链内部交叉调用(ensurePageBuilt→builtIndexPages/lastIndexOffset/indexAppend/
  //   savePageIndexCache→flushIndexAppend)属同线程重入, 递归锁不死锁; mutable: const 读入口
  //   (builtIndexPages/isPageIndexReady/savePageIndexCache)同样要串行化。
  mutable std::recursive_mutex indexMutex_;
  // [2026-11-05 并发修复] 全量重建(buildIndexStreaming, 大书分钟级)期间置位: ensurePageBuilt 见此
  //   标志直接返回(不排队等锁)。若只用锁互斥, loopTask 按键路径会在锁上阻塞整个重建时长 → 喂狗风险;
  //   放弃本次续建后, 重建完成的 render→isPageIndexReady→requestJumpToPage 协作态会自然兜底。
  std::atomic<bool> indexBuilding_ = false;
  // [2026-10-26 索引 SD 驻留·大书按需加载] 大书(索引 > kSdResidentIndexBytes)不再把整本页偏移装进 RAM:
  //   pageOffsets 保持【空】, 每页起点经 pageOffsetAt() 从 index.bin 按页号 O(1) seek 直读(偏移表为
  //   定长 4B LE 记录, 起始位置记在 indexOffsetsStart_)。中小书仍走 pageOffsets 常驻 RAM(零改动)。
  //   目的: 根除"30KB 级索引 + 52KB _prevFb 并存压穿 296KB 堆 → reserve/push_back OOM abort"整条故障链。
  bool indexOnSd_ = false;        // true=索引驻留 SD(大书); false=索引在 pageOffsets RAM(中小书)
  size_t indexOffsetsStart_ = 0;  // 驻留模式: index.bin 内偏移表的起始文件位置(loadPageIndexCache 读头后记录)
  // [2026-10-27 索引流式落盘·边写边传] 构建路径的 RAM 容量闸门(ensureIndexCapacity)不过时, 索引自动转为
  //   "SD 流式驻留"形态: 已建页起点【边建边追加写】进 index.bin(增量缓冲批量 flush), RAM 只留 1KB 缓冲 ——
  //   几万页的书也能构建, 彻底摆脱 300KB 堆对索引页数的硬上限(用户指令: "你可以边写边传呀")。
  //   各构建循环(ensurePageBuilt / extendIndexToJumpTarget / extendIndexToAnchor)统一改走
  //   indexAppend()/lastIndexOffset()/builtIndexPages() 抽象, RAM 路径行为零变化。
  //   崩溃安全: flush 先顺序追加偏移记录、再回写头部 numPages/eof —— 头部数字只增, 崩溃最多丢
  //   未 flush 的 ≤256 页(下次开书从已落盘处续建), 绝不会出现"头部页数 > 实际记录数"的撕裂索引。
  int sdIndexPages_ = 0;          // 驻留流式态: 已 flush 到 index.bin 的页数(头部 numPages 与盘上一致)
  size_t indexNumPagesPos_ = 0;   // 驻留流式态: index.bin 头部 numPages 字段的文件位置(读头/写头时记录, 回写用)
  size_t lastIndexOffset_ = 0;    // 驻留流式态: 最后一条已追加页起点的内存镜像(构建循环免 SD 回读)
  std::vector<uint32_t> sdAppendBuf_;  // 驻留流式态: 待 flush 增量缓冲(页起点 4B/条, 满 kSdAppendFlushPages 批量写 SD)
  static constexpr size_t kSdAppendFlushPages = 256;  // 增量缓冲 flush 阈值(256×4B=1KB, SD 写放大与丢失窗口的折衷)
  // [2026-10-27 用户指令·撤回会话全程 baseless] 不再会话全程释放 _prevFb: 正常阅读保留 52KB 差分基准,
  //   走差分快刷(无白闪); 仅在跳转且索引未覆盖、构建遇低堆 OOM 时按需释放 _prevFb 腾堆(见
  //   requestJumpToPage / extendIndexToJumpTarget), 构建成功后再尝试恢复基准。bool 实例成员, 零 .bss 增量。
  bool jumpReleasedBaseless_ = false;  // 本次跳转是否已为腾堆释放过 _prevFb(成功恢复后清零; 失败则保持 baseless 兜底)
  // [2026-10-27 换内存 8KB->4KB] 用户要求"弃速度换内存": 驻留阈值降为 4KB(>1024 页即驻留 SD)。
  //   代价: 驻留态每次取页起点多一次 open+seek+read 4B(~2-5ms, 摊在 ~600ms 翻页里无感),
  //   跳页二分多 ~13 次 4B 直读(~30ms, 一次性)。收益: 千页级书(如《阮陈恩静》1106 页=4.4KB)
  //   不再常驻 RAM, 省下整块索引内存。一行常量可回调。
  static constexpr size_t kSdResidentIndexBytes = 4u * 1024u;  // 驻留阈值: 索引 >4KB(>1024 页)才驻留 SD
  // [2026-10-27 用户指令·SD 字体页行数封顶] SD 卡字体阅读时每页最大行数(recomputeLayout 应用, 详见
  //   .cpp 内注释): mini 字形 arena 预算 ÷ ~220B/汉字 ≈ 不同字形容量, 满页 15 行中文要 112~134 个,
  //   超出走 overflow 逐字 SD 装载, 堆谷底时失败 = 空方块。内置 flash 字体不封顶(字形直读 flash 永不断供)。
  //   linesPerPage 进 index.bin 头部校验, 此值变化自动作废旧索引缓存重建。一行常量可回调。
  // [2026-11-23 方案C 定档 13 行] 用户拍板 12→13 行(折中): 每页 ~247 字。内存 footprint 不变;
  //   miss 20~45 字/页走 overflow 装载, 页均渲染预计 1.4~1.8s; 建章 OOM abort 概率略升,
  //   partial 续建优雅恢复。与 EPUB 同源常量对齐。
  static constexpr int kSdFontMaxLinesPerPage = 13;
  std::vector<std::string> currentPageLines;
  // [2026-10-23 修复] 复用型 SD 读缓冲: 取代 loadPageAtOffset 内每页 malloc(8KB)/free(8KB)。
  //   预建索引会一次性排版全本(本设备大字号下可达 ~1200 页), 1212 次 8KB malloc/free 会把
  //   300KB/无 PSRAM 的紧堆搅碎(largest 连续块跌到 7.9KB < 8KB), 导致后续 loadPageAtOffset
  //   再 malloc(8192) 失败 → 渲染拿不到正文 → 空白页。改为"一次分配、全程复用"后消除该搅动,
  //   渲染的 8KB 永远拿得到。容量按 CHUNK_SIZE+1 预留一次, 后续 resize 到更小值不会重新分配(不碎)。
  //   属堆分配(非静态), dramTotal(静态 .bss/.data)不受影响; 容量固定后也不额外消耗峰值。
  std::vector<uint8_t> chunkBuf_;   // 复用的读缓冲(CHUNK_SIZE+1 字节)
  int linesPerPage = 0;
  int viewportWidth = 0;
  bool initialized = false;
  bool eofReached_ = false;  // 分页索引是否已构建到文件末尾(完整);懒构建期间为 false,打开大文件时只建首页
  int estimatedTotalPages_ = 0;  // 构建期间的估算总页数(状态栏显示用);eofReached_ 后由精确值覆盖

  // [翻页预取 2026-10-21] 方向性预载下一页正文: 刚推屏完的空闲期(render 尾)把 currentPage+1 的
  //   正文行(UTF-8 解码+逐行排版产物)预先载入 prefetchLines_, 下次正向翻页 render 命中时
  //   直接 swap 进 currentPageLines —— 把 loadPageAtOffset 的 SD 读+排版(实测数百 ms、随页内容浮动)
  //   从"按键→可见"关键路径挪到空闲期。反向翻页/跳页未命中则回落原同步加载路径(零损失)。
  std::vector<std::string> prefetchLines_;  // 预载的下一页正文行
  int prefetchForPage_ = -1;                // prefetchLines_ 对应的页号(0-based); -1=无
  bool prefetchValid_ = false;              // 预载内容是否有效(加载成功且未被消费/失效)

  // [2026-10-14] 上次成功落盘的索引签名(FNV-1a); savePageIndexCache 据此跳过"内容未变"的重复 SD 写盘。
  //   mutable: savePageIndexCache 是 const 成员函数, 成功落盘后需回写此签名。
  mutable uint32_t lastSavedIndexSig_ = 0;

  // [2026-09-14 WDT 修复·方案A] 菜单改方向/行距后不再全书同步分页(buildPageIndex 会把 loopTask
  //   阻塞分钟级 → Task WDT abort, backtrace: applyPendingMenuSettings → rebuildIndex → buildPageIndex),
  //   改为懒重建: 索引重置为只有第 0 页, loop() 的 extendIndexToAnchor() 按时间预算增量扩展到
  //   保留位置(anchor 偏移被覆盖), 期间 render 只画 "Indexing..." 弹窗; [2026-10-27 撤回后台索引] 完成后
  //   索引随正向翻页(ensurePageBuilt)与跳页(requestJumpToPage)按需续建(不再后台全量补全)。
  bool rebuildPending_ = false;     // 懒重建/远跳协作进行中: loop() 据此暂停输入处理并做预算式扩展
  size_t rebuildAnchorOffset_ = 0;  // 懒重建目标: 要保留的阅读位置(字节偏移, 扩展到 pageOffsets.back() > 它即定位)
  // [2026-09-18 远跳协作] 菜单 GO_TO / 书签跳转的目标页(0-based); -1 表示当前 rebuildPending_ 不是远跳
  //   (走 rebuildAnchorOffset_ 的懒重建路径)。>=0 时由 loop() 调 extendIndexToJumpTarget 按页索引扩展,
  //   取代旧的同步 ensurePageBuilt(page)(远跳同步建整本索引 → 分钟级阻塞 loopTask → TWDT/冻结)。
  int jumpTargetPage_ = -1;
  // [2026-10-27 用户指令·每 10% 刷新进度] 远跳协作构建期间, 按"已建页数 / 目标页"每跨 10% 边界重绘一次
  //   索引进度弹窗(builtPages 实时增长)。本成员记录已刷新到的最高 10% 台阶(0..10), 跨过新台阶才 requestUpdate,
  //   避免每帧(每 20ms)重绘弹窗。进入索引态置 0(入口弹窗已画出首帧, 首次额外重绘在 10%); allocFailed 重试
  //   (2275)保留此值继续同次构建。[2026-11-25 索引界面改 toast] 进度弹窗已改轻量 toast(白屏 + "正在索引"),
  //   每 10% 的重绘帧画面不变, 由推屏侧"framebuffer identical → 跳过刷屏"自动去闪, 本台阶机制保留作节流。
  int lastIndexingProgressTenth_ = 0;
  // [2026-11-27 弹窗时间节流] 大书远跳(如 4333 页)时 10% 台阶间隔可达数百页(慢速区 ~60s/档),
  //   弹窗数字长时间不动像卡死。改为"跨 10% 台阶"或"距上次重绘 ≥8s"双触发: 数字有变化必刷,
  //   没跨档也定时刷一帧(builtPages 已增长, 只是 pct 未跨档)。重绘一帧 ≈ stale 页渲染 + prewarm
  //   + 411ms 刷屏, 8s 节流 ≈ 每帧摊 ~20% 构建减速, 可接受。进入跳转协作态时重置(入口弹窗帧算起点)。
  uint32_t lastIndexingRedrawMs_ = 0;
  // [2026-11-27 锚定阅读·方案A] 进度页超出索引覆盖时不再"等索引建到该页才显示"(大书分钟级):
  //   用 progress.bin v2 里新增的字节偏移直接渲染锚点正文(内容位置精确, 状态栏页号为粗估算值),
  //   后台索引照常分帧补建(复用 extendIndexToAnchor 的"越过锚点即停"), 建到阅读位置后把页号
  //   吸附回精确值(见 snapAnchorAndExit)。锚定期间翻页走锚点链(anchorChain_): 向后翻靠
  //   "渲染当前页时顺带产出 nextOffset 压链尾"(零排版), 向前翻在链内回退;
  //   [2026-11-27 方案C] 链首(idx=0)再往前 = 现场【反排】前一页起点(reverseScanPrevPageStart,
  //   头插进链, 翻一页补一页, 与向后翻对称), 不再依赖"索引建到锚点之前"。链/idx/chunkBuf_
  //   的读写与渲染任务共用 indexMutex_ 串行化(loadPageAtOffset 的 chunkBuf_ 无内锁, 跨任务并发会踩)。
  bool anchorReading_ = false;        // 锚定阅读态进行中(恒伴随 rebuildPending_, 二者同置同清)
  std::vector<size_t> anchorChain_;   // 锚定页起点链: [0]=锚点偏移, 之后每向后翻一页追加一条下一页起点
  int anchorReadIdx_ = 0;             // 当前阅读位置在链中的下标
  // [2026-11-27 响应性修复] 锚定期"待翻页数"(原子): 用户按"下一页"只【记账】不排版(排版要
  //   ~0.5-1.4s, 在 loop 任务里做会把按键整段吞掉, 见 .cpp anchorTurn 注释), 由渲染任务在
  //   把链延伸出下一页起点后逐帧消化(每次消化一页 → 每帧推进一页)。
  //   正数=向后翻, 负数=向前翻。★必须是无锁原子★: 渲染任务持 indexMutex_ 排版 ~1.3s,
  //   loop 任务若去取那把锁会一起阻塞 → 按键又整段丢失(本条是二次踩坑的教训)。
  //   上限 ±8: 防止狂按把链撑爆。
  std::atomic<int> anchorPendingTurns_{0};
  // [2026-11-27 响应性修复] 上次落盘进度时的链下标: 渲染任务消化完待翻页后链下标变了,
  //   由 loop 任务发现变化再补一次 saveProgress(渲染任务不写 SD, 避免与 loop 任务抢 SD)。
  int lastProgressAnchorIdx_ = -1;
  // [2026-11-27 响应性修复] 最近一次【用户输入】时刻(millis): 后台索引补建每轮要排一整页
  //   (~0.5-1.4s)且在 loop 任务里跑 → 期间 gpio.update() 不采样 → 短按被整段吞掉。
  //   办法: 用户刚按过键就【跳过本轮补建】, 让 loop 保持 ~10ms 一轮 → 按键必被采到。
  uint32_t lastUserInputMs_ = 0;
  // [2026-11-27 响应性修复] 排版期补采样的时间基准: 按【时间间隔】(而非字符数)补采样 ——
  //   InputManager 的沿需要"同一电平在两次采样上稳定 >5ms"才提交(去抖), 故采样间隔必须
  //   明显小于一次点按的时长(~60-150ms), 否则短按仍会整段丢失。取 20ms: 单页 ~1.3s →
  //   ~65 次补采样, 每次一个 ADC 读(~0.2-0.5ms) → 排版总耗时增加 ~1%, 可忽略。
  uint32_t lastLayoutSampleMs_ = 0;
  static constexpr uint32_t kLayoutSampleIntervalMs = 20;
  size_t resumeOffset_ = 0;           // progress.bin v2 读出的锚点字节偏移(开书后首次用到即消费)
  bool resumeOffsetValid_ = false;    // 上述偏移是否有效(0xFFFFFFFF 标记/越界/旧 4 字节文件均为无效)
  // [2026-11-27 v2 书页快照] 整页"正在索引"界面的正文书页预览: loop 任务(建索引任务)在
  //   每次建完一页时经 captureIndexPreview() 直接取 builder 手里的 tempLines 前几行
  //   (零额外排版/零额外分配), render 任务只读绘制。行数上限 5 行
  //   (~1KB 常驻, 每次重绘原地替换容量保留, 无堆碎片)。读/写全程持 indexMutex_。
  //   采样前过堆闸门(largest 不足则不采样): 预览是装饰, 不能拖累出字。
  static constexpr size_t kIndexPreviewMaxLines = 5;
  // [2026-11-27 堆闸门] 采样预览所需的最小连续块。低于此值直接放弃预览(界面少一块内容,
  //   但字形装载链路有 ≥4KB 连续块可用, 不会出豆腐)。12KB = 字形闸门(4KB)×3。
  static constexpr size_t kIndexPreviewMinLargest = 12u * 1024u;
  std::vector<std::string> indexPreviewLines_;
  // [2026-10-08] 已撤回收敛前"远跳临时释放 _prevFb 腾连续块、结束再尝试恢复"的方案: 释放 52KB 差分基准后
  //   堆碎片导致无法回收(用户明确指出), 故不再释放 _prevFb。改由 initializeReader 在打开前同步建完整索引
  //   (见 pre-build 改动), 远跳一律走 requestJumpToPage 直接分支(索引已覆盖), 全程保留 _prevFb 差分无闪。

  // 阅读菜单相关状态(自动翻页 / 深色反色 / 阅读时长 / toast / 长按加书签)
  uint8_t autoTurnOption_ = 0;             // 自动翻页间隔(秒): 0=关, 2..60=每 N 秒翻页
  uint32_t autoTurnLastMs_ = 0;            // 上次自动翻页时间戳(节流用)
  uint32_t readingSecondsTotal_ = 0;       // 本书已累计阅读秒数(退出时落盘)
  uint32_t sessionStartMs_ = 0;            // 本次会话起点(菜单统计与累加用)
  std::string toastMsg_;                   // 临时提示文案
  uint32_t toastUntilMs_ = 0;              // 临时提示消失时间戳(0=不显示)
  bool toastIndexStyle_ = false;           // true=本次提示用"正在索引"大白卡(drawIndexingPopup)而非黑底小 toast
  bool ignoreNextConfirmRelease_ = false;  // 长按加书签后抑制随后的释放误触菜单
  bool bookmarkLongPressHandled_ = false;  // 本次长按已处理过加书签, 防止重复触发
  // [2026-11-23 迭代18 用户指令] 书签页"返回上一级"回菜单页: 打开书签列表前置位, 其 result
  //   为取消(Back/空列表路径)时重开阅读菜单。打开书签(跳转)的正常路径立即清除。
  bool reopenMenuAfterBookmarksCancel_ = false;
  // [2026-10-27 v9 skip-frame 自动重渲染] pageOffsetAt 失败跳帧后, 由 loop() 定时重渲染同一页。
  //   动机(2026-10-27 log): SD 故障窗口 3~4s, 窗口内每次按键 currentPage++ 但 render 跳帧
  //   (屏幕不动) → 用户连按 2~3 次后"视觉上跳到下下一页"。自动重渲染让第一次按键最终能看到
  //   目标页, 不再依赖下一次按键"顺带补救"。重试有上限(8 次 × 500ms ≈ 4s), 覆盖典型故障窗;
  //   超限放弃等按键, 不无限刷 SD。loop() 增量字段, 不动 DRAM 基线(实例成员在堆上)。
  bool pageOffsetRetryPending_ = false;    // true=有同页重渲染待执行(由 skip-frame 置位)
  uint32_t pageOffsetRetryAtMs_ = 0;       // 重渲染执行时间点(millis 绝对时刻)
  uint8_t pageOffsetRetryCount_ = 0;       // 已重试次数(达上限放弃, 按键翻页/渲染成功时清零)
#if defined(LONGCLICK) && LONGCLICK
  bool ignoreNextUpDownRelease_ = false;   // LONGCLICK: 上/下键长按加书签后, 抑制松手误翻页
#endif

  // 【行距段距】由 SETTINGS.lineSpacingPct(行距 7 档倍数档) / extraParagraphSpacing 推导, 重排版时重算
  int extraLineSpacingPx_ = 0;   // 每行额外像素(可为负: TIGHT; 正: WIDE)
  int extraParagraphBlankLines_ = 0;  // 每个段落间断额外空视觉行数
  int lineAdvancePx_ = 0;        // 行高 + extraLineSpacingPx_, 渲染时逐行下移量

  // Cached settings for cache validation (different fonts/margins require re-indexing)
  int cachedFontId = 0;
  uint8_t cachedScreenMargin = 0;
  uint8_t cachedParagraphAlignment = CrossPointSettings::LEFT_ALIGN;
  int cachedOrientedMarginTop = 0;
  int cachedOrientedMarginRight = 0;
  int cachedOrientedMarginBottom = 0;
  int cachedOrientedMarginLeft = 0;

  // TXT 源编码。简体中文 TXT 多为 GBK、日文多为 Shift-JIS, 排版层只认 UTF-8,
  // 故首次读到内容时探测一次, 之后逐行解码。Utf8/Unknown 表示无需转码(旧行为)。
  encoding::Type sourceEncoding_ = encoding::Type::Unknown;
  bool encodingDetected_ = false;

  // [2026-10-26 v8 防闪退·垃圾文本降级] 排版期(layoutPageFromBuffer, 可能跑在 render 任务/core1)
  //   检出某行解码"跳过率"过高(坏字节无法映射而跳过的占比 ≥60%, 坏文件垃圾区特征; 解码层
  //   v8 起对坏字节跳过不产出) → 该行清空按空行降级(消灭字形 miss 风暴 = 跨核 UAF 的引爆器),
  //   并置 textDecodeFailed_; loop()(core0) 观察到标志后弹一次提示。
  //   bool 跨核读写为良性竞态(最坏提示晚一帧), 无需原子。
  bool textDecodeFailed_ = false;      // 排版期检出垃圾区(生产者在 render 任务或 loop 任务)
  bool textDecodeToastShown_ = false;  // loop() 侧一次性提示已弹出(仅 core0 读写)

  // [2026-11-28 跨页段落续行缩进误判修复] 本页首行是否"段中折行续行"(非段首):
  //   loadPageAtOffset 排版时读页起点前一字符判定(换行=真段首 / 正文字节=上一页折过来的
  //   续行), 经出参带回; renderPage 用它决定 li==0 那一行要不要加段落缩进。
  //   false=段首(加缩进, 与旧行为一致)。跨页长段落(如整段数千字的网文 TXT)的续页首行
  //   旧逻辑恒被误判段首 → 误加缩进且缩进改变折行点(分页也跟着偏)。
  //   预取路径: 装入 prefetchLines_ 时记 prefetchStartsMidPara_, 预载 HIT 换入
  //   currentPageLines 时(O(1) swap)一并交接 —— 两成员永远与各自正文缓冲同生共死。
  bool curPageStartsMidPara_ = false;
  bool prefetchStartsMidPara_ = false;

  void renderPage(int displayedPage);
  void renderStatusBar(int displayedPage) const;

  void initializeReader();
  // [2026-11-28 跨页段落续行缩进误判修复] outStartsMidPara(默认 nullptr 零开销): 回传
  //   "本页首行是否段中折行续行"(页起点前一字符非换行 = 续行)。renderPage 用它决定
  //   首行要不要加段落缩进(与排版侧同规则, 保证缩进口径一致)。读失败时回传 false(=旧行为)。
  bool loadPageAtOffset(size_t offset, std::vector<std::string>& outLines, size_t& nextOffset,
                        bool allowInputSampling = false, bool* outStartsMidPara = nullptr);
  // [2026-10-23 顺序读] 解析逻辑抽离: 从窗口 buf[len](对应文件绝对区间 [absBase, absBase+len))
  //   的 startPos 起排"一页", 写入 outLines, *nextPos=页末游标(下一页起点=absBase+*nextPos)。
  //   allowPartialFirstLine=true 时首行跨窗口边界按旧 seek 行为硬分(loadPageAtOffset 用);
  //   =false 时返回 false 交调用方续读补齐(顺序读 buildIndexStreaming 用), 避免半行漂移。
  //   编码探测/字体预热由调用方负责, 本函数只做"字节→页"的断行/换行/解码排版。
  //   [2026-11-27 方案C·反排] outVisualLineSrc(默认 nullptr 零开销): 逐【视觉行】记录其源起点
  //     在 buffer 内的字节偏移(源行首或软断行折行点), 与 outLines 一一对应。用途:
  //     reverseScanPrevPageStart 靠它数"off 前第 linesPerPage 个视觉行起点"= 前页起点。
  //     断行贪心逐字只依赖行内内容与行宽(与分页起点无关) → 视觉行序列全局一致, 反排可信。
  //   [2026-11-28 跨页段落续行缩进误判修复] firstLineIsParaStart(默认 true): 仅当 startPos==0
  //     时生效 —— 本调用首源行(位于 absBase)是否真段首。absBase==0 恒段首(文件头);
  //     absBase>0 时由调用方读 absBase 前一字符判定(换行=段首, 正文字节=上一页折行续行)。
  //     startPos>0 时本函数自检 buffer[startPos-1](UTF-16 按 LF 单元), 无需调用方介入 ——
  //     三条调用链(seek 渲染 / 顺序建索引 / 方案C 反排)由此共用同一套段首判定, 分页口径一致。
  bool layoutPageFromBuffer(const uint8_t* buf, size_t len, size_t absBase, size_t fileSize,
                           size_t startPos, std::vector<std::string>& outLines, size_t* nextPos,
                           bool allowPartialFirstLine, bool allowInputSampling = false,
                           std::vector<size_t>* outVisualLineSrc = nullptr,
                           bool firstLineIsParaStart = true);
  // 【作用】[2026-11-27 响应性修复] 排版期间补采样按键(仅 allowInputSampling=true 的调用链):
  //   单页排版实测 ~1.3s, 期间主循环不再调 gpio.update() → InputManager 只在"两次采样的
  //   电平差"上产生沿 → 阻塞窗口内"按下又松开"的短按整段丢失(用户: 按键按很多遍才响应
  //   一次)。本函数每隔若干字符调一次 mappedInput.sampleDuringBlocking(), 把采到的按键沿
  //   【锁存】下来, 排版结束后由 loop() 统一消费。
  // 【线程】只在主循环任务(loop 任务)调用 —— InputManager 非线程安全, 渲染任务不得采样。
  // 【入参】无。【返回值】无。
  void sampleInputDuringLayout();
  // 【作用】取 indexMutex_(递归锁), 等锁期间按需补采样按键。
  //   【为什么要在等锁时采样】渲染任务会持这把锁干重活: 锚定页渲染(排版+绘制 ~1.7s)、
  //   翻页预取建索引(排一整页 ~1.3s)。loop 任务若干等 → 期间 gpio.update() 不采样 →
  //   InputManager 只在"两次采样的电平差"上产生沿 → 阻塞窗口内"按下又松开"的短按
  //   【整段丢失】(用户: 按键按很多遍才响应一次)。故等锁间隙补采样并把沿锁存下来。
  //   【线程】allowInputSampling=true 只能由主循环任务传 —— InputManager 非线程安全,
  //   渲染任务并发采样会与主循环任务抢去抖状态机(沿错乱)。
  // 【入参】allowInputSampling —— true=等锁期间补采样(主循环任务专用)。
  // 【返回值】unique_lock(RAII, 析构自动解锁)。
  std::unique_lock<std::recursive_mutex> lockIndex(bool allowInputSampling);
  // 【作用】[2026-11-27 响应性修复] 读"阻塞期锁存"的翻页沿(逻辑键口径, 与
  //   ReaderUtils::detectPageTurn 同款: longPressButtonBehavior==OFF 时按下沿算翻页,
  //   否则松开沿算; 键位同款: Up/PageBack=上一页, Down/PageForward=下一页)。
  // 【入参】无。【返回值】bool —— true = 阻塞期内出现过对应方向的翻页沿。
  bool latchedPageTurnPrev() const;
  bool latchedPageTurnNext() const;
  // 【作用】[2026-11-27 方案C·现场反排] 求锚定链当前位置 off 的【前一页起点】(全局一致):
  //   往前读一段窗口(自适应 2K/4K/8K, 复用 chunkBuf_), 行首对齐后用 layoutPageFromBuffer
  //   顺序排版数【视觉行】(带 outVisualLineSrc 出参), 直到排版游标越过 off —— 视觉行序列
  //   与全局断行一致(贪心断行只依赖行内内容与行宽, 与分页起点无关), off 前倒数第
  //   linesPerPage 个视觉行起点即前页起点。拿到后由调用方(renderAnchorPage)排一页,
  //   验证页末==原 off(漂移防御), 不等则撤销回退。
  //   [2026-11-27 方案A 已撤] 不再弹"正在索引"界面; 反排失败(书头/堆闸门/超长无换行)
  //   时由消化段丢弃欠账原地不动。
  // 【线程】只在渲染任务调用(renderAnchorPage 消化段, 已持 indexMutex_; chunkBuf_ 与正向
  //   排版同锁互斥)。数行趟 ~1-3 页排版量, 渲染任务承担, 主循环不阻塞不吞键。
  // 【入参】off —— 链当前位置(全局页边界, 必为行首)。
  // 【返回值】bool —— true=成功(outPrevStart=前页起点); false=失败(书头/无换行/堆不足)。
  bool reverseScanPrevPageStart(size_t off, size_t& outPrevStart);
  // [2026-10-23 顺序读] 整本同步建索引: 顺序读一次(每段 8KB 进 chunkBuf_, 窗口尾部不足续读下一段
  //   并保留半行前缀), 每个字节只读一次, 复用 layoutPageFromBuffer。阮陈恩静首开 85s→~6s。
  //   内部设置 eofReached_/totalPages 并 savePageIndexCache。要求 pageOffsets 已含 [0]。
  void buildIndexStreaming(size_t fileSize);
  // [2026-10-23] 编码探测抽离: 首次调用时读文件头 4KB 探测 sourceEncoding_(GBK/SJIS/UTF-8/UTF-16),
  //   之后幂等 no-op。与 loadPageAtOffset 原有逻辑一致。
  void detectEncodingIfNeeded();
  // [2026-10-23] SD 卡字体 advance 表预热抽离: 用窗口码位预热(非 UTF-8 先转码), 避免逐字 on-demand
  //   加载打散堆。与 loadPageAtOffset 原有逻辑一致。
  void primeFontIfSd(const char* data, size_t len);
  // 【作用】[翻页预取 2026-10-21] 方向性预载下一页正文(见 prefetchLines_ 注释)。在 render() 推屏
  //         完成后的空闲期调用: 索引未覆盖则先 ensurePageBuilt(basePage+1)(代价等同原按键现场建,
  //         只是挪到空闲期), 再 loadPageAtOffset 载入 prefetchLines_。反向/跳页未命中由 render 的
  //         命中检查回落同步加载, 行为零损失。
  // 【入参】basePage — [预取竞态修复 2026-10-21] 调用方 render 实际显示的页号快照(displayedPage)。
  //         勿传 currentPage: loopTask 的翻页 currentPage++ 可发生在 render 管线中段, 尾部现读会
  //         预取过冲一页(pN+2), 导致下一 render 必 stale(实测命中率仅 19%)。
  // 【返回值】无(结果写入 prefetchLines_ / prefetchForPage_ / prefetchValid_)。
  void doPrefetchNextPage(int basePage);
  // 【作用】懒构建分页索引: 把 pageOffsets 扩展到至少覆盖 targetPage 页(或到文件末尾 EOF)。
  //         打开大文件时只构建首页(瞬时),后续页在翻页/跳转/恢复进度时按需构建,避免一次性排版全本导致长时间等待。
  // 【入参】targetPage — 需要可用的最小页号(0-based); allowInputSampling — 主循环任务传 true
  //         (排版期补采样按键, 见 lockIndex 注释); 渲染任务保持 false(禁采样)。
  // 【返回值】无(结果写入 pageOffsets / totalPages / eofReached_)。
  void ensurePageBuilt(int targetPage, bool allowInputSampling = false);
  // 【作用】[2026-10-27 扩容防爆] 构建路径的 vector 扩容安全闸: 确保容量 ≥ targetPage+1, 消灭构建中途的
  //         pageOffsets 倍增扩容 —— 倍增瞬时峰值(旧块+新块并存, 8320 项时 ~50KB)在碎片堆上 operator new
  //         失败 → -fno-exceptions terminate→abort(2026-10-27 跳 p5999 构建实证, 与 10-26 基督山伯爵同型;
  //         当时只修了 loadPageIndexCache 加载路径的精确 reserve, 构建路径漏了)。
  //         项目 -fno-exceptions: reserve/new 失败直接 abort, 故必须先查最大连续块再 reserve。
  // 【入参】targetPage — 本次构建要覆盖到的目标页(0-based); 容量按 targetPage+1 精确预留。
  // 【返回值】bool — true=容量已就绪(或本就足够), 构建可安全 push_back;
  //                  false=堆最大连续块不足以容纳扩容, 调用方必须走降级(不建/落盘重启), 严禁继续 push_back。
  bool ensureIndexCapacity(int targetPage);
  // 【作用】[2026-10-27 索引流式落盘] 统一"索引已建页数"抽象: RAM 态=pageOffsets.size();
  //         驻留流式态=sdIndexPages_(已落盘)+sdAppendBuf_.size()(待 flush)。所有构建循环/覆盖判断/
  //         进度弹窗的页数来源, 替代直接读 pageOffsets.size()(驻留态下 RAM 表恒空)。
  // 【入参】无。
  // 【返回值】int — 当前索引已构建的总页数(含未 flush 的缓冲页)。
  int builtIndexPages() const;
  // 【作用】[2026-10-27 索引流式落盘] 取最后一条已建页的起点偏移(构建循环下一页的排版起点):
  //         RAM 态=pageOffsets.back(); 驻留流式态=lastIndexOffset_ 内存镜像(indexAppend 时同步更新, 免 SD 回读)。
  // 【入参】无。
  // 【返回值】size_t — 最后一条页起点偏移(空索引返回 0)。
  size_t lastIndexOffset() const;
  // 【作用】[2026-10-27 索引流式落盘] 追加一条新页起点到索引(构建循环统一入口, 取代 push_back):
  //         RAM 态=pageOffsets.push_back(行为零变化); 驻留流式态=进 sdAppendBuf_ 增量缓冲,
  //         攒满 kSdAppendFlushPages 自动 flushIndexAppend() 批量写 SD —— RAM 占用恒 ~1KB, 与总页数无关。
  // 【入参】offset — 新建页的起点文件偏移(必须 > 前一条, 由调用方保证推进)。
  // 【返回值】无(flush 失败静默保留在缓冲, 下次再试; 盘上索引最多落后缓冲 ≤256 页)。
  void indexAppend(size_t offset);
  // 【作用】[2026-10-27 索引流式落盘] 把 sdAppendBuf_ 里的增量页起点批量追加写进 index.bin 并回写头部:
  //         open(index.bin, O_RDWR|O_CREAT 不截断) → seek 到偏移表尾顺序写记录 → 回写头部
  //         numPages(总页数)+eof 标志。先记录后头部的顺序保证崩溃安全(头部数字只增)。
  // 【入参】无。
  // 【返回值】bool — true=flush 成功(缓冲清空, sdIndexPages_ 前进); false=SD 打开/写入失败(缓冲保留待重试)。
  bool flushIndexAppend();
  // 【作用】[2026-10-27 索引流式落盘] RAM 索引 → SD 流式驻留的一次性转换(容量闸门不过时调用):
  //         把 pageOffsets 现有内容全量落盘 index.bin(头+偏移表, 记录 numPages/eof 字段位置与
  //         偏移表起始位置) → 置驻留流式态 → pageOffsets 清空释放 RAM → 后续构建走 indexAppend 边写边传。
  // 【入参】无。
  // 【返回值】bool — true=转换成功(此后 indexOnSd_=true, RAM 表恒空);
  //                  false=SD 写失败(调用方走静默重启降级, RAM 态原样保留)。
  bool convertIndexToSdResident();
  // 【作用】估算总页数(免全本排版): 用样本串平均字符宽度推得每页字节数, 再 fileSize/每页字节。
  //         用于首屏打开时状态栏立即显示 "当前页/~估算总页", 避免为拿精确总页数而同步排版整本导致卡顿。
  // 【入参】无(依赖 viewportWidth/linesPerPage/cachedFontId 已初始化)。
  // 【返回值】int — 估算总页数(至少 1)。
  int estimateTotalPages();
  // 【作用】[2026-11-27 v2 书页快照] 采集"正在建那页"开头几行作索引界面正文预览。
  //         【2026-11-27 内存回归修复·改法】旧版 sampleIndexPreview() 会【再做一次整页排版】
  //           (loadPageAtOffset → layoutPageFromBuffer): 每行一次 line/decoded/lineMap 堆分配
  //           + 测量期字形 arena 重建, 相当于在堆最紧的建索期又插一脚(2026-11-27 真机:
  //           largest 被压到 3.9KB → 全屏豆腐)。现改为【直接取 builder 手里已有的行】——
  //           建索引循环里 loadPageAtOffset 产出的 tempLines 本来就在手上, 拷 ≤5 个短串
  //           进 indexPreviewLines_ 即可, 零额外排版、零额外分配。
  //         调用点: extendIndexToJumpTarget / extendIndexToAnchor 的构建循环内(与 builder
  //           同任务、同持 indexMutex_, 与 render 任务读 indexPreviewLines_ 串行)。
  //         堆闸门: largest 不足 kIndexPreviewMinLargest 时不采样(宁可界面不显示预览,
  //           也不能为了预览把堆打穿 —— 预览是装饰, 出字是功能)。
  // 【入参】pageLines —— builder 刚排出的那一页的行(整页, 内部只取前 kIndexPreviewMaxLines
  //           个非空行); 传空表 = 清空预览。
  // 【返回值】无(结果写 indexPreviewLines_)。
  void captureIndexPreview(const std::vector<std::string>& pageLines);
  // 【作用】[2026-11-27 v2 书页快照] 绘制整页"正在索引"界面: 书名+进度行+正文书页预览+
  //         进度条+耗时提示(全用阅读器当前字体 cachedFontId), 再叠底部按键提示条
  //         ("退出"槽位, 绘制受 SETTINGS.showButtonLabels 总闸; 点击由
  //         suppressesHintBarTaps() 放行)。末尾统一 displayBuffer()。
  //         仅 render 任务调用(两个协作态渲染点); indexPreviewLines_ 读取持 indexMutex_。
  // 【入参】无。【返回值】无。
  void drawIndexingUi();
  // 【作用】[2026-10-27 撤回后台索引] 索引不再后台自动补全: 仅按需构建 —— 正向翻页由 loop() 的
  //         ensurePageBuilt(currentPage+1) 续建下一页, 跳页/恢复远页由 requestJumpToPage 协作态建到目标页。
  //         原 extendIndexBackground()(render 尾 15ms 后台全量续建)已按用户指令删除。
  // 【作用】懒重建的预算式索引扩展(rebuildPending_ 期间由 loop() 反复调用): 每次最多花
  //         kRebuildBudgetMs 把 pageOffsets 从最后一页起点向后排版, 直到覆盖 rebuildAnchorOffset_
  //         (或到 EOF); 每次返回后 Arduino 外层循环即喂 Task WDT, 从根本上消除菜单改布局时
  //         的 5s WDT abort。覆盖完成/到 EOF 时置 rebuildPending_=false 并把 currentPage 定位到 anchor 页。
  // 【入参】无(依赖 rebuildAnchorOffset_ / pageOffsets / txt)。
  // 【返回值】无。
  void extendIndexToAnchor();
  // 【作用】[2026-11-27 锚定阅读·方案A] 进入锚定阅读态: 以给定字节偏移为锚点建立单元素锚点链,
  //         估算一个粗页号用于状态栏显示(索引已建 ≥20 页时按"平均每页字节数"折算, 否则沿用
  //         当前 currentPage——进度文件页号/换字体前的精确页号), 不启动任何构建(后台补建仍由
  //         rebuildPending_ + extendIndexToAnchor 完成, 建到锚点即停)。入口两处: ①render 的
  //         远页分支(开书进度页超出索引覆盖且有 v2 偏移); ②rebuildIndex(keepPosition)
  //         (菜单改字体/布局后保留位置)。消耗 resumeOffsetValid_(一次性)。
  // 【入参】offset —— 锚点字节偏移(必须 < 文件大小, 由调用方保证)。
  // 【返回值】无(结果写入 anchorReading_/anchorChain_/anchorReadIdx_/currentPage)。
  void enterAnchorReading(size_t offset);
  // 【作用】[2026-11-27 锚定阅读·方案A] 锚定态翻页(由 loop() 在 rebuildPending_ && anchorReading_
  //         期间的翻页输入调用)。
  //   【★2026-11-27 响应性修复★ 改法】旧实现 next=true 时在【链尾排版一页】拿到下一页起点
  //         再追加进链 —— 排版单页实测 ~0.5-1.4s, 而本函数跑在 loop 任务(主循环)里 →
  //         期间 gpio.update() 不采样 → InputManager 只在"两次采样的电平差"上产生沿 →
  //         阻塞窗口内"按下又松开"的短按【整段丢失】(用户: 按键按很多遍才响应一次;
  //         真机 log: [LOOP] New max loop duration: 1359 ms (activity: 1355 ms))。
  //         现改为【零排版记账】: next=true 只把"待翻页数" anchorPendingTurns_ 加一
  //         (上限 8), 由渲染任务在 renderAnchorPage() 里把链延伸出下一页起点后逐帧消化
  //         (每次消化一页 → 每帧推进一页); next=false 直接在链内回退(便宜, 无排版)。
  //         链的延伸改由"渲染当前页时顺带拿到本页的 nextOffset 压入链尾"完成
  //         (链恒比 readIdx 多一条)→ loop 任务翻页只需推进下标, 零排版。
  //   全程持 indexMutex_(链向量与 loadPageAtOffset 的 chunkBuf_ 与渲染任务互斥)。
  // 【入参】next —— true=向后翻一页, false=向前翻一页。
  // 【返回值】无(翻动成功时 requestUpdate; 粗页号 currentPage 同步 ±1)。
  void anchorTurn(bool next);
  // 【作用】[2026-11-27 锚定阅读·方案A] 在 render 任务内画锚点链当前页(rebuildPending_ 分支调用):
  //         ① 先消化 anchorPendingTurns_(用户记账的待翻页): 链里已有下一页起点则推进
  //            anchorReadIdx_/currentPage; ② 从链当前位置偏移排版一页(loadPageAtOffset,
  //            持 indexMutex_ 防 chunkBuf_ 并发)并 renderPage(状态栏页号为粗估算值);
  //         ③ 把本页的 nextOffset 压入链尾(链恒比 readIdx 多一条 → 下次翻页零排版)。
  //         加载失败保持黑屏, 下次翻页/渲染重试。
  // 【入参】无(依赖 anchorChain_/anchorReadIdx_/currentPage)。
  // 【返回值】无。
  void renderAnchorPage();
  // 【作用】[2026-11-27 锚定阅读·方案A] 吸附: 用 pageIndexForOffset 把链当前阅读位置反查成精确
  //         页号, 清锚定态, currentPage 定位到精确页。调用点: extendIndexToAnchor 完成且索引已
  //         覆盖阅读位置。调用方须已持 indexMutex_(内部 pageIndexForOffset 递归加锁, 安全)。
  // 【入参】无。
  // 【返回值】无(结果写入 currentPage, 并经 exitAnchorReading 清空锚定态)。
  void snapAnchorAndExit();
  // 【作用】[2026-11-27 锚定阅读·方案A] 清空锚定态(退出阅读态/重建索引等场景的防御性复位):
  //         anchorReading_=false, 释放锚点链内存, idx/粗页号语义交还调用方。
  // 【入参】无。
  // 【返回值】无。
  void exitAnchorReading();
  // 【作用】远跳的分帧协作索引扩展(rebuildPending_ && jumpTargetPage_>=0 时由 loop() 反复调用):
  //         每次最多花 kBudgetMs 把 pageOffsets 从最后一页起点向后排版, 直到覆盖 jumpTargetPage_
  //         (pageOffsets.size() > jumpTargetPage_)或到 EOF; 每次返回后 Arduino 外层循环即喂 Task WDT,
  //         从根本上消除"远跳同步 ensurePageBuilt → 分钟级阻塞 loopTask → TWDT/冻结"的问题。
  //         覆盖完成/到 EOF 时置 rebuildPending_=false、jumpTargetPage_=-1, 并把 currentPage 定位到目标页
  //         (超出实际总页数则钳制到最后一页), 随后 requestUpdate() 画出目标页正文。
  // 【入参】targetPage —— 目标 0-based 页码。
  // 【返回值】无。
  void extendIndexToJumpTarget(int targetPage);
  // 【作用】分帧协作跳转入口(菜单 GO_TO / 书签跳转调用): 若分页索引已覆盖目标页(或已到 EOF), 直接定位并
  //         刷新; 否则置 rebuildPending_ + jumpTargetPage_, 由 loop() 的 extendIndexToJumpTarget() 预算式
  //         扩展索引, 期间 render 画 "正在索引" 进度弹窗, 扩展完成后自动定位并画出目标页。取代旧的同步
  //         ensurePageBuilt(page)(远跳冻结根因)。
  // 【入参】page —— 目标 0-based 页码(调用方已钳制为非负)。
  // 【返回值】无。
  void requestJumpToPage(int page);
  // 【作用】判断目标 0-based 页码的索引是否已可用(已被后台/协作构建覆盖, 或已到 EOF 全本建完)。
  //         用于跳转守卫: 目标页未覆盖时提示用户等待后台索引进度, 而非触发协作构建(规避峰值堆压力 UAF)。
  // 【入参】page —— 目标 0-based 页码。
  // 【返回值】bool —— true=索引已覆盖(可安全跳转), false=尚未建到该页。
  bool isPageIndexReady(int page) const;
  bool loadPageIndexCache();
  void savePageIndexCache() const;
  // 【作用】[2026-10-26 索引 SD 驻留] 取任意页的起点文件偏移 —— 统一封装 RAM/SD 两种索引形态:
  //         驻留模式(indexOnSd_)打开 index.bin → seekSet(indexOffsetsStart_ + page*4) → 直读 4B LE;
  //         RAM 模式直接取 pageOffsets[page]。每次调用独立开/关文件(无共享句柄, 根除 render 任务与
  //         loopTask 并发用同一 HalFile 的 seek/read 位置竞态), 开销(开文件+读 4B, 毫秒级)远小于
  //         每页 8KB 正文读, 翻页路径无感。
  // 【入参】page — 0-based 页号; out — 成功时写入该页起点字节偏移。
  // 【返回值】bool — true=成功; false=页号非法 / index.bin 打不开或读写失败(RAM 模式=索引未覆盖该页)。
  //         [2026-11-27] 改 const: saveProgress(const) 也要用它取当前页偏移写 progress.bin v2。
  bool pageOffsetAt(int page, size_t& out) const;
  // 【作用】计算当前分页索引的廉价签名(仅含会改变 index.bin 字节的字段), 供 savePageIndexCache 判断是否需重写 SD。
  // 【入参】无(读 this 成员与 SETTINGS)。
  // 【返回值】uint32_t —— 32-bit FNV-1a 哈希。
  uint32_t computeIndexSig() const;
  // 【作用】把当前阅读位置落盘到 <cachePath>/progress.bin(progress.bin v2, 8 字节:
  //   [page u16][rsv u16][offset u32 LE])。锚定期的偏移取链当前位置(精确), 页号为粗估值。
  // 【返回值】bool —— true=已落盘; false=未落盘(索引未覆盖且非锚定期 / 锚定期拿不到索引锁 /
  //   SD 写失败)。锚定期拿不到锁时【不阻塞】主循环(渲染任务可能正持锁排版 ~1.3s),
  //   调用方应"不推进水位、下一帧重试"。
  bool saveProgress() const;
  // 【作用】[2026-10-27 跳转静默重启] 无条件把指定页写入 progress.bin(绕过 saveProgress 的 isPageIndexReady 守卫):
  //         跳转目标页索引尚未建好时 saveProgress 会拒写, 本函数用于"构建失败 → 静默重启回目标页"前落盘目标页,
  //         重启后 loadProgress 读回 currentPage=page, render 重新进入协作态续建到该页。
  // 【入参】page —— 要持久化的目标 0-based 页码。
  // 【返回值】无(结果写入 <cachePath>/progress.bin)。
  void saveProgressTo(int page) const;
  void loadProgress();

  // 在 filePath 同目录检索封面图片, 返回绝对路径(无则 "")。详见 .cpp 注释(仅 BMP 可被当前封面渲染器直接使用)。
  std::string findCoverImageInSameDir(const std::string& filePath) const;

  // ---- 阅读菜单 / 书签 / 自动翻页 / 深色 / 阅读时长 ----
  // 【作用】按当前 SETTINGS(字体/边距/方向/行距段距)重算视口与每页行数, 并推导行距/段距像素量。
  //         从 initializeReader() 抽取, 使方向/行距变更后能复用同一段重算逻辑。
  // 【入参】无(依赖 renderer 当前方向、SETTINGS 及 cachedFontId 等)。
  // 【返回值】无(结果写入 viewportWidth / linesPerPage / lineAdvancePx_ 等)。
  void recomputeLayout();
  // 【作用】打开 TXT 阅读菜单(截图同款), 经 startActivityForResult 回传选择。
  // 【入参】无(参数从本活动当前状态推导)。
  // 【返回值】无。
  void openReaderMenu();
  // 【作用】菜单返回后按 action 分发: 书签→打开书签列表(嵌套子活动); 重建索引→重排;
  //         深色→取反 readerDarkMode; 退出阅读→回首页; 其余(自动翻页/行距/方向)已在 applyPendingMenuSettings 应用。
  // 【入参】action —— 菜单选中动作(由调用方从 MenuResult.action 转换后传入)。
  // 【返回值】无。
  void onReaderMenuConfirm(TxtReaderMenuActivity::MenuAction action);
  // 【作用】把菜单回传的方向/自动翻页/行距写回 SETTINGS(若变化则重排分页并保留阅读位置), 并持久化。
  // 【入参】menu —— 菜单回传的 MenuResult。
  // 【返回值】无。
  void applyPendingMenuSettings(const MenuResult& menu);
  // 【作用】在当前页加/去书签(长按确认触发): 以 pageOffsets[currentPage] 为定位键,
  //         已存在则删除(切换), 否则新增(摘要取本页前 1~2 行)。
  // 【入参】无。
  // 【返回值】无。
  void addBookmark();
  // 【作用】重置分页索引并重排(可保留当前阅读位置)。[2026-09-14 方案A] 改为懒重建: 不再全书
  //         同步分页, 只重置为第 0 页 + 估算总页数; keepPosition 时由 loop() 的 extendIndexToAnchor()
  //         预算式扩展到 anchor 偏移(期间 render 画 "Indexing..." 弹窗), [2026-10-27 撤回后台索引] 剩余索引
  //         随正向翻页(ensurePageBuilt)与跳页(requestJumpToPage)按需续建(不再后台全量补全)。
  // 【入参】keepPosition —— true=按当前字节偏移(懒)找回新页码; false=回到第 0 页。
  // 【返回值】无。
  void rebuildIndex(bool keepPosition);
  // 【作用】菜单"重建索引"(2026-10-27 用户指令): 删除 SD 上旧索引(index.bin)并重跑【首次打开】的
  //         全量建索引流程 —— 复位会话态后 initialized=false 重跑 initializeReader(), 与首开完全
  //         同一条代码路径(索引弹窗 + 借 _prevFb 52KB + buildIndexStreaming 流式落盘 + 失败静默
  //         重启重开 + loadProgress 恢复存档位置)。与 rebuildIndex(懒重建, 布局参数变更用)的区别:
  //         那个不删盘上索引、后台分帧扩展; 本函数是彻底重建。
  // 【入参】无。
  // 【返回值】无; 构建失败(低堆/SD 错误)或 _prevFb 归还失败时沿用首开兜底经 silentRestart() 重启, 不返回。
  void rebuildIndexFull();
  // 【作用】把任意字节偏移反查成 0-based 页码(二分找最大的 i 使 pageOffsets[i] <= offset)。
  //         [2026-10-26 索引 SD 驻留] 驻留模式下改走 SD 二分(log2(总页数)≈13 次 4B 直读), 故去 const。
  // 【入参】offset —— 目标字节偏移。
  // 【返回值】int —— 对应的 0-based 页码(空列表返回 0)。
  int pageIndexForOffset(size_t offset);
  // 【作用】显示一条临时提示(toast), 任意键或到点自动消失。
  // 【入参】msg —— 提示文案(C 字符串, 由 i18n 翻译函数 tr(StrId) 得到的字符串);
  //         indexStyle —— true 时用"正在索引"大白卡(白底黑字+图标+加粗标题, drawIndexingPopup)
  //         绘制而非默认的黑底白字小 toast, 用于跳转守卫等需要醒目展示的提示。
  // 【返回值】无。
  void showToast(const char* msg, bool indexStyle = false);
  // 【作用】从本书缓存目录读已累计阅读秒数(4 字节小端)。
  // 【入参】无。
  // 【返回值】uint32_t —— 已读秒数(无文件返回 0)。
  uint32_t loadReadingSeconds() const;
  // 【作用】把累计阅读秒数写回本书缓存目录。
  // 【入参】totalSeconds —— 已读秒数。
  // 【返回值】无。
  void saveReadingSeconds(uint32_t totalSeconds);
  // 【作用】自动翻页间隔(秒) → 翻页间隔毫秒数(0=关)。
  // 【入参】无(依赖 autoTurnOption_：0=关, 2..60=每 N 秒翻页)。
  // 【返回值】uint32_t —— 每隔多少毫秒翻一页(0 表示不自动翻页)。
  uint32_t autoTurnIntervalMs() const;

 public:
  explicit TxtReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::unique_ptr<Txt> txt,
                             int initialRefreshCountdown)
      : Activity("TxtReader", renderer, mappedInput),
        txt(std::move(txt)),
        pagesUntilFullRefresh(initialRefreshCountdown) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isReaderActivity() const override { return true; }
  // 【作用】[2026-11-27 索引界面可退出] 提示条点击合成判据(基类默认 = isReaderActivity())。
  //         整页"正在索引"界面(rebuildPending_ 且非锚定)画了"退出"提示条 → 重写放行点击,
  //         用户点"退出"合成 Back 由 loop() 顶部的 handleBackNavigation 处理(中断构建返回
  //         上一级)。正文态/锚定态(正文直渲、无提示条)维持基类抑制, 防误触正文底边。
  // 【入参】无。【返回值】bool —— true=抑制点击; false=放行。
  bool suppressesHintBarTaps() const override;
  // 【作用】自动翻页期间阻止系统定时关机/自动休眠。
  //   TXT 自动翻页(autoTurnOption_>0)是纯 millis() 定时器翻页, 不产生按键/触摸/倾角/晃动等
  //   用户活动信号, main.cpp:2294 的续期条件抓不到 → 读到书一半就被 enterDeepSleep 打断。
  //   返回 true 后 main.cpp:2296 每帧把 lastActivityTime 钉在当下(=休眠计时关闭); 关掉自动
  //   翻页或退出本页后返回 false, 计时从最后一次续期时刻重新计满(默认 5 分钟 / POWCHECK 1 分钟)。
  // 【入参】无。
  // 【返回值】bool —— true=自动翻页开启(autoTurnOption_ 为间隔秒数, 0=关), 禁止自动休眠;
  //                   false=未开自动翻页, 保持默认休眠策略。
  bool preventAutoSleep() override { return autoTurnOption_ > 0; }
  bool handleForcedRefresh() override {
    {
      RenderLock lock(*this);
      pagesUntilFullRefresh = 1;
    }
    requestUpdate();
    return true;
  }
  ScreenshotInfo getScreenshotInfo() const override;
};
