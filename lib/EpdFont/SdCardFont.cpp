#include "SdCardFont.h"

#include <HalStorage.h>
#include <Logging.h>
#include <Utf8.h>

// 作用: esp_heap_caps.h -> heap_caps_check_integrity_addr(addr, print_errors):
//   校验地址是否落在某个已注册堆区内且周边堆元数据完好; 地址在堆区之外时返回 false。
//   用于墓碑物理释放前的指针合法性防护(见 reapFontTombstones 内注释)。
#include <esp_heap_caps.h>
// 作用: esp_memory_utils.h -> esp_ptr_in_dram(p): 地址是否落在内部 DRAM 映射区内。
//   墓碑块尾 canary 直检前先做区间防野读(见 freeTombstonePtr 内注释)。
#include <esp_memory_utils.h>

#include <algorithm>
#include <climits>
#include <cstring>
#include <memory>
#include <string>

// 【为什么不复用 src/util/TaskWatchdog.h】本项目 lib/ 是独立库层，PlatformIO 不会把 src/ 加入
//   库的 include 路径，lib 反向 include src 头文件会编译失败（见 lib/GfxRenderer/GfxRenderer.cpp:24 注释、
//   lib/PngToBmpConverter/PngToBmpConverter.cpp:90、lib/Pdf/Pdf.cpp:144）。故此处直接调 ESP-IDF 原生 API，
//   语义与 src/util/TaskWatchdog.h::resetTaskWatchdogIfSubscribed() 完全一致。下方提供同名本地 inline 实现，
//   因此下文 6 处调用点无需改动。
#include <esp_task_wdt.h>
#include <esp_err.h>
#include "EpdFontFamily.h"

static_assert(sizeof(EpdGlyph) == 16, "EpdGlyph must be 16 bytes to match .cpfont file layout");
static_assert(sizeof(EpdUnicodeInterval) == 12, "EpdUnicodeInterval must be 12 bytes to match .cpfont file layout");
static_assert(sizeof(EpdKernClassEntry) == 3, "EpdKernClassEntry must be 3 bytes to match .cpfont file layout");
static_assert(sizeof(EpdLigaturePair) == 8, "EpdLigaturePair must be 8 bytes to match .cpfont file layout");

// 喂任务看门狗(TWDT)，但仅在当前任务【已订阅】TWDT 时才喂（未订阅时 esp_task_wdt_reset 返回
// ESP_ERR_NOT_FOUND，故先 esp_task_wdt_status(nullptr) 探测）。语义同 src/util/TaskWatchdog.h 的
// resetTaskWatchdogIfSubscribed()，因 lib/ 不能反向 include src 头文件（见上方注释）。
inline void resetTaskWatchdogIfSubscribed() {
  if (esp_task_wdt_status(nullptr) == ESP_OK) {
    esp_task_wdt_reset();
  }
}

// =====================================================================
// [2026-10-26 跨核 UAF 修复·方案B 延迟释放(墓碑队列)]
// 【问题】SdCardFont 的字形数据(mini arena/overflow 位图/advance 表/kern 表)是堆上
//   数组, render 任务(core1)建索引触发淘汰 delete[] 时, loopTask(core0)可能正持有
//   指向同一数组的指针(getTextAdvanceX/getGlyph 读表中) → 读到 ESP-IDF 释放毒化值
//   0xA5 → LoadProhibited panic(2026-10-25《良陈美锦》实测崩溃链)。
// 【方案】淘汰时【立即逻辑失效(指针置空, 新访问取不到)+延迟物理释放】: delete[] 改为
//   把指针挂进墓碑环, 满 kFontTombGraceMs 宽限期后再真正 free。宽限期远大于任一
//   单次字体调用持指针时长(量宽二分 ~µs / onGlyphMiss 含 SD 读 ~1-3ms), 并发持有者
//   在物理释放前必然已离开字体代码 → 消除 use-after-free 窗口。
// 【约束】
//   - 仅限 POD 数组: 本文件所有被淘汰数组(位图/interval/glyph/kern/advance)均为
//     标量 POD, new[] 无构造语义, free() 与 delete[] 等价(墓碑统一用 free 释放,
//     避免跨类型 delete[])。局部临时缓冲(如 onGlyphMiss 的 tempBitmap)不进墓碑,
//     仍就地 delete[](生命周期严格局限于本任务栈内, 无跨核共享)。
//   - 墓碑环【惰性堆分配】(首次使用时 malloc 96×8B+16B ≈ 784B): 不占 .bss 静态配额 —
//     DRAM 铁律(静态 bss+data+noinit ≤ 75760B)仅剩 ~24B 余量, 本机制静态只加
//     指针+自旋锁共 8B。分配失败时降级为直接 free(等同旧行为, 打日志)。
//   - 环容量 96 ≥ 最坏单次风暴(clearOverflow 64 位图 + 全套 mini/kern/advance ~15),
//     正常不应触满; [v7] 真满时逐出"已过宽限期"的最老条目, 未过期条目搬进溢出 FIFO
//     到宽限期后释放(v6 的"永久泄漏"已废 —— 实测风暴期数百块 LEAK 打穿 300KB 堆,
//     后续大分配 abort 闪退), 绝不强释未满宽限的墓碑。
//   - 自旋锁(portMUX)保护环本身: 推送/收割可能来自两个核; free 一律在锁外执行
//     (自旋锁内不做堆操作)。millis() 无锁可读, 可在临界区内调用。
//   - 理论残留: 若持有者被极高优先级任务持续抢占超过宽限期仍未离开字体代码,
//     窗口重现 —— [v6] 宽限期已 500->2000ms(建索引期 SD 总线被 render 核独占,
//     core0 字体调用可被饿死秒级), 且配合"环满不强释未过期条目"后, 已知的
//     两条"宽限期被击穿"路径均已封堵; 比旧代码(零宽限)已收窄四个数量级。
// =====================================================================
namespace {

constexpr size_t kFontTombCap = 96;         // 墓碑环容量(条): 须 ≥ 最坏单风暴 clearOverflow(64 位图)
                                            //   + mini/kern/advance 全套(~15) ≈ 79, 留余量取 96
// [2026-10-26 v6 加固] 500 -> 2000ms: 建索引期 render 核(core1)独占 SD 总线数十秒,
//   core0 持字体指针的调用(getTextAdvanceX/getGlyph)若卡在 SD 互斥锁上可被饿死
//   远超 500ms(崩溃 #3 ~9s 时点复现, 墓碑疑似被"宽限期内释放"击穿)。宽限期只影响
//   墓碑占堆的时长(96×平均块 < 1MB 泄漏上限可接受), 不影响正确性, 取大值安全。
constexpr uint32_t kFontTombGraceMs = 2000;  // 宽限期: 物理释放前需等待的时长

// [2026-10-26 堆砸坏取证] multi_heap poisoning 布局(multi_heap_poisoning.c:46-47):
//   每个已分配块 = [head_canary 0xABBA1234][alloc_size 4B][data...][tail_canary 0xBAAD5678]。
//   free 前直检这两个魔数, 可拦住'check_integrity 通过但块头已被越界写砸坏'的漏网指针
//   (2026-10-26 实测: 0x8cbc0215 通过区检后 free 仍崩 Bad head 0x0003ab0c)。
constexpr uint32_t kFontTombHeadCanary = 0xABBA1234u;
constexpr uint32_t kFontTombTailCanary = 0xBAAD5678u;
constexpr uint32_t kFontTombMaxAlloc = 512u * 1024u;  // tail 直检前的 alloc_size 合理上限(本机堆共 ~300KB)

constexpr uint32_t kFontTombRingMagic = 0x52544D42u;  // 环控制块自检魔数("RTMB")

// [2026-10-27 v4→v5 回滚 8KB→16KB] 8KB 版真机证伪(《阮陈恩静》log): mini 只装 ~35-42 字 →
//   ~80-100 字/页回落 overflow 按需装载 → 每页翻页淘汰 ~80 个位图(~16KB)全部进墓碑 2s 宽限期,
//   叠加旧 mini 块(8KB)同在宽限期 → 快速翻页时僵尸内存 20KB+ → free 跌到 8-10KB / largest 3-7KB
//   → SD 层 seek/exists 又开始失败(p6/p112 budget 1012B 实证)。缓存越小→按需装载越多→墓碑垃圾
//   越多→堆越紧, 恶性循环。16KB 是 churn 与堆占用的平衡点(按需装载 ~24 字/页, 墓碑垃圾 ~5KB)。
//   堆紧张的根治方向不是再砍缓存, 而是 FFFD 短路 + 减少宽限期垃圾。
// [2026-11-22 16→22→16 三档实证回滚] 22KB 版与 overflow 48 联手把堆吃穿: largest 稳态跌到
//   10.9KB(用户判定不安全, 要求回 15-20KB), 触发 Build aborted OOM 守卫(largest 8180<16384)、
//   Token expand refused、PNG 解码连锁失败。16KB+overflow32 是 2026-10-27/11-07 长期真机验证
//   的稳态组合(largest 30.9KB 磐石), 回滚到该组合; 10 行页 distinct ~105 由 72+32≈104 覆盖。
constexpr size_t kPrewarmBitmapBudgetCap = 16u * 1024u;

// [低水位回弹 2026-11-05] 阅读期 largest 连续块低于该值时, trimForNextPage 强制释放字形
//   arena 让堆回弹。取值依据: 字形丢弃闸 largest<4KB(SdCardFont.cpp glyph DROP low-heap)
//   上方留 2KB 安全边; 阅读稳态 largest 7~9KB(2026-10-27/11-05 实测)不触发, 零常态开销。
constexpr size_t kReadingPressureReleaseLargest = 6u * 1024u;

// [2026-11-27 测宽二级缓存的堆闸门] wideCache(2KB)只在堆宽裕时才允许分配。
//   依据: 字形装载闸门是 largest < 4KB(低于此值字形直接丢 → 豆腐)。本缓存 2KB, 在
//   largest ≥ 12KB 时分配也还有 ≥10KB 连续空间(闸门的 2.5 倍以上), 不会把堆切到悬崖;
//   largest < 12KB 时一律不建缓存 → 退回逐字 SD 读(慢一点, 但绝不拖累堆)。
//   口径: 宁可慢, 不可豆腐 —— 缓存是提速项, 不是功能项。
constexpr size_t kWideCacheMinLargestFree = 12u * 1024u;

struct FontTombstone {
  void* ptr;         // 待释放的 POD 数组首址(new[] 产出, free() 释放)
  uint32_t freedAtMs;  // 逻辑失效时刻(millis()), 宽限期从此时起算
};

// [2026-10-26 v7 溢出节点] 环满且最老未过期时, 把最老条目搬进溢出 FIFO 到期后再释放(替代 v6 的
//   "永久泄漏该块"—— v6 实测: 风暴期数百块 LEAK 把 300KB 堆打穿(minFree 2.2KB), 后续大分配
//   abort 闪退)。节点 12B 惰性堆分配, 指针收进环控制块(零新增静态区, DRAM 铁律合规)。
struct FontTombNode {
  void* ptr;           // 待释放块首址(继承自被搬出的墓碑条目)
  uint32_t freedAtMs;  // 原条目逻辑失效时刻(宽限期起算点, 搬运不重置)
  struct FontTombNode* next;  // FIFO 链
};

// [DRAM 铁律适配] 环存储+计数+头全部收进单个控制块, 首次使用时整块 malloc(~780B),
//   静态区只留"控制块指针(bss 4B) + 自旋锁(data 4B, 初值 0x3FFFFFFF 非零故落 .data)",
//   共 8B —— 保持 .bss+.data+.noinit 总和 ≤ 75760B 基线。
struct FontTombRing {
  uint32_t magic;  // [2026-10-26 v4] 自检魔数, 非 kFontTombRingMagic 即视为已坏
  FontTombstone entries[kFontTombCap];
  size_t count;  // 当前在环条目数
  size_t head;   // 环头(最老条目下标)
  // [2026-10-26 v7] 溢出 FIFO(环满且最老未过期时暂存, 到期后由 reapFontTombstones 释放):
  //   全局时序上溢出条目恒比环内条目更老(被搬出时刻更早), reap 先扫这里再扫环。
  FontTombNode* ovflHead;  // 最老端
  FontTombNode* ovflTail;  // 最新端(入队侧)
};

FontTombRing* s_fontTombRing = nullptr;  // 惰性分配的环控制块
bool s_fontTombDead = false;  // [2026-10-26] 中毒闩锁: 一旦发现环/堆被砸, 永久停用墓碑释放(只泄漏不崩溃)
portMUX_TYPE s_fontTombMux = portMUX_INITIALIZER_UNLOCKED;  // 双核自旋锁

// 【作用】堆中毒处置: 置闩锁(此后所有墓碑只泄漏不再释放), 并做一次性全堆完整性扫描——
//   把所有被越界写砸坏的块(地址+期望/实际魔数)全部打到串口, 用于定位元凶爆炸半径。
// 【入参】p: 触发处置的坏指针(仅用于日志)。
// 【返回值】无。
void fontTombMarkDead(void* p) {
  if (s_fontTombDead) return;
  s_fontTombDead = true;
  LOG_ERR("SDCF", "heap corruption confirmed (bad tombstone ptr %p); DISABLE tombstone frees (leak mode)", p);
  // 作用: heap_caps_check_integrity_all(true) -> bool, 遍历全部堆逐块校验 head/tail canary,
  //   损坏处经 MULTI_HEAP_STDERR_PRINTF 直接打串口( CORRUPT HEAP: Bad head/tail at ... )。
  heap_caps_check_integrity_all(true);
}

// 【作用】环控制块自检: 魔数 + count/head 合法范围。防被砸坏/未初始化的环把
//   entries[head] 索引到野地址(2026-10-26 LoadProhibited 实测: EXCVADDR 0xb488b284,
//   根因 = malloc 后未清零, count/head 为残留垃圾)。
// 【入参】r: 环指针(可为 nullptr)。
// 【返回值】true=结构可信; false=已坏, 调用方应弃用该环(转泄漏模式)。
bool fontTombRingSane(FontTombRing* r) {
  return r != nullptr && r->magic == kFontTombRingMagic && r->count <= kFontTombCap &&
         r->head < kFontTombCap;
}

// 【作用】墓碑指针物理释放的唯一出口: 三级校验(堆区归属 -> 块头 canary -> 块尾 canary)
//   全部通过才 free; 任一失败 = 堆已被越界写砸坏 → 置中毒闩锁并跳过(泄漏换稳定)。
// 【入参】p: 待物理释放的指针(可为 nullptr, 直接忽略)。
// 【返回值】无。
void freeTombstonePtr(void* p) {
  if (!p || s_fontTombDead) return;
  // 作用: heap_caps_check_integrity_addr(addr, print_errors) -> bool, 地址不属于任何
  //   堆区时返回 false; print_errors=false 由本函数自行打日志。
  if (!heap_caps_check_integrity_addr(reinterpret_cast<intptr_t>(p), false)) {
    LOG_ERR("SDCF", "tombstone ptr %p outside heap; SKIP free", p);
    fontTombMarkDead(p);
    return;
  }
  // 作用: memcpy(dst,src,n) -> 读取块头(poisoning 布局 data 前 8B = [head_canary][alloc_size])。
  uint32_t headCanary = 0, allocSize = 0;
  memcpy(&headCanary, reinterpret_cast<uint8_t*>(p) - 8, sizeof(headCanary));
  memcpy(&allocSize, reinterpret_cast<uint8_t*>(p) - 4, sizeof(allocSize));
  if (headCanary != kFontTombHeadCanary) {
    LOG_ERR("SDCF", "tombstone ptr %p bad head canary 0x%08x; SKIP free", p, headCanary);
    fontTombMarkDead(p);
    return;
  }
  // 块尾直检: [data allocSize 字节][tail_canary 0xBAAD5678]。alloc_size 异常大 = 头部已被砸, 不读 tail(防越区读)。
  if (allocSize == 0 || allocSize > kFontTombMaxAlloc) {
    LOG_ERR("SDCF", "tombstone ptr %p bad alloc_size %u; SKIP free", p, allocSize);
    fontTombMarkDead(p);
    return;
  }
  const uint8_t* tailAddr = reinterpret_cast<const uint8_t*>(p) + allocSize;
  // 作用: heap_caps_check_integrity_addr(addr, false) -> bool, 地址属于任一已注册堆区时返回 true
  //   (并顺带校验该堆区块头完整); 不属于任何堆区时返回 false。
  //   [2026-10-27 v8 修复·RTC FAST 堆块被误杀] 原判据 esp_ptr_in_dram(tailAddr) 只认 SOC_DRAM_LOW~HIGH
  //   (0x3FC9xxxx 主堆段); 但 sdkconfig 的 CONFIG_ESP_SYSTEM_ALLOW_RTC_FAST_MEM_AS_HEAP=y 时 S3 的
  //   RTC FAST 内存(0x600FE000~0x600FFFFF)【也是合法堆区】(esp_memory_utils.h L289-294 实证)。
  //   堆紧张时分配器会用这块 8KB, 落在这里的字体块(2026-10-27 实测 ptr=0x600ff0f0)通过 canary
  //   三级校验后仍被 esp_ptr_in_dram 误判"out of DRAM" → fontTombMarkDead 误置中毒闩锁 →
  //   墓碑永久泄漏模式 → 数小时后堆被打穿(free=4.8KB/minFree=0.2KB) → SD 全线间歇失败 →
  //   字形 miss 风暴/整页 U+FFFD(用户报"静默重启后字体没加载"的真根因)。
  //   改用堆区归属校验: tail 落在任一合法堆区(DRAM/RTC FAST 皆可)即放行读 tail canary;
  //   真被砸出堆区的地址照样拦住(防止 alloc_size 被砸大时越区读崩溃)。
  if (!heap_caps_check_integrity_addr(reinterpret_cast<intptr_t>(tailAddr), false)) {
    LOG_ERR("SDCF", "tombstone ptr %p tail addr %p outside heap regions; SKIP free", p, tailAddr);
    fontTombMarkDead(p);
    return;
  }
  uint32_t tailCanary = 0;
  memcpy(&tailCanary, tailAddr, sizeof(tailCanary));
  if (tailCanary != kFontTombTailCanary) {
    LOG_ERR("SDCF", "tombstone ptr %p bad tail canary 0x%08x (size %u); SKIP free", p, tailCanary, allocSize);
    fontTombMarkDead(p);
    return;
  }
  free(p);
}

void reapFontTombstones(bool forceBypassGrace = false);  // 前置声明(deferredFree 入口先收割再入环; 默认 grace-respecting)

// 【作用】把一块"已逻辑失效"的共享字体数据挂进墓碑环, 延迟 kFontTombGraceMs 后物理释放。
//   所有【可能被另一核并发读取】的字体数组 delete[] 都必须改走本函数。
// 【入参】p: new[] 产出的 POD 数组首址(可为 nullptr, 直接忽略)。
// 【返回值】无。
void deferredFreeFontBlock(void* p) {
  if (!p) return;
  if (s_fontTombDead) return;  // [2026-10-26] 堆已中毒: 新墓碑一律只泄漏, 不再入环/不再释放
  reapFontTombstones();  // 作用: 先收割已过宽限期的旧墓碑, 腾出环空间
  // [2026-10-26 v7] 预分配溢出节点(锁外, 自旋锁内不做堆操作): 仅当环可能已满时才分配;
  //   无锁窥探 count 只是提示(竞态无害), 用不上则在临界区外 free 回收。
  FontTombNode* pendingNode = nullptr;
  if (s_fontTombRing && s_fontTombRing->count == kFontTombCap) {
    // 作用: malloc(size) -> void*, 分配 12B 溢出节点(堆操作, 必须在自旋锁外)
    pendingNode = static_cast<FontTombNode*>(malloc(sizeof(FontTombNode)));
  }
  portENTER_CRITICAL(&s_fontTombMux);
  if (!s_fontTombRing) {
    // 作用: malloc(size) -> void*, 惰性分配环控制块(~800B 堆块)
    s_fontTombRing = static_cast<FontTombRing*>(malloc(sizeof(FontTombRing)));
    if (s_fontTombRing) {
      // [2026-10-26 v4 根因修复] malloc 不清零! 环块落在回收内存时 count/head 是残留
      //   垃圾(旧 free-fill/0xce 填充), 曾致: ① reap 按巨大 count 狂读 entries[head]
      //   野索引 → LoadProhibited; ② stale[] 里装满残留字节当指针 free → Bad head 断言。
      //   必须显式清零 + 写魔数。
      memset(s_fontTombRing, 0, sizeof(FontTombRing));
      s_fontTombRing->magic = kFontTombRingMagic;
    }
  }
  if (s_fontTombRing && !fontTombRingSane(s_fontTombRing)) {
    // 环结构不可信(不该发生): 弃环, 此后全部走泄漏, 绝不再解引用 entries[head]
    LOG_ERR("SDCF", "tomb ring insane; abandon ring (leak mode)");
    fontTombMarkDead(nullptr);
    s_fontTombRing = nullptr;
  }
  if (!s_fontTombRing) {
    // 降级: 堆紧张到连 ~780B 墓碑都分不出(或环已弃用) → 退回旧行为直接释放(有竞态窗口, 但
    // 此时堆已极度紧张, OOM 优于无限推迟; 打日志供取证)。
    portEXIT_CRITICAL(&s_fontTombMux);
    if (pendingNode) {
      free(pendingNode);  // [v7] 环没了用不上的预分配节点也要回收(竞态窗口: 窥探时环在, 进锁前被弃)
    }
    LOG_ERR("SDCF", "tombstone alloc failed; direct free (race window active)");
    free(p);
    return;
  }
  void* evicted = nullptr;
  if (s_fontTombRing->count == kFontTombCap) {
    // [2026-10-26 v7] 环满策略: 宁延迟不泄漏也不竞态。
    //   - 最老条目已过宽限期 -> 照常逐出释放(它本就该 reap 了);
    //   - 未过期 -> 搬进溢出 FIFO, 到宽限期后由 reapFontTombstones 物理释放(宽限期保证不撕
    //     UAF 窗口)。[v6 的"永久泄漏"已废: 风暴期数百块 LEAK 打穿堆 → 开书 abort 闪退实测];
    //   - 溢出节点 malloc 失败(堆极端紧张)才真泄漏该块, 打 ERR 供取证(最后兜底)。
    FontTombstone& oldest = s_fontTombRing->entries[s_fontTombRing->head];
    // 作用: millis() -> uint32_t, 毫秒级系统时钟; 无锁可读, 临界区内调用安全。
    if (millis() - oldest.freedAtMs >= kFontTombGraceMs) {
      evicted = oldest.ptr;
    } else if (pendingNode) {
      pendingNode->ptr = oldest.ptr;
      pendingNode->freedAtMs = oldest.freedAtMs;  // 宽限期起算点继承, 搬运不重置
      pendingNode->next = nullptr;
      if (s_fontTombRing->ovflTail) {
        s_fontTombRing->ovflTail->next = pendingNode;
      } else {
        s_fontTombRing->ovflHead = pendingNode;
      }
      s_fontTombRing->ovflTail = pendingNode;
      pendingNode = nullptr;  // 已入队, 锁外不再 free
    } else {
      LOG_ERR("SDCF", "tomb ring full, oldest unexpired, ovfl node alloc failed; LEAK %p", oldest.ptr);
    }
    s_fontTombRing->head = (s_fontTombRing->head + 1) % kFontTombCap;
    s_fontTombRing->count--;
  }
  const size_t tail = (s_fontTombRing->head + s_fontTombRing->count) % kFontTombCap;
  s_fontTombRing->entries[tail].ptr = p;
  s_fontTombRing->entries[tail].freedAtMs = millis();
  s_fontTombRing->count++;
  portEXIT_CRITICAL(&s_fontTombMux);
  if (pendingNode) {
    free(pendingNode);  // 作用: 归还未用上的预分配节点(堆操作, 锁外)
  }
  if (evicted) {
    LOG_INF("SDCF", "tombstone ring full; force-free oldest");
    freeTombstonePtr(evicted);  // 锁外释放(带堆区校验防护)
  }
}

// 【作用】扫描墓碑环 + 溢出 FIFO, 物理释放其中应释放的条目。
//   默认(forceBypassGrace=false)只释放已过宽限期(逻辑失效满 kFontTombGraceMs)的条目;
//   forceBypassGrace=true 则无视宽限期, 释放全部(供退出路径, 见 SdCardFont::reapTombstonesForce)。
//   各字体公共入口/resetStyleMiniData 周期性调用; 空环时为一次无锁读的快速返回。
// 【入参】forceBypassGrace —— true 时无视 kFontTombGraceMs 宽限期, 物理释放环 + 溢出 FIFO 内
//           【全部】墓碑堆块(用于退出路径: 此时已无并发渲染, 见 SdCardFont::reapTombstonesForce);
//           false(默认)维持原语义, 只释放已过宽限期的条目(正常翻页/排版热路径)。
// 【返回值】无。
void reapFontTombstones(bool forceBypassGrace) {
  if (s_fontTombDead) return;  // [2026-10-26] 堆已中毒: 环内旧墓碑冻结(不释放, 防二次踩雷)
  void* stale[kFontTombCap];  // 本地快照: 锁内摘下, 锁外释放(自旋锁内不做堆操作)
  FontTombNode* deadChain = nullptr;  // [v7] 已摘下的溢出节点临时链(锁内摘, 锁外连块带节点一起释放)
  size_t n = 0;
  portENTER_CRITICAL(&s_fontTombMux);
  if (s_fontTombRing && !fontTombRingSane(s_fontTombRing)) {
    // [2026-10-26 v4] 解引用 entries[head] 前必须自检: 环坏 = head/count 是垃圾,
    //   野索引直接 LoadProhibited。弃环转泄漏。
    LOG_ERR("SDCF", "tomb ring insane; abandon ring (leak mode)");
    fontTombMarkDead(nullptr);
    s_fontTombRing = nullptr;
  }
  if (s_fontTombRing) {
    const uint32_t now = millis();
    // [v7] 先收割溢出 FIFO: 溢出条目在全局时序上恒比环内条目更老(被搬出时刻更早),
    //   过期必从队头起成片; 摘下的节点串成临时链, 锁外连块带节点一起 free。
    while (s_fontTombRing->ovflHead) {
      FontTombNode* nd = s_fontTombRing->ovflHead;
      if (!forceBypassGrace && now - nd->freedAtMs < kFontTombGraceMs) break;
      s_fontTombRing->ovflHead = nd->next;
      if (!s_fontTombRing->ovflHead) {
        s_fontTombRing->ovflTail = nullptr;
      }
      nd->next = deadChain;  // 头插成临时链(全部已过期, 顺序无所谓)
      deadChain = nd;
    }
    if (s_fontTombRing->count > 0) {
      // 环内按入环时间有序, 过期条目必为自头部起的前缀
      while (s_fontTombRing->count > 0) {
        FontTombstone& t = s_fontTombRing->entries[s_fontTombRing->head];
        if (!forceBypassGrace && now - t.freedAtMs < kFontTombGraceMs) break;
        stale[n++] = t.ptr;
        s_fontTombRing->head = (s_fontTombRing->head + 1) % kFontTombCap;
        s_fontTombRing->count--;
      }
    }
  }
  portEXIT_CRITICAL(&s_fontTombMux);
  // [v7] 锁外释放溢出条目: 先 free 数据块(带三级校验防护), 再 free 节点本身
  while (deadChain) {
    FontTombNode* nd = deadChain;
    deadChain = nd->next;
    freeTombstonePtr(nd->ptr);
    free(nd);
  }
  for (size_t i = 0; i < n; i++) {
    freeTombstonePtr(stale[i]);
  }
}

}  // namespace

namespace {

// FNV-1a hash for content-based font ID generation
constexpr uint32_t FNV_OFFSET = 2166136261u;
constexpr uint32_t FNV_PRIME = 16777619u;

uint32_t fnv1a(const uint8_t* data, size_t len, uint32_t hash = FNV_OFFSET) {
  for (size_t i = 0; i < len; i++) {
    hash ^= data[i];
    hash *= FNV_PRIME;
  }
  return hash;
}

// .cpfont magic bytes
constexpr char CPFONT_MAGIC[8] = {'C', 'P', 'F', 'O', 'N', 'T', '\0', '\0'};
// CPFONT_VERSION is defined as a #define in SdCardFont.h so it can be
// stringified into FONT_MANIFEST_URL.
constexpr uint32_t HEADER_SIZE = 32;
constexpr uint32_t STYLE_TOC_ENTRY_SIZE = 32;

// .font bundle (multi-size container) constants. Layout is fully defined and
// produced by tools/make_cpfont_bundle.py:
//   [0]  magic   "CPBUNDLE" (8 bytes)
//   [8]  version u16 (= CPBUNDLE_VERSION)
//   [10] sizeCount u16 (number of size sections, 1..CPBUNDLE_MAX_SIZES)
//   [12] reserved u32 (0)
//   [16] size TOC, CPBUNDLE_TOC_ENTRY_SIZE bytes per entry:
//          [0] pointSize u8, [1..3] pad, [4] sectionBase u32 (absolute offset
//          of that size's v4 payload in this file)
//   then one full v4 .cpfont payload per size; each style TOC entry's
//   dataOffset has been rewritten (by the packer) to its absolute offset in
//   the bundle, so all v4 seek logic works unchanged after seekSet(sectionBase).
constexpr char CPBUNDLE_MAGIC[8] = {'C', 'P', 'B', 'U', 'N', 'D', 'L', 'E'};
constexpr uint16_t CPBUNDLE_VERSION = 1;
constexpr uint32_t CPBUNDLE_HEADER_SIZE = 16;
constexpr uint32_t CPBUNDLE_TOC_ENTRY_SIZE = 8;
constexpr uint32_t CPBUNDLE_MAX_SIZES = 64;

// Helper to read little-endian values from byte buffer
inline uint16_t readU16(const uint8_t* p) { return p[0] | (p[1] << 8); }
inline int16_t readI16(const uint8_t* p) { return static_cast<int16_t>(p[0] | (p[1] << 8)); }
inline uint32_t readU32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24); }

// Walks a null-terminated UTF-8 string and appends each unique codepoint to
// codepoints[0..cpCount-1] via O(n²) dedup.  Returns true if the buffer
// reached maxCount (cap hit), false if all codepoints fit.
bool collectUniqueCodepoints(const char* text, uint32_t* codepoints, uint32_t& cpCount, uint32_t maxCount) {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
  while (*p) {
    uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    bool found = false;
    for (uint32_t i = 0; i < cpCount; i++) {
      if (codepoints[i] == cp) {
        found = true;
        break;
      }
    }
    if (!found) {
      if (cpCount >= maxCount) return true;
      codepoints[cpCount++] = cp;
    }
  }
  return false;
}

const char* asCStr(const std::string& s) { return s.c_str(); }
const char* asCStr(const char* s) { return s; }

// resetStyleMiniData retention bounds (see the PerStyle comment in the header).
// [2026-10-27 方案A] 常量移入 SdCardFont 类内(头文件), 此处沿用类静态成员:
//   MINI_RETAIN_MIN_FREE_HEAP=40KB(通用) / MINI_RETAIN_MIN_FREE_HEAP_READING=24KB(阅读)。
constexpr uint8_t MINI_UNDERUSE_RUNS_BEFORE_FREE = 3;

// Keep-if-fits buffer reuse: only reallocate when the needed size exceeds the
// current capacity. Freeing + reallocating slightly different sizes every page
// turn punches non-coalescing holes in the heap (the freed block rarely fits the
// next page's need), eroding the largest contiguous block all session. With
// reuse, capacities converge on the book's max page after a few turns and page
// turns stop touching the allocator. Only three small instantiations exist
// (interval/glyph/byte arrays), so template bloat is negligible.
template <typename T, typename CapT>
bool ensureArrayCapacity(T*& buf, CapT& capacity, const uint32_t needed) {
  if (buf && capacity >= needed) return true;
  // [2026-10-26 跨核 UAF 修复·补漏] 扩容换下的旧数组同样可能被另一核读取中,
  //   就地 delete[] 是方案B改造后仅存的共享数组就地释放点, 补转墓碑。
  deferredFreeFontBlock(buf);
  buf = new (std::nothrow) T[needed > 0 ? needed : 1];
  capacity = buf ? static_cast<CapT>(needed) : 0;
  return buf != nullptr;
}

}  // namespace

SdCardFont::~SdCardFont() { freeAll(); }

// --- Per-style free/cleanup ---

void SdCardFont::freeStyleMiniData(PerStyle& s) {
  // [2026-10-26 跨核 UAF 修复] 以下数组可能被另一核并发读取(getTextAdvanceX/getGlyph
  //   持 miniGlyphs/miniBitmap/miniIntervals 指针中), 改走墓碑延迟释放, 不再就地 delete[]。
  deferredFreeFontBlock(s.miniIntervals);
  s.miniIntervals = nullptr;
  deferredFreeFontBlock(s.miniGlyphs);
  s.miniGlyphs = nullptr;
  deferredFreeFontBlock(s.miniBitmap);
  s.miniBitmap = nullptr;
  s.miniIntervalCount = 0;
  s.miniGlyphCount = 0;
  s.miniIntervalCapacity = 0;
  s.miniGlyphCapacity = 0;
  s.miniBitmapCapacity = 0;
  s.miniBitmapUsed = 0;
  s.miniUnderuseRuns = 0;
  freeStyleMiniKern(s);
  memset(&s.miniData, 0, sizeof(s.miniData));
  s.epdFont.data = &s.stubData;
}

void SdCardFont::resetStyleMiniData(PerStyle& s, size_t minFreeHeapFloor) {
  // [2026-10-26 跨核 UAF 修复] 每次排版 scope 交界都会经过此处, 顺带收割过宽限期的墓碑。
  reapFontTombstones();
  // Retention is a bet that the next scope needs similar data. Don't hold it
  // when the heap is tight: the arenas are rebuildable for one page's worth of
  // allocations, and this floor keeps retained fonts out of the way of section
  // builds and the render path's own floors.
  // [2026-10-27 方案A] 地板由调用方传入: clearCache 路径 40KB(不变), trimForNextPage 24KB(阅读)。
  if (ESP.getFreeHeap() < minFreeHeapFloor) {
    freeStyleMiniData(s);
    return;
  }
  // Underuse hysteresis, on the bitmap arena (the dominant allocation): an
  // outlier page (e.g. three styles cramped together) would otherwise pin its
  // high-water arena for the rest of the book. Keep while the page used at
  // least 3/4 of capacity; release only after several consecutive rebuilds
  // below that, so alternating dense/sparse pages never thrash. Evaluated at
  // most once per rebuild (a scope both constructs and destructs through here,
  // and subset hits load nothing new to judge).
  if (s.miniHysteresisPending && s.miniBitmapCapacity > 0 && s.miniBitmapUsed > 0) {
    s.miniHysteresisPending = false;
    if (s.miniBitmapUsed < s.miniBitmapCapacity - s.miniBitmapCapacity / 4) {
      if (++s.miniUnderuseRuns >= MINI_UNDERUSE_RUNS_BEFORE_FREE) {
        LOG_DBG("SDCF", "mini release (underuse): used=%u cap=%u", s.miniBitmapUsed, s.miniBitmapCapacity);
        freeStyleMiniData(s);
        return;
      }
    } else {
      s.miniUnderuseRuns = 0;
    }
  }
  // Data (intervals/glyphs/bitmaps/kern) deliberately survives the scope: the
  // next prewarm subset-checks against it, which is what lets the idle prewarm
  // of page N+1 serve the actual page turn with zero SD reads.
}

void SdCardFont::freeStyleKernLigatureData(PerStyle& s) {
  // [2026-10-26 跨核 UAF 修复] kern/ligature 表同样是跨核共享数据, 改走墓碑延迟释放。
  deferredFreeFontBlock(s.kernLeftClasses);
  s.kernLeftClasses = nullptr;
  deferredFreeFontBlock(s.kernRightClasses);
  s.kernRightClasses = nullptr;
  deferredFreeFontBlock(s.ligaturePairs);
  s.ligaturePairs = nullptr;
  s.kernLigLoaded = false;
}

void SdCardFont::freeStyleMiniKern(PerStyle& s) {
  // [2026-10-26 跨核 UAF 修复] 同上, mini kern 三数组改走墓碑延迟释放。
  deferredFreeFontBlock(s.miniKernLeftClasses);
  s.miniKernLeftClasses = nullptr;
  deferredFreeFontBlock(s.miniKernRightClasses);
  s.miniKernRightClasses = nullptr;
  deferredFreeFontBlock(s.miniKernMatrix);
  s.miniKernMatrix = nullptr;
  s.miniKernLeftEntryCount = 0;
  s.miniKernRightEntryCount = 0;
  s.miniKernLeftClassCount = 0;
  s.miniKernRightClassCount = 0;
  s.miniKernLeftCapacity = 0;
  s.miniKernRightCapacity = 0;
  s.miniKernMatrixCapacity = 0;
}

void SdCardFont::freeStyleAll(PerStyle& s) {
  freeStyleMiniData(s);
  // [2026-10-26 跨核 UAF 修复] interval 表也是查找路径上的共享数据, 改走墓碑。
  deferredFreeFontBlock(s.fullIntervals);
  s.fullIntervals = nullptr;
  deferredFreeFontBlock(s.bmpIntervals);
  s.bmpIntervals = nullptr;
  s.intervalsAreBmp16 = false;
  freeStyleKernLigatureData(s);
  s.present = false;
}

// --- Global free/cleanup ---

void SdCardFont::freeAll() {
  clearOverflow();
  clearPersistentCache();
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    freeStyleAll(styles_[i]);
  }
  styleCount_ = 0;
  contentHash_ = 0;
  loaded_ = false;
}

// 【作用】关闭 overflow 按需装载的常驻文件句柄(幂等)。
// 【入参】无。
// 【返回值】无。
//   调用时机: clearOverflow()(其上游 clearCache/releaseRenderCache/freeAll 覆盖所有缓存清理与
//   析构路径)与 onGlyphMiss 装载失败兜底(失败后流状态不可信, 关掉下次 miss 重开自愈)。
void SdCardFont::closeOverflowFile() {
  if (overflowFileOpen_) {
    // 作用: HalFile::close() -> void, 释放 VFS 文件描述符与底层 SD 读句柄
    overflowFile_.close();
    overflowFileOpen_ = false;
  }
}

void SdCardFont::clearOverflow() {
  closeOverflowFile();  // [2026-10-21 冷装载提速] 缓存清空时同步释放常驻句柄(析构链亦经此)
  // [2026-10-26 跨核 UAF 修复] ring 槽位图可能正被另一核的 drawText 读取, 改走墓碑延迟释放。
  for (uint32_t i = 0; i < overflowCount_; i++) {
    deferredFreeFontBlock(overflow_[i].bitmap);
    overflow_[i].bitmap = nullptr;
    overflow_[i].bitmapCap = 0;  // [2026-10-27 槽内缓冲复用] 容量元数据一并清零
    overflow_[i].codepoint = 0;
  }
  overflowCount_ = 0;
  overflowNext_ = 0;
}

// --- Per-style kern/ligature ---

void SdCardFont::applyKernLigaturePointers(PerStyle& s, EpdFontData& data) const {
  // Kern data uses the per-page mini tables (renumbered class IDs). The full
  // kern matrix is never resident — see PerStyle::miniKernMatrix comment.
  data.kernLeftClasses = s.miniKernLeftClasses;
  data.kernRightClasses = s.miniKernRightClasses;
  data.kernMatrix = s.miniKernMatrix;
  data.kernLeftEntryCount = s.miniKernLeftEntryCount;
  data.kernRightEntryCount = s.miniKernRightEntryCount;
  data.kernLeftClassCount = s.miniKernLeftClassCount;
  data.kernRightClassCount = s.miniKernRightClassCount;
  // Ligatures are small (typically < 1KB) so they stay resident.
  data.ligaturePairs = s.ligaturePairs;
  data.ligaturePairCount = s.header.ligaturePairCount;
}

bool SdCardFont::loadStyleKernLigatureData(PerStyle& s) {
  if (s.kernLigLoaded) return true;
  bool hasKern = s.header.kernLeftEntryCount > 0;
  bool hasLig = s.header.ligaturePairCount > 0;
  if (!hasKern && !hasLig) {
    s.kernLigLoaded = true;
    return true;
  }

  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont for kern/lig: %s", filePath_);
    return false;
  }

  if (hasKern) {
    // Load only the small class-lookup tables (~3KB each). The full matrix
    // (~36KB contiguous for Literata) is built per-page from SD in
    // buildMiniKernMatrix().
    s.kernLeftClasses = new (std::nothrow) EpdKernClassEntry[s.header.kernLeftEntryCount];
    s.kernRightClasses = new (std::nothrow) EpdKernClassEntry[s.header.kernRightEntryCount];

    if (!s.kernLeftClasses || !s.kernRightClasses) {
      LOG_ERR("SDCF", "Failed to allocate kern classes (%u+%u bytes)", s.header.kernLeftEntryCount * 3u,
              s.header.kernRightEntryCount * 3u);
      freeStyleKernLigatureData(s);
      return false;
    }

    if (!file.seekSet(s.kernLeftFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek to kern data");
      freeStyleKernLigatureData(s);
      return false;
    }
    size_t leftSz = s.header.kernLeftEntryCount * sizeof(EpdKernClassEntry);
    size_t rightSz = s.header.kernRightEntryCount * sizeof(EpdKernClassEntry);
    if (file.read(reinterpret_cast<uint8_t*>(s.kernLeftClasses), leftSz) != static_cast<int>(leftSz) ||
        file.read(reinterpret_cast<uint8_t*>(s.kernRightClasses), rightSz) != static_cast<int>(rightSz)) {
      LOG_ERR("SDCF", "Failed to read kern classes");
      freeStyleKernLigatureData(s);
      return false;
    }
  }

  if (hasLig) {
    s.ligaturePairs = new (std::nothrow) EpdLigaturePair[s.header.ligaturePairCount];
    if (!s.ligaturePairs) {
      LOG_ERR("SDCF", "Failed to allocate ligature pairs");
      freeStyleKernLigatureData(s);
      return false;
    }
    if (!file.seekSet(s.ligatureFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek to ligature data");
      freeStyleKernLigatureData(s);
      return false;
    }
    size_t sz = s.header.ligaturePairCount * sizeof(EpdLigaturePair);
    if (file.read(reinterpret_cast<uint8_t*>(s.ligaturePairs), sz) != static_cast<int>(sz)) {
      LOG_ERR("SDCF", "Failed to read ligature pairs");
      freeStyleKernLigatureData(s);
      return false;
    }
  }

  s.kernLigLoaded = true;

  // Make ligatures visible to the stub (used when no mini data built yet).
  // Kern stays nullptr on the stub — it is only wired in miniData via
  // applyKernLigaturePointers() after buildMiniKernMatrix() runs.
  s.stubData.ligaturePairs = s.ligaturePairs;
  s.stubData.ligaturePairCount = s.header.ligaturePairCount;

  LOG_DBG("SDCF", "Kern classes + lig loaded: kernL=%u, kernR=%u, ligs=%u", s.header.kernLeftEntryCount,
          s.header.kernRightEntryCount, s.header.ligaturePairCount);
  return true;
}

// --- Per-page mini kern matrix ---

// Local copy of EpdFont.cpp's lookupKernClass (that one is file-static there).
// Returns the 1-based class ID for `cp`, or 0 if the codepoint has no kerning class.
static uint8_t miniLookupKernClass(const EpdKernClassEntry* entries, uint16_t count, uint32_t cp) {
  if (!entries || count == 0 || cp > 0xFFFF) return 0;
  const auto target = static_cast<uint16_t>(cp);
  const auto* end = entries + count;
  const auto it =
      std::lower_bound(entries, end, target, [](const EpdKernClassEntry& e, uint16_t v) { return e.codepoint < v; });
  return (it != end && it->codepoint == target) ? it->classId : 0;
}

// Build a small per-page kern matrix containing ONLY the (leftClass, rightClass)
// pairs reachable from codepoints in the current text. Class IDs are renumbered
// to a dense 1..N range so the resulting matrix is usedLeft × usedRight (typical
// Latin page: ~25×25 bytes) instead of the font's full ~180×200 (~36KB).
//
// Correctness: EpdFont::getKerning only touches `kernLeftClasses` /
// `kernRightClasses` / `kernMatrix` / the count fields — we swap all of them to
// the mini versions together in applyKernLigaturePointers, so a codepoint not
// on this page simply returns class 0 (no kerning), which was the pre-existing
// behavior for any codepoint outside the kern classes.
bool SdCardFont::buildMiniKernMatrix(PerStyle& s, const uint32_t* codepoints, uint32_t cpCount) {
  // No freeStyleMiniKern here: it zeroed the capacities, which forced the
  // ensureArrayCapacity calls below to reallocate every page and defeated the
  // buffer reuse. prewarmStyle is the only caller and the success path
  // overwrites the contents and all four counts, so keeping the buffers is
  // safe. The early returns zero the counts (buffers kept) so a page with no
  // applicable kern pairs kerns as none instead of through the previous
  // page's tables.
  const auto resetMiniKernCounts = [&s]() {
    s.miniKernLeftEntryCount = 0;
    s.miniKernRightEntryCount = 0;
    s.miniKernLeftClassCount = 0;
    s.miniKernRightClassCount = 0;
  };
  if (!s.kernLeftClasses || !s.kernRightClasses || s.header.kernLeftEntryCount == 0 ||
      s.header.kernRightEntryCount == 0) {
    resetMiniKernCounts();
    return true;  // font has no kern classes — nothing to build
  }

  // Step 1: mark used left/right classes via a 256-wide bitmap (class IDs are uint8_t).
  bool usedLeft[256] = {};
  bool usedRight[256] = {};
  for (uint32_t i = 0; i < cpCount; i++) {
    uint8_t lc = miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, codepoints[i]);
    if (lc) usedLeft[lc] = true;
    uint8_t rc = miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, codepoints[i]);
    if (rc) usedRight[rc] = true;
  }

  // Step 2: build renumber maps (oldClassId -> newClassId, 1-based) and
  // reverse maps (newClassId -> oldClassId) for the SD read step.
  uint8_t leftRenumber[256] = {};
  uint8_t rightRenumber[256] = {};
  uint8_t newToOldLeft[256] = {};
  uint8_t newToOldRight[256] = {};
  uint8_t numLeft = 0, numRight = 0;
  for (int i = 1; i < 256; i++) {
    if (usedLeft[i]) {
      numLeft++;
      leftRenumber[i] = numLeft;
      newToOldLeft[numLeft] = static_cast<uint8_t>(i);
    }
    if (usedRight[i]) {
      numRight++;
      rightRenumber[i] = numRight;
      newToOldRight[numRight] = static_cast<uint8_t>(i);
    }
  }
  if (numLeft == 0 || numRight == 0) {
    resetMiniKernCounts();
    return true;  // no kern pairs applicable on this page
  }

  // Step 3: count how many codepoint→classId entries the mini class tables need.
  // Each resident class table has one entry per kerned codepoint in the page.
  uint16_t miniLeftCount = 0;
  uint16_t miniRightCount = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    if (miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, codepoints[i]) != 0) miniLeftCount++;
    if (miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, codepoints[i]) != 0) miniRightCount++;
  }

  // Step 4: size the three mini buffers (reused across pages when they fit; the
  // per-page sizes vary by a few entries, which as free+realloc churn was punching
  // non-coalescing holes in the heap every page turn).
  const uint32_t matrixBytes = static_cast<uint32_t>(numLeft) * numRight;
  if (!ensureArrayCapacity(s.miniKernLeftClasses, s.miniKernLeftCapacity, miniLeftCount) ||
      !ensureArrayCapacity(s.miniKernRightClasses, s.miniKernRightCapacity, miniRightCount) ||
      !ensureArrayCapacity(s.miniKernMatrix, s.miniKernMatrixCapacity, matrixBytes)) {
    LOG_ERR("SDCF", "Failed to allocate mini kern (%u+%u+%u bytes)", miniLeftCount * 3u, miniRightCount * 3u,
            matrixBytes);
    freeStyleMiniKern(s);
    return false;
  }

  // Step 5: populate mini class tables. `codepoints` is already sorted (see
  // prewarm()) so the output is sorted by codepoint — required for binary
  // search in lookupKernClass during render.
  uint16_t lIdx = 0, rIdx = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    uint32_t cp = codepoints[i];
    if (cp > 0xFFFF) continue;  // kern class entries are uint16_t
    uint8_t lc = miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, cp);
    if (lc) {
      s.miniKernLeftClasses[lIdx].codepoint = static_cast<uint16_t>(cp);
      s.miniKernLeftClasses[lIdx].classId = leftRenumber[lc];
      lIdx++;
    }
    uint8_t rc = miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, cp);
    if (rc) {
      s.miniKernRightClasses[rIdx].codepoint = static_cast<uint16_t>(cp);
      s.miniKernRightClasses[rIdx].classId = rightRenumber[rc];
      rIdx++;
    }
  }

  // Step 6: read the full matrix's rows for each used left class, keep only
  // columns for used right classes. One SD seek + one read per used left class;
  // a row is kernRightClassCount bytes (~200 for Literata).
  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont for mini kern: %s", filePath_);
    freeStyleMiniKern(s);
    return false;
  }

  std::unique_ptr<int8_t[]> rowBuf(new (std::nothrow) int8_t[s.header.kernRightClassCount]);
  if (!rowBuf) {
    LOG_ERR("SDCF", "Failed to allocate row buffer (%u bytes)", s.header.kernRightClassCount);
    freeStyleMiniKern(s);
    return false;
  }

  for (uint8_t newL = 1; newL <= numLeft; newL++) {
    // 作用: 喂 loopTask TWDT —— 本循环逐行 seekSet+read kern 矩阵(每行 kernRightClassCount≈200B),
    //       numLeft 最多 255 行。prewarmStyle 末尾(非 metadataOnly 时)会调用本函数, 是跳转冷页
    //       排版渲染链路的一环; 行循环本身不喂狗时, 与前后两段 SD 循环累计可超 5s → TWDT。
    //       每 16 行喂一次, 与 prewarmStyle 两循环同款节流。
    if ((newL & 0x0F) == 0) resetTaskWatchdogIfSubscribed();
    const uint8_t oldL = newToOldLeft[newL];
    const uint32_t rowFileOff = s.kernMatrixFileOffset + (oldL - 1u) * s.header.kernRightClassCount;
    if (!file.seekSet(rowFileOff)) {
      LOG_ERR("SDCF", "Failed to seek to kern row %u", oldL);
      freeStyleMiniKern(s);
      return false;
    }
    if (file.read(reinterpret_cast<uint8_t*>(rowBuf.get()), s.header.kernRightClassCount) !=
        static_cast<int>(s.header.kernRightClassCount)) {
      LOG_ERR("SDCF", "Failed to read kern row %u", oldL);
      freeStyleMiniKern(s);
      return false;
    }
    int8_t* miniRow = s.miniKernMatrix + (newL - 1u) * numRight;
    for (uint8_t newR = 1; newR <= numRight; newR++) {
      miniRow[newR - 1] = rowBuf[newToOldRight[newR] - 1u];
    }
  }

  s.miniKernLeftEntryCount = lIdx;
  s.miniKernRightEntryCount = rIdx;
  s.miniKernLeftClassCount = numLeft;
  s.miniKernRightClassCount = numRight;

  LOG_DBG("SDCF", "Built mini kern: %u×%u matrix (%u bytes, full was %u×%u = %u bytes)", numLeft, numRight, matrixBytes,
          s.header.kernLeftClassCount, s.header.kernRightClassCount,
          static_cast<uint32_t>(s.header.kernLeftClassCount) * s.header.kernRightClassCount);
  return true;
}

// --- Glyph miss callback ---

void SdCardFont::applyGlyphMissCallback(uint8_t styleIdx) {
  overflowCtx_[styleIdx].self = this;
  overflowCtx_[styleIdx].styleIdx = styleIdx;

  auto& s = styles_[styleIdx];
  s.stubData.glyphMissHandler = &SdCardFont::onGlyphMiss;
  s.stubData.glyphMissCtx = &overflowCtx_[styleIdx];
  s.stubData.coverageHandler = &SdCardFont::onCoverageQuery;
}

bool SdCardFont::onCoverageQuery(void* ctx, const uint32_t codepoint) {
  const auto* octx = static_cast<OverflowContext*>(ctx);
  const PerStyle& s = octx->self->styles_[octx->styleIdx];
  if (!s.fullIntervals && !s.bmpIntervals) return false;  // coverage index freed/never loaded
  return octx->self->findGlobalGlyphIndex(s, codepoint) >= 0;
}

// --- Compute per-style file offsets from a base data offset ---

void SdCardFont::computeStyleFileOffsets(PerStyle& s, uint32_t baseOffset) {
  s.intervalsFileOffset = baseOffset;
  s.glyphsFileOffset = s.intervalsFileOffset + s.header.intervalCount * sizeof(EpdUnicodeInterval);
  s.kernLeftFileOffset = s.glyphsFileOffset + s.header.glyphCount * sizeof(EpdGlyph);
  s.kernRightFileOffset = s.kernLeftFileOffset + s.header.kernLeftEntryCount * sizeof(EpdKernClassEntry);
  s.kernMatrixFileOffset = s.kernRightFileOffset + s.header.kernRightEntryCount * sizeof(EpdKernClassEntry);
  s.ligatureFileOffset =
      s.kernMatrixFileOffset + static_cast<uint32_t>(s.header.kernLeftClassCount) * s.header.kernRightClassCount;
  s.bitmapFileOffset = s.ligatureFileOffset + s.header.ligaturePairCount * sizeof(EpdLigaturePair);
}

// --- Load ---

bool SdCardFont::load(const char* path) {
  freeAll();
  if (strlen(path) >= sizeof(filePath_)) {
    LOG_ERR("SDCF", "Path too long (%zu bytes, max %zu)", strlen(path), sizeof(filePath_) - 1);
    return false;
  }
  strncpy(filePath_, path, sizeof(filePath_) - 1);
  filePath_[sizeof(filePath_) - 1] = '\0';

  HalFile file;
  if (!Storage.openFileForRead("SDCF", path, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont: %s", path);
    return false;
  }

  return loadFrom(file);
}

bool SdCardFont::loadBundle(const char* path, uint8_t pointSize) {
  freeAll();
  if (strlen(path) >= sizeof(filePath_)) {
    LOG_ERR("SDCF", "Path too long (%zu bytes, max %zu)", strlen(path), sizeof(filePath_) - 1);
    return false;
  }
  strncpy(filePath_, path, sizeof(filePath_) - 1);
  filePath_[sizeof(filePath_) - 1] = '\0';

  HalFile file;
  if (!Storage.openFileForRead("SDCF", path, file)) {
    LOG_ERR("SDCF", "Failed to open .font bundle: %s", path);
    return false;
  }

  // Read and validate bundle header (see constants block above for the layout).
  uint8_t bundleHdr[CPBUNDLE_HEADER_SIZE];
  if (file.read(bundleHdr, CPBUNDLE_HEADER_SIZE) != CPBUNDLE_HEADER_SIZE) {
    LOG_ERR("SDCF", "Failed to read bundle header");
    return false;
  }
  if (memcmp(bundleHdr, CPBUNDLE_MAGIC, 8) != 0) {
    LOG_ERR("SDCF", "Invalid bundle magic bytes");
    return false;
  }
  const uint16_t bundleVersion = readU16(bundleHdr + 8);
  if (bundleVersion != CPBUNDLE_VERSION) {
    LOG_ERR("SDCF", "Unsupported bundle version: %u (expected %u)", bundleVersion, CPBUNDLE_VERSION);
    return false;
  }
  const uint16_t sizeCount = readU16(bundleHdr + 10);
  if (sizeCount == 0 || sizeCount > CPBUNDLE_MAX_SIZES) {
    LOG_ERR("SDCF", "Invalid bundle size count: %u", sizeCount);
    return false;
  }

  // Size TOC: locate the requested pointSize's section base.
  uint32_t sectionBase = 0;
  bool found = false;
  for (uint16_t i = 0; i < sizeCount; i++) {
    uint8_t toc[CPBUNDLE_TOC_ENTRY_SIZE];
    if (file.read(toc, CPBUNDLE_TOC_ENTRY_SIZE) != CPBUNDLE_TOC_ENTRY_SIZE) {
      LOG_ERR("SDCF", "Failed to read bundle size TOC entry %u", i);
      return false;
    }
    const uint8_t size = toc[0];
    const uint32_t base = readU32(toc + 4);
    if (size == pointSize && base != 0) {
      sectionBase = base;
      found = true;
      break;
    }
  }
  if (!found) {
    LOG_ERR("SDCF", "Bundle has no size %u section: %s", pointSize, path);
    return false;
  }
  if (!file.seekSet(sectionBase)) {
    LOG_ERR("SDCF", "Failed to seek to size %u section at %u", pointSize, sectionBase);
    return false;
  }

  // From here on, the size section is a byte-exact v4 payload whose style TOC
  // dataOffsets are absolute in the bundle, so the shared v4 core works as-is.
  return loadFrom(file);
}

bool SdCardFont::loadFrom(HalFile& file) {
  // Read and validate global header
  uint8_t headerBuf[HEADER_SIZE];
  if (file.read(headerBuf, HEADER_SIZE) != HEADER_SIZE) {
    LOG_ERR("SDCF", "Failed to read header");
    return false;
  }

  if (memcmp(headerBuf, CPFONT_MAGIC, 8) != 0) {
    LOG_ERR("SDCF", "Invalid magic bytes");
    return false;
  }

  uint16_t fileVersion = readU16(headerBuf + 8);
  if (fileVersion != CPFONT_VERSION) {
    LOG_ERR("SDCF", "Unsupported version: %u (expected %u)", fileVersion, CPFONT_VERSION);
    return false;
  }

  // Begin content hash: accumulate global header
  uint32_t hash = fnv1a(headerBuf, HEADER_SIZE);

  bool is2Bit = (readU16(headerBuf + 10) & 1) != 0;

  uint8_t styleCount = headerBuf[12];
  if (styleCount == 0 || styleCount > MAX_STYLES) {
    LOG_ERR("SDCF", "Invalid style count: %u", styleCount);
    return false;
  }

  // Read style TOC
  for (uint8_t i = 0; i < styleCount; i++) {
    uint8_t tocBuf[STYLE_TOC_ENTRY_SIZE];
    if (file.read(tocBuf, STYLE_TOC_ENTRY_SIZE) != STYLE_TOC_ENTRY_SIZE) {
      LOG_ERR("SDCF", "Failed to read style TOC entry %u", i);
      freeAll();
      return false;
    }

    // Accumulate TOC entry into content hash
    hash = fnv1a(tocBuf, STYLE_TOC_ENTRY_SIZE, hash);

    uint8_t styleId = tocBuf[0];
    if (styleId >= MAX_STYLES) {
      LOG_ERR("SDCF", "Invalid styleId %u in TOC", styleId);
      file.close();
      freeAll();
      return false;
    }

    auto& s = styles_[styleId];
    s.present = true;
    s.header.intervalCount = readU32(tocBuf + 4);
    s.header.glyphCount = readU32(tocBuf + 8);
    s.header.advanceY = tocBuf[12];
    s.header.ascender = readI16(tocBuf + 13);
    s.header.descender = readI16(tocBuf + 15);
    s.header.kernLeftEntryCount = readU16(tocBuf + 17);
    s.header.kernRightEntryCount = readU16(tocBuf + 19);
    s.header.kernLeftClassCount = tocBuf[21];
    s.header.kernRightClassCount = tocBuf[22];
    s.header.ligaturePairCount = tocBuf[23];
    s.header.is2Bit = is2Bit;

    // Sanity-check counts to reject malformed files before allocating.
    // Kern class counts are uint8 (bounded by type). Entry counts are uint16
    // but in practice a sane font has far fewer than 4096 per-side kern entries.
    static constexpr uint32_t MAX_INTERVALS = 4096;
    static constexpr uint32_t MAX_GLYPHS = 65536;
    static constexpr uint32_t MAX_KERN_ENTRIES = 4096;
    if (s.header.intervalCount > MAX_INTERVALS || s.header.glyphCount > MAX_GLYPHS ||
        s.header.kernLeftEntryCount > MAX_KERN_ENTRIES || s.header.kernRightEntryCount > MAX_KERN_ENTRIES) {
      LOG_ERR("SDCF", "Style %u: unreasonable counts (iv=%u, gl=%u, kL=%u, kR=%u)", styleId, s.header.intervalCount,
              s.header.glyphCount, s.header.kernLeftEntryCount, s.header.kernRightEntryCount);
      file.close();
      freeAll();
      return false;
    }

    uint32_t dataOffset = readU32(tocBuf + 24);
    computeStyleFileOffsets(s, dataOffset);
  }

  styleCount_ = styleCount;
  contentHash_ = hash;

  // Load full intervals into RAM for each present style. BMP-only fonts with
  // fewer than 65536 glyphs use a compact 6-byte interval table instead of the
  // on-disk 12-byte table; large sparse CJK subsets otherwise keep tens of KB
  // of always-resident heap just for lookup metadata.
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    auto& s = styles_[i];
    if (!s.present) continue;

    if (!file.seekSet(s.intervalsFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek to intervals for style %u", i);
      freeAll();
      return false;
    }

    // Validate interval contents before any later code (findGlobalGlyphIndex,
    // glyph reads) trusts them. A malformed file could otherwise drive
    // out-of-range glyph indices into bogus on-disk reads.
    bool canUseBmp16 = s.header.glyphCount <= UINT16_MAX;
    uint32_t expectedOffset = 0;
    uint32_t prevLast = 0;
    EpdUnicodeInterval iv{};
    for (uint32_t j = 0; j < s.header.intervalCount; ++j) {
      if (file.read(reinterpret_cast<uint8_t*>(&iv), sizeof(iv)) != sizeof(iv)) {
        LOG_ERR("SDCF", "Failed to read interval %u for style %u", j, i);
        freeAll();
        return false;
      }
      if (iv.first > iv.last) {
        LOG_ERR("SDCF", "Style %u: invalid interval %u (first 0x%lX > last 0x%lX)", i, j,
                static_cast<unsigned long>(iv.first), static_cast<unsigned long>(iv.last));
        file.close();
        freeAll();
        return false;
      }
      const uint32_t span = iv.last - iv.first + 1;
      const bool overlapsPrev = (j > 0 && iv.first <= prevLast);
      const bool spanTooBig = (span > s.header.glyphCount);
      const bool offsetMismatch = (iv.offset != expectedOffset);
      const bool offsetOverruns = (iv.offset > s.header.glyphCount - span);
      if (overlapsPrev || spanTooBig || offsetMismatch || offsetOverruns) {
        LOG_ERR("SDCF", "Style %u: invalid interval layout at %u (overlap=%d span=%u offMis=%d offOver=%d)", i, j,
                overlapsPrev, span, offsetMismatch, offsetOverruns);
        file.close();
        freeAll();
        return false;
      }
      if (iv.first > UINT16_MAX || iv.last > UINT16_MAX || iv.offset > UINT16_MAX) {
        canUseBmp16 = false;
      }
      expectedOffset += span;
      prevLast = iv.last;
    }

    if (!file.seekSet(s.intervalsFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek back to intervals for style %u", i);
      freeAll();
      return false;
    }

    if (canUseBmp16) {
      s.bmpIntervals = new (std::nothrow) PerStyle::BmpInterval16[s.header.intervalCount];
      if (!s.bmpIntervals) {
        LOG_ERR("SDCF", "Failed to allocate compact intervals for style %u", i);
        freeAll();
        return false;
      }
      for (uint32_t j = 0; j < s.header.intervalCount; ++j) {
        if (file.read(reinterpret_cast<uint8_t*>(&iv), sizeof(iv)) != sizeof(iv)) {
          LOG_ERR("SDCF", "Failed to read compact interval %u for style %u", j, i);
          freeAll();
          return false;
        }
        s.bmpIntervals[j] = {static_cast<uint16_t>(iv.first), static_cast<uint16_t>(iv.last),
                             static_cast<uint16_t>(iv.offset)};
      }
      s.intervalsAreBmp16 = true;
    } else {
      s.fullIntervals = new (std::nothrow) EpdUnicodeInterval[s.header.intervalCount];
      if (!s.fullIntervals) {
        LOG_ERR("SDCF", "Failed to allocate %u intervals for style %u", s.header.intervalCount, i);
        freeAll();
        return false;
      }
      size_t intervalsBytes = s.header.intervalCount * sizeof(EpdUnicodeInterval);
      if (file.read(reinterpret_cast<uint8_t*>(s.fullIntervals), intervalsBytes) != static_cast<int>(intervalsBytes)) {
        LOG_ERR("SDCF", "Failed to read intervals for style %u", i);
        freeAll();
        return false;
      }
    }

    // Initialize stub data
    memset(&s.stubData, 0, sizeof(s.stubData));
    s.stubData.advanceY = s.header.advanceY;
    s.stubData.ascender = s.header.ascender;
    s.stubData.descender = s.header.descender;
    s.stubData.is2Bit = s.header.is2Bit;

    s.epdFont.data = &s.stubData;
    applyGlyphMissCallback(i);
  }

  loaded_ = true;

  // 作用: 字体加载后尝试从 SD 恢复 advance 表缓存; 命中则后续 rebuildIndex(改 orientation/边距等)直接复用, 不再从 .cpfont 重读
  // [UI-only 轻量缓存] 轻量实例(setLightAdvanceCache 降过容量)跳过恢复: 恢复会把 492 条
  //   常用字灌进表并触发 merge scratch 分配 —— 对只画几十个字的 UI-only 页面纯属浪费
  //   (实测单实例 15.1KB 的大头); UI-only 页面按需 SD 读几十次 ≈百 ms 级, 可接受。
  if (advanceCacheLimit_ < ADVANCE_CACHE_LIMIT) {
    LOG_DBG("SDCF", "light advance cache (%u) — skip advance cache restore", (unsigned)advanceCacheLimit_);
  } else {
    loadAdvanceCache();
  }

  LOG_DBG("SDCF", "Loaded: %s (v%u, %u styles)", filePath_, CPFONT_VERSION, styleCount_);
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!styles_[i].present) continue;
    const auto& h = styles_[i].header;
    LOG_DBG("SDCF", "  style[%u]: %u intervals, %u glyphs, advY=%u, asc=%d, desc=%d, kernL=%u, kernR=%u, ligs=%u", i,
            h.intervalCount, h.glyphCount, h.advanceY, h.ascender, h.descender, h.kernLeftEntryCount,
            h.kernRightEntryCount, h.ligaturePairCount);
  }
  return true;
}

// --- Codepoint lookup ---

int32_t SdCardFont::findGlobalGlyphIndex(const PerStyle& s, uint32_t codepoint) const {
  int left = 0;
  int right = static_cast<int>(s.header.intervalCount) - 1;
  while (left <= right) {
    int mid = left + (right - left) / 2;
    const uint32_t first = s.intervalsAreBmp16 ? s.bmpIntervals[mid].first : s.fullIntervals[mid].first;
    const uint32_t last = s.intervalsAreBmp16 ? s.bmpIntervals[mid].last : s.fullIntervals[mid].last;
    if (codepoint < first) {
      right = mid - 1;
    } else if (codepoint > last) {
      left = mid + 1;
    } else {
      const uint32_t offset = s.intervalsAreBmp16 ? s.bmpIntervals[mid].offset : s.fullIntervals[mid].offset;
      return static_cast<int32_t>(offset + (codepoint - first));
    }
  }
  return -1;
}

// --- Prewarm ---

int SdCardFont::prewarm(const char* utf8Text, uint8_t styleMask, bool metadataOnly) {
  if (!loaded_) return -1;
  styleMask = resolveStyleMask(styleMask);
  if (styleMask == 0) return 0;

  unsigned long startMs = millis();

  // Step 1: Extract unique codepoints from UTF-8 text (shared across all styles).
  // Dedup uses O(n^2) linear scan — worst case is MAX_PAGE_GLYPHS (512) unique codepoints
  // = ~131K comparisons, but in practice pages contain far fewer unique codepoints so the
  // actual cost is much lower. This is dwarfed by SD I/O that follows. Alternatives (hash
  // set, bitmap) exceed the 256-byte stack limit or add template bloat.
  // Heap-allocated: MAX_PAGE_GLYPHS * 4 = 2048 bytes, too large for stack (limit < 256 bytes)
  std::unique_ptr<uint32_t[]> codepoints(new (std::nothrow) uint32_t[MAX_PAGE_GLYPHS]);
  if (!codepoints) {
    LOG_ERR("SDCF", "Failed to allocate codepoint buffer (%u bytes)", MAX_PAGE_GLYPHS * 4);
    return -1;
  }
  uint32_t cpCount = 0;

  const unsigned char* p = reinterpret_cast<const unsigned char*>(utf8Text);
  while (*p && cpCount < MAX_PAGE_GLYPHS) {
    uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;

    bool found = false;
    for (uint32_t i = 0; i < cpCount; i++) {
      if (codepoints[i] == cp) {
        found = true;
        break;
      }
    }
    if (!found) {
      codepoints[cpCount++] = cp;
    }
  }

  // Always include the replacement character
  {
    bool hasReplacement = false;
    for (uint32_t i = 0; i < cpCount; i++) {
      if (codepoints[i] == REPLACEMENT_GLYPH) {
        hasReplacement = true;
        break;
      }
    }
    if (!hasReplacement && cpCount < MAX_PAGE_GLYPHS) {
      codepoints[cpCount++] = REPLACEMENT_GLYPH;
    }
  }

  // Add ligature output codepoints from all styles being prewarmed.
  // Skip during metadata-only prewarm (layout measurement) to avoid loading
  // kern/lig data for all styles upfront (~22KB per style). Kern/lig is
  // loaded per-style in prewarmStyle() during the full render prewarm instead.
  if (!metadataOnly) {
    for (uint8_t si = 0; si < MAX_STYLES; si++) {
      if (!(styleMask & (1 << si)) || !styles_[si].present) continue;
      auto& s = styles_[si];

      loadStyleKernLigatureData(s);
      if (s.ligaturePairs && s.header.ligaturePairCount > 0) {
        for (uint8_t li = 0; li < s.header.ligaturePairCount && cpCount < MAX_PAGE_GLYPHS; li++) {
          uint32_t leftCp = s.ligaturePairs[li].pair >> 16;
          uint32_t rightCp = s.ligaturePairs[li].pair & 0xFFFF;
          uint32_t outCp = s.ligaturePairs[li].ligatureCp;

          bool hasLeft = false, hasRight = false;
          for (uint32_t i = 0; i < cpCount; i++) {
            if (codepoints[i] == leftCp) hasLeft = true;
            if (codepoints[i] == rightCp) hasRight = true;
            if (hasLeft && hasRight) break;
          }
          if (!hasLeft || !hasRight) continue;

          bool hasOut = false;
          for (uint32_t i = 0; i < cpCount; i++) {
            if (codepoints[i] == outCp) {
              hasOut = true;
              break;
            }
          }
          if (!hasOut) {
            codepoints[cpCount++] = outCp;
          }
        }
      }
    }
  }

  // Sort codepoints for ordered interval building
  std::sort(codepoints.get(), codepoints.get() + cpCount);

  // Prewarm each requested style
  int totalMissed = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (!(styleMask & (1 << si)) || !styles_[si].present) continue;
    totalMissed += prewarmStyle(si, codepoints.get(), cpCount, metadataOnly);
  }

  stats_.prewarmTotalMs = millis() - startMs;
  return totalMissed;
}

int SdCardFont::prewarmStyle(uint8_t styleIdx, const uint32_t* codepoints, uint32_t cpCount, bool metadataOnly) {
  auto& s = styles_[styleIdx];

  // [2026-10-27 SD 失败熔断] 冷却期内不进 SD 重建路径(否则每页 prewarm 都白扫一遍再开一次文件)。
  //   仅拦"需要 SD I/O"的重建; 下方纯内存的 idle-prewarm 命中检查照常走(命中则根本到不了这)。
  if (sdCooldownActive()) {
    return static_cast<int>(cpCount);  // 全部记 miss, 绘制路径同样被冷却闸拦住, 不产生 SD 流量
  }

  // Idle-prewarm hit: mini data persists across PrewarmScopes (resetStyleMiniData
  // keeps it), so when the previous scope -- typically the idle prewarm of this
  // exact page -- already loaded every requested codepoint the font covers, this
  // page needs zero SD reads. A mini built metadata-only cannot serve a full
  // request (no bitmaps). Any uncovered codepoint falls through to the rebuild.
  if (s.miniGlyphCount > 0 && !(s.miniMetadataOnly && !metadataOnly)) {
    bool covered = true;
    int missedInMini = 0;
    for (uint32_t i = 0; i < cpCount && covered; i++) {
      const uint32_t cp = codepoints[i];
      bool inMini = false;
      for (uint32_t iv = 0; iv < s.miniIntervalCount; iv++) {
        if (cp < s.miniIntervals[iv].first) break;  // intervals sorted ascending
        if (cp <= s.miniIntervals[iv].last) {
          inMini = true;
          break;
        }
      }
      if (inMini) continue;
      if (findGlobalGlyphIndex(s, cp) < 0) {
        missedInMini++;  // not in font coverage: the rebuild couldn't load it either
      } else {
        covered = false;
      }
    }
    if (covered) {
      return missedInMini;
    }
  }

  // Map codepoints to global glyph indices for this style
  struct CpGlyphMapping {
    uint32_t codepoint;
    int32_t globalIndex;
  };
  CpGlyphMapping* mappings = new (std::nothrow) CpGlyphMapping[cpCount];
  if (!mappings) {
    LOG_ERR("SDCF", "Failed to allocate mapping array for style %u", styleIdx);
    return static_cast<int>(cpCount);
  }

  uint32_t validCount = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    int32_t idx = findGlobalGlyphIndex(s, codepoints[i]);
    if (idx >= 0) {
      mappings[validCount].codepoint = codepoints[i];
      mappings[validCount].globalIndex = idx;
      validCount++;
    }
  }
  int missed = static_cast<int>(cpCount - validCount);

  if (validCount == 0) {
    freeStyleMiniData(s);
    delete[] mappings;
    s.epdFont.data = &s.stubData;
    return missed;
  }

  // [2026-10-27 按堆截断 v2·精确制] 绘制态 mini 位图是一整块连续内存(totalBitmapSize): 中文密集页
  //   100~150 字形 ≈ 20KB, 而阅读稳态 largest 仅 7~11KB(《阮陈恩静》2026-10-27 实测 [9032]) →
  //   v1 估算制(160B/字形 + 6KB 余量)偏保守; v2 改【精确制】: 元数据读完(每字形位图大小已知)后
  //   按页实际用量贪心保留前缀(见下方 totalBitmapSize 处), 预算只留 2KB 机动 —— 同样堆况下
  //   mini 覆盖数比估算制多 ~40%, 且不可能再出现"分配失败清缓存"。
  //   此处只留"绝望闸": largest < 3KB 时连小数组+元数据读取都不划算 → 整页放弃, 全走 overflow。
  if (!metadataOnly && heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 3072u) {
    LOG_DBG("SDCF", "Prewarm: heap too low (largest<3KB), skip mini rebuild -> overflow only");
    freeStyleMiniData(s);
    delete[] mappings;
    s.epdFont.data = &s.stubData;
    return missed + static_cast<int>(validCount);
  }

  // Build mini intervals —— [2026-10-27 v2] 挪到元数据读取+精确截断【之后】构建:
  //   截断只改 validCount(见下方 totalBitmapSize 处), 区间必须按最终覆盖数生成。
  //   重置状态仍在此处(fall back to stub until rebuild completes, keep-if-fits 复用旧缓冲)。
  s.miniIntervalCount = 0;
  s.miniGlyphCount = 0;
  s.miniKernLeftEntryCount = 0;
  s.miniKernRightEntryCount = 0;
  s.miniKernLeftClassCount = 0;
  s.miniKernRightClassCount = 0;
  memset(&s.miniData, 0, sizeof(s.miniData));
  s.epdFont.data = &s.stubData;

  // Mini glyph array (reused across pages when it fits)
  if (!ensureArrayCapacity(s.miniGlyphs, s.miniGlyphCapacity, validCount)) {
    LOG_ERR("SDCF", "Failed to allocate mini glyphs for style %u", styleIdx);
    delete[] mappings;
    freeStyleMiniData(s);
    return static_cast<int>(cpCount);
  }
  s.miniGlyphCount = validCount;

  // Build sorted read order for sequential I/O
  uint32_t* readOrder = new (std::nothrow) uint32_t[validCount];
  if (!readOrder) {
    LOG_ERR("SDCF", "Failed to allocate read order for style %u", styleIdx);
    delete[] mappings;
    freeStyleMiniData(s);
    return static_cast<int>(cpCount);
  }
  for (uint32_t i = 0; i < validCount; i++) readOrder[i] = i;
  std::sort(readOrder, readOrder + validCount,
            [&](uint32_t a, uint32_t b) { return mappings[a].globalIndex < mappings[b].globalIndex; });

  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to reopen .cpfont for prewarm (style %u)", styleIdx);
    sdNoteFailure("prewarm-open");  // [2026-10-27 熔断] 计入连续失败
    delete[] readOrder;
    delete[] mappings;
    freeStyleMiniData(s);
    return static_cast<int>(cpCount);
  }

  unsigned long sdStart = millis();
  uint32_t seekCount = 0;

  // Read glyph metadata. lastReadIndex tracks sequential reads to skip redundant
  // seeks; INT32_MIN guarantees the first iteration always seeks to the correct
  // offset (otherwise when gIdx == 0, the "gIdx != lastReadIndex + 1" check would
  // be false and we'd read from the file's current position — the header — which
  // decodes to a garbage EpdGlyph with a massive advanceX, inflating any word
  // containing that codepoint beyond page width).
  int32_t lastReadIndex = INT32_MIN;
  for (uint32_t i = 0; i < validCount; i++) {
    // 作用: 喂 loopTask TWDT —— 本循环对 validCount 个字形逐个 seekSet+read(每次 16B 元数据)。
    //       跳转到远页时 mini 缓存全冷(旧页码位覆盖不了新页), 会触发全量重建: 中文整页常有 300~500 个
    //       不重复字形, 累计 SD 读取可远超 5s; 本函数运行在 loopTask 上且不返回 loop(), 看门狗无人喂
    //       → TWDT panic(2026-09-18 跳转 156 页实测复现)。每 16 次读喂一次, 与 1443 行同款节流。
    if ((i & 0xF) == 0) resetTaskWatchdogIfSubscribed();  // 签名: resetTaskWatchdogIfSubscribed(void) -> void(仅当前任务已订阅 TWDT 才喂)
    uint32_t mapIdx = readOrder[i];
    int32_t gIdx = mappings[mapIdx].globalIndex;

    uint32_t fileOff = s.glyphsFileOffset + static_cast<uint32_t>(gIdx) * sizeof(EpdGlyph);
    if (gIdx != lastReadIndex + 1) {
      if (!file.seekSet(fileOff)) {
        LOG_ERR("SDCF", "Prewarm: failed to seek to glyph %d (style %u)", gIdx, styleIdx);
        file.close();
        delete[] readOrder;
        delete[] mappings;
        freeStyleMiniData(s);
        return static_cast<int>(cpCount);
      }
      seekCount++;
    }
    if (file.read(reinterpret_cast<uint8_t*>(&s.miniGlyphs[mapIdx]), sizeof(EpdGlyph)) != sizeof(EpdGlyph)) {
      LOG_ERR("SDCF", "Prewarm: short glyph read (style %u, glyph %d)", styleIdx, gIdx);
      delete[] readOrder;
      delete[] mappings;
      freeStyleMiniData(s);
      return static_cast<int>(cpCount);
    }
    lastReadIndex = gIdx;
  }

  uint32_t totalBitmapSize = 0;

  if (!metadataOnly) {
    // [2026-10-27 精确截断 + 绝对上限 v3][v4 边距修正] 元数据已读全 → 每字形位图大小
    //   (miniGlyphs[i].dataLength)已知, 按【页实际用量】贪心保留: mappings 前缀 =
    //   文本出现顺序, 累计位图 ≤ 预算即保留。
    //   预算 = min(largest − 8KB, 16KB 上限):
    //     - 边距(2KB→6KB→8KB 三次实测修正): 装完后必须给 SdFat 留的连续块余量。
    //       2KB: arena 吃完后 largest 3~5KB, SdFat FAT 项链/目录缓冲 + TXT 8KB chunkBuf
    //       拿不到连续块 → read -1 / seek 失败连环(2026-10-27《良陈美锦》实测)。
    //       6KB: 装完后 largest 恒 ≈7156B —— 【正好卡在 SD 成败刀刃上】(《阮陈恩静》
    //       2026-10-27 v11 log: p2/p3 在 7156 时 77+63 字全成功, p4/p5 同样 7156 却
    //       16 连败进冷却; 同值一半成功一半失败 = 走钢丝)。advance merge 重试/TXT
    //       read -1 重试/白刷 880ms(minFree 6.0K) 等并发挤压随时把它推下去。
    //       8KB: 装完后 largest ≈9K+, 离开悬崖边; 代价 mini 少覆盖 ~5 字, 多 ~10 次
    //       overflow 装载(+~30ms/页, largest 健康时全部成功)。
    //     - 绝对上限 16KB(kPrewarmBitmapBudgetCap): 高堆时刻(开书/大 reap 后)封顶。
    //   截掉的字形计入 missed(FCM 统计口径不变), 由 overflow 按需装载。
    const size_t largestNow = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    // 8KB 边距: 装完后给 SdFat(FAT 项链/目录缓冲) + TXT chunkBuf + advance staging 留连续块余量
    const size_t budgetMargin = (largestNow > 8192u) ? (largestNow - 8192u) : 0;
    size_t bitmapBudget = (budgetMargin > kPrewarmBitmapBudgetCap)
                              ? kPrewarmBitmapBudgetCap : budgetMargin;
    // [2026-10-27 v6 FIFO 常驻] 已有常驻位图块 → 预算直接取【常驻容量】:
    //   ensureArrayCapacity 见 totalBitmapSize ≤ capacity 会原地复用, 零分配零搅动,
    //   无需再向 largest 伸手(largest 低不再是问题——不分配就不挤堆)。
    //   配合 MINI_RETAIN_MIN_FREE_HEAP_READING 降到 8KB, 块一旦建立便跨页稳定,
    //   即「保留在 mini 缓存, FIFO 重建」。扩容回退: capacity < 页需求且 largest 充裕时,
    //   下一页按 largest 预算自然扩容一次(ensureArrayCapacity keep-if-fits)。
    if (s.miniBitmap != nullptr && s.miniBitmapCapacity > bitmapBudget) {
      bitmapBudget = s.miniBitmapCapacity;
    }
    uint32_t totalAll = 0;
    for (uint32_t i = 0; i < validCount; i++) totalAll += s.miniGlyphs[i].dataLength;
    if (totalAll > bitmapBudget) {
      uint32_t keep = 0;
      uint32_t acc = 0;
      while (keep < validCount && acc + s.miniGlyphs[keep].dataLength <= bitmapBudget) {
        acc += s.miniGlyphs[keep].dataLength;
        keep++;
      }
      if (keep == 0) {
        // 连一个字形都装不下: 本页放弃重建, 全走 overflow(与绝望闸同款收尾)
        LOG_DBG("SDCF", "Prewarm: heap can't fit smallest glyph (largest=%uB, need %uB) -> overflow only",
                (unsigned)largestNow, (unsigned)totalAll);
        file.close();
        freeStyleMiniData(s);
        delete[] readOrder;
        delete[] mappings;
        s.epdFont.data = &s.stubData;
        return missed + static_cast<int>(validCount);
      }
      LOG_DBG("SDCF", "Prewarm: heap-capped %u -> %u glyphs (need %uB, budget %uB), rest via overflow",
              (unsigned)validCount, (unsigned)keep, (unsigned)totalAll, (unsigned)bitmapBudget);
      missed += static_cast<int>(validCount - keep);
      validCount = keep;
      s.miniGlyphCount = validCount;  // 元数据循环时曾设为全量, 按截断值收回
      totalBitmapSize = acc;          // 截断后总量 = 保留前缀的实际累计
    } else {
      totalBitmapSize = totalAll;
    }
  }

  // Build mini intervals over the (possibly heap-capped) validCount —— 见上方 v2 注释
  if (!ensureArrayCapacity(s.miniIntervals, s.miniIntervalCapacity, validCount)) {
    LOG_ERR("SDCF", "Failed to allocate mini intervals for style %u", styleIdx);
    file.close();
    delete[] readOrder;
    delete[] mappings;
    return static_cast<int>(cpCount);
  }
  s.miniIntervalCount = 0;
  uint32_t rangeStart = 0;
  for (uint32_t i = 1; i <= validCount; i++) {
    if (i == validCount || mappings[i].codepoint != mappings[i - 1].codepoint + 1) {
      s.miniIntervals[s.miniIntervalCount].first = mappings[rangeStart].codepoint;
      s.miniIntervals[s.miniIntervalCount].last = mappings[i - 1].codepoint;
      s.miniIntervals[s.miniIntervalCount].offset = rangeStart;
      s.miniIntervalCount++;
      rangeStart = i;
    }
  }

  if (!metadataOnly) {
    if (!ensureArrayCapacity(s.miniBitmap, s.miniBitmapCapacity, totalBitmapSize)) {
      LOG_ERR("SDCF", "Failed to allocate mini bitmap (%u bytes) for style %u", totalBitmapSize, styleIdx);
      delete[] readOrder;
      delete[] mappings;
      freeStyleMiniData(s);
      return static_cast<int>(cpCount);
    }
    s.miniBitmapUsed = totalBitmapSize;  // underuse-hysteresis signal for resetStyleMiniData

    // Read bitmap data sorted by file offset
    std::sort(readOrder, readOrder + validCount,
              [&](uint32_t a, uint32_t b) { return s.miniGlyphs[a].dataOffset < s.miniGlyphs[b].dataOffset; });

    uint32_t miniBitmapOffset = 0;
    uint32_t lastBitmapEnd = UINT32_MAX;
    for (uint32_t i = 0; i < validCount; i++) {
      // 作用: 喂 loopTask TWDT —— 位图读取是 prewarm 的第二个长 SD 循环(每个字形一次 seek+read,
      //       比元数据读取更慢: 100~300B/字形)。元数据循环喂了不代表这里安全, 两段累计超 5s 同样
      //       触发 TWDT(2026-09-18 跳转 156 页实测)。每 16 次读喂一次, 与元数据循环同款节流。
      if ((i & 0xF) == 0) resetTaskWatchdogIfSubscribed();
      uint32_t mapIdx = readOrder[i];
      EpdGlyph& glyph = s.miniGlyphs[mapIdx];

      if (glyph.dataLength == 0) {
        glyph.dataOffset = miniBitmapOffset;
        continue;
      }

      uint32_t fileOff = s.bitmapFileOffset + glyph.dataOffset;
      if (fileOff != lastBitmapEnd) {
        if (!file.seekSet(fileOff)) {
          LOG_ERR("SDCF", "Prewarm: failed to seek to bitmap (style %u)", styleIdx);
          file.close();
          delete[] readOrder;
          delete[] mappings;
          freeStyleMiniData(s);
          return static_cast<int>(cpCount);
        }
        seekCount++;
      }
      if (file.read(s.miniBitmap + miniBitmapOffset, glyph.dataLength) != static_cast<int>(glyph.dataLength)) {
        LOG_ERR("SDCF", "Prewarm: short bitmap read (style %u)", styleIdx);
        delete[] readOrder;
        delete[] mappings;
        freeStyleMiniData(s);
        return static_cast<int>(cpCount);
      }
      lastBitmapEnd = fileOff + glyph.dataLength;

      glyph.dataOffset = miniBitmapOffset;
      miniBitmapOffset += glyph.dataLength;
    }
  }

  uint32_t sdTime = millis() - sdStart;
  delete[] readOrder;
  delete[] mappings;

  // Full render prewarm: load the persistent kern classes + ligatures (one-time
  // per style, small — the big matrix is NOT loaded here) and then build the
  // per-page mini kern matrix restricted to class pairs reachable from this
  // page's codepoints. Skip during metadata-only prewarm — layout only needs
  // advanceX and the mini kern would be thrown away before rendering.
  bool kernLigOk = false;
  if (!metadataOnly) {
    if (loadStyleKernLigatureData(s)) {
      kernLigOk = buildMiniKernMatrix(s, codepoints, cpCount);
    }
  }

  // Populate miniData and swap
  s.miniMetadataOnly = metadataOnly;
  s.miniHysteresisPending = !metadataOnly;  // one hysteresis evaluation per rebuild
  memset(&s.miniData, 0, sizeof(s.miniData));
  s.miniData.bitmap = s.miniBitmap;
  s.miniData.glyph = s.miniGlyphs;
  s.miniData.intervals = s.miniIntervals;
  s.miniData.intervalCount = s.miniIntervalCount;
  s.miniData.advanceY = s.header.advanceY;
  s.miniData.ascender = s.header.ascender;
  s.miniData.descender = s.header.descender;
  s.miniData.is2Bit = s.header.is2Bit;
  if (kernLigOk) {
    applyKernLigaturePointers(s, s.miniData);
  }
  s.miniData.glyphMissHandler = &SdCardFont::onGlyphMiss;
  s.miniData.glyphMissCtx = &overflowCtx_[styleIdx];
  s.miniData.coverageHandler = &SdCardFont::onCoverageQuery;

  s.epdFont.data = &s.miniData;

  // Accumulate stats
  stats_.sdReadTimeMs += sdTime;
  stats_.seekCount += seekCount;
  stats_.uniqueGlyphs += validCount;
  stats_.bitmapBytes += totalBitmapSize;

  return missed;
}

// --- Cache management ---

void SdCardFont::clearCache() {
  clearOverflow();
  // Note: advance table is intentionally preserved here. It persists across
  // layout passes so repeated section indexing amortizes SD reads. Use
  // clearPersistentCache() to wipe it.
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!styles_[i].present) continue;
    resetStyleMiniData(styles_[i]);
    applyGlyphMissCallback(i);
  }
}

// [2026-12-01 字形预取·按页生命周期] mini 位图区在位检测(见 SdCardFont.h 注释)
bool SdCardFont::hasRenderCache() const {
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!styles_[i].present) continue;
    if (styles_[i].miniData.bitmap != nullptr) return true;
  }
  return false;
}

void SdCardFont::releaseRenderCache() {
  // 退出阅读器时调用：不收 MINI_RETAIN_MIN_FREE_HEAP 地板限制，强制释放渲染缓存。
  clearOverflow();
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!styles_[i].present) continue;
    freeStyleMiniData(styles_[i]);  // 释放最后一页字形位图 + mini kern 矩阵, epdFont.data 回退到 stubData
    applyGlyphMissCallback(i);      // 重新挂回 glyphMissHandler, 下次渲染按需从 SD 重读
  }
  saveAdvanceCache();      // 退出阅读器前先把 advance 表落盘, 下次加载即可直接恢复(避免再度从 .cpfont 整表重读)
  clearPersistentCache();  // 清空内存中的 advance 表（纯布局缓存）
}

void SdCardFont::trimForNextPage() {
  // [2026-10-27 翻页保活·方案A] 阅读会话的页间 trim（替代 PrewarmScope 的 clearCache 清场）。
  //   与 clearCache() 的两点区别（详见头文件注释）:
  //   ① 不清 overflow 池（32 槽按需字形跨页存活, 回翻命中不再逐字重读 SD; overflow 常驻
  //     句柄 overflowFile_ 也一并保活, 省掉每次重开文件的 FAT 路径解析）;
  //   ② mini 数据走阅读地板（MINI_RETAIN_MIN_FREE_HEAP_READING, 按 free 判）。
  //   advance 表照常保留。Tombstone 收割由 resetStyleMiniData 内部完成。
  //
  //   [低水位回弹 2026-11-05] 上述地板按【free】判, 而 free≠largest: 翻页时字形 arena/
  //   advance 表/overflow 池逐步填满, used 单调涨(~20 页到平台), largest 连续块被侵蚀到
  //   6~7KB —— 离字形丢弃闸(largest<4KB, L2178)只剩 ~2KB 余量, 一次布局期临时分配就能
  //   把当页打出 tofu。此处加 largest 维度的强制回弹: largest < 6KB(丢弃闸+2KB 安全边)
  //   时把地板抬到 SIZE_MAX → resetStyleMiniData 必走 freeStyleMiniData, 整块位图 arena
  //   (~11KB 连续块)还给堆, largest 一次跳回 ~17KB; 下一页 re-prewarm 按 largest 预算
  //   (largest−8KB)重建更小的 arena, 自限振荡不再单调侵蚀。健康稳态(largest 7~9KB)
  //   不触发, 零 SD 额外开销; 仅濒临悬崖时才花一次 ~100ms 重建。
  size_t miniFloor = MINI_RETAIN_MIN_FREE_HEAP_READING;
  if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < kReadingPressureReleaseLargest) {
    LOG_DBG("SDCF", "pressure release: largest<%uB -> force mini free (reading)",
            (unsigned)kReadingPressureReleaseLargest);
    miniFloor = static_cast<size_t>(-1);  // 必大于任何 free -> resetStyleMiniData 内强制释放
  }
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!styles_[i].present) continue;
    resetStyleMiniData(styles_[i], miniFloor);
    applyGlyphMissCallback(i);
  }
}

// [2026-11-27 低堆自愈] releasePressureForLargest —— 见头文件注释。
//   只释放【指定 style】的 mini 数据(miniBitmap/miniGlyphs/miniIntervals + kern),
//   走 freeStyleMiniData 的墓碑延迟释放(2s 宽限, 并发读不 UAF):
//   物理释放由 onGlyphMiss 入口的 reapFontTombstones() 收割 → 约 2s 后 largest 回弹。
//   不碰 advance 表 / wideCache / overflow 池: 那三样是"功能数据", 拆了要重读 SD, 代价大。
void SdCardFont::releasePressureForLargest(uint8_t styleIdx) {
  if (styleIdx >= MAX_STYLES) return;
  PerStyle& s = styles_[styleIdx];
  if (!s.present) return;
  if (s.miniBitmap == nullptr && s.miniGlyphs == nullptr && s.miniIntervals == nullptr) {
    return;  // 本 style 没有可释放的 arena(早退: 避免无谓的样式重置)
  }
  LOG_DBG("SDCF", "pressure release (style %u): free mini arena (bitmap cap=%u used=%u)",
          styleIdx, (unsigned)s.miniBitmapCapacity, (unsigned)s.miniBitmapUsed);
  freeStyleMiniData(s);   // 墓碑延迟释放(2s 宽限)
  applyGlyphMissCallback(styleIdx);  // 重新挂上 glyph miss 回调(与 trimForNextPage 同款)
}

// --- Advance table ---

// [2026-11-27 测宽二级缓存] 见 SdCardFont.h WideEntry 注释。256 条直接映射, 惰性 2KB,
//   tag/payload 原子序保证跨任务读写最坏退化为"当 miss 走慢路径"(结果正确)。
//   哈希: cp × 黄金比率乘法移位(直接映射, 碰撞即覆盖, 稀疏长尾字局部性好)。
//   分配前过堆闸门(kWideCacheMinLargestFree): 堆紧就不建缓存, 慢路径自愈。

int SdCardFont::wideCacheGet(uint32_t cp, uint8_t styleIdx, uint16_t& outAdv) const {
  if (!wideCache_ || cp == 0) return 0;
  const uint32_t idx = ((cp * 2654435761u) >> 19) & (WIDE_CACHE_CAPACITY - 1);
  const WideEntry& e = wideCache_[idx];
  const uint32_t tag = e.tag.load(std::memory_order_acquire);
  if (tag != cp + 1) return 0;
  const uint32_t p = e.payload.load(std::memory_order_relaxed);
  if (static_cast<uint8_t>((p >> 16) & 0xFF) != styleIdx) return 0;
  if ((p >> 24) & 0xFF) return 2;  // 缺字负缓存命中
  outAdv = static_cast<uint16_t>(p & 0xFFFF);
  return 1;
}

void SdCardFont::wideCachePut(uint32_t cp, uint8_t styleIdx, uint16_t adv, bool found) const {
  if (cp == 0 || advanceCacheLimit_ <= 192) return;  // light(UI-only)实例不占内存
  if (!wideCache_) {
    // [2026-11-27 堆闸门·必做] 本缓存是"提速项", 不是功能项 —— 堆不够时【绝不】分配。
    //   2KB 一旦在碎片堆上分配成功, 恰好会把 largest 再切掉一截(2026-11-27 真机:
    //   largest 3.9KB 时再切 2KB → 字形闸门永久拦截 → 全屏豆腐)。宁可退回慢路径(逐字 SD 读)。
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < kWideCacheMinLargestFree) return;
    WideEntry* p = new (std::nothrow) WideEntry[WIDE_CACHE_CAPACITY];
    if (!p) return;  // 低堆: 放弃缓存, 慢路径自愈
    memset(p, 0, sizeof(WideEntry) * WIDE_CACHE_CAPACITY);
    wideCache_ = p;
  }
  const uint32_t idx = ((cp * 2654435761u) >> 19) & (WIDE_CACHE_CAPACITY - 1);
  WideEntry& e = wideCache_[idx];
  const uint32_t payload = static_cast<uint32_t>(adv) | (static_cast<uint32_t>(styleIdx) << 16) |
                           (found ? 0u : (0x1u << 24));
  e.payload.store(payload, std::memory_order_relaxed);  // payload 先写
  e.tag.store(cp + 1, std::memory_order_release);       // tag 收尾 = 本条生效(release/acquire 配对)
}

void SdCardFont::clearPersistentCache() {
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    // [2026-10-27 一次性分配] 表为惰性 new[] 的 ADVANCE_CACHE_LIMIT 容量固定块, 与 scratch 一并释放回堆。走墓碑是因为
    //   getAdvance 可能在另一任务读表(字体卸载瞬间); 析构/卸载是低频路径, 无 per-merge 碎片问题。
    deferredFreeFontBlock(advanceTable_[i]);
    advanceTable_[i] = nullptr;
    advanceTableSize_[i] = 0;
  }
  deferredFreeFontBlock(advanceMergeScratch_);
  advanceMergeScratch_ = nullptr;
  // [2026-11-27 测宽二级缓存] 与 advance 表同生命周期一并释放(走墓碑, 与表同款跨任务安全)
  deferredFreeFontBlock(wideCache_);
  wideCache_ = nullptr;
  advanceDirty_ = false;
  advanceSavedTotal_ = 0;
}

// === advance 表 SD 持久化(按 contentHash 命名, 与具体 .cpfont/字号绑定) ===
// 作用: 把"逐字形从 .cpfont 读 advanceX"的结果落盘, 字体 load() 时恢复, 使改 orientation/边距等布局变更
// 触发的 rebuildIndex 复用已填满的表, 不再从 SD 重读数百次 → 消除 task_wdt 强杀与卡顿。
namespace {
// 缓存目录(与 page-index 缓存同级, 落在 /.aireader 下); 文件名 = contentHash.bin
constexpr char kAdvCacheDir[] = "/.aireader/fontadv";
constexpr uint32_t kAdvCacheMagic = 0x41564443;  // 'AVDC'
constexpr uint32_t kAdvCacheVersion = 1;
// 落盘节流: 表增长超过该阈值(或填满 ADVANCE_CACHE_LIMIT)才写回一次, 避免每次翻页都写 SD
constexpr uint32_t kAdvSaveDelta = 256;

inline bool writeU32(HalFile& f, uint32_t v) {
  uint8_t b[4] = {static_cast<uint8_t>(v & 0xFF), static_cast<uint8_t>((v >> 8) & 0xFF),
                  static_cast<uint8_t>((v >> 16) & 0xFF), static_cast<uint8_t>((v >> 24) & 0xFF)};
  return f.write(b, 4) == 4;
}
inline bool writeU16(HalFile& f, uint16_t v) {
  uint8_t b[2] = {static_cast<uint8_t>(v & 0xFF), static_cast<uint8_t>((v >> 8) & 0xFF)};
  return f.write(b, 2) == 2;
}
inline bool writeU8(HalFile& f, uint8_t v) { return f.write(&v, 1) == 1; }
inline bool readU32(HalFile& f, uint32_t& v) {
  uint8_t b[4];
  if (f.read(b, 4) != 4) return false;
  v = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) | (static_cast<uint32_t>(b[2]) << 16) |
      (static_cast<uint32_t>(b[3]) << 24);
  return true;
}
inline bool readU16(HalFile& f, uint16_t& v) {
  uint8_t b[2];
  if (f.read(b, 2) != 2) return false;
  v = static_cast<uint16_t>(b[0]) | (static_cast<uint16_t>(b[1]) << 8);
  return true;
}
inline bool readU8(HalFile& f, uint8_t& v) {
  uint8_t b;
  if (f.read(&b, 1) != 1) return false;
  v = b;
  return true;
}
std::string advanceCachePath(uint32_t contentHash) {
  return std::string(kAdvCacheDir) + "/" + std::to_string(contentHash) + ".bin";
}
}  // namespace

bool SdCardFont::loadAdvanceCache() {
  if (!loaded_) return false;
  HalFile f;
  if (!Storage.openFileForRead("SDCF", advanceCachePath(contentHash_), f)) {
    return false;  // 无缓存文件 → 冷启动, 正常
  }
  uint32_t magic = 0, version = 0, hash = 0;
  uint8_t styleCount = 0;
  bool ok = true;
  ok &= readU32(f, magic);
  ok &= readU32(f, version);
  ok &= readU32(f, hash);
  ok &= readU8(f, styleCount);
  if (!ok || magic != kAdvCacheMagic || version != kAdvCacheVersion || hash != contentHash_ || styleCount > MAX_STYLES) {
    LOG_DBG("SDCF", "loadAdvanceCache: 缓存无效或 hash 不匹配, 丢弃");
    f.close();
    return false;
  }
  // 逐 style 读回(固定 MAX_STYLES 条, 与 saveAdvanceCache 对齐): 每个 style 先记 styleIdx + size, 再 size 个 (codepoint u32 LE, advanceX u16 LE)
  for (uint8_t n = 0; n < styleCount && n < MAX_STYLES; n++) {
    uint8_t si = 0;
    uint32_t sz = 0;
    if (!readU8(f, si) || !readU32(f, sz) || si >= MAX_STYLES || sz > advanceCacheLimit_) {
      f.close();
      return false;
    }
    if (sz > 0) {
      // [2026-10-27 一次性分配] 首次用到该 style 时 new 一块固定 ADVANCE_CACHE_LIMIT 容量的表(之后所有合并复用, 不扩容、
      //   不再 per-call 分配 → 消除碎片)。字体 load 期尚无并发读者, 直接读入即可。
      if (!advanceTable_[si]) {
        advanceTable_[si] = new (std::nothrow) AdvanceEntry[advanceCacheLimit_];
        if (!advanceTable_[si]) {
          LOG_ERR("SDCF", "loadAdvanceCache: table alloc failed (%u) style %u", (unsigned)advanceCacheLimit_, si);
          f.close();
          return false;
        }
      }
      AdvanceEntry* dst = advanceTable_[si];
      bool entryOk = true;
      for (uint32_t i = 0; i < sz; i++) {
        if (!readU32(f, dst[i].codepoint) || !readU16(f, dst[i].advanceX)) {
          entryOk = false;
          break;
        }
      }
      if (!entryOk) {
        f.close();
        return false;
      }
      advanceTableSize_[si] = sz;
    }
  }
  f.close();
  uint32_t total = 0;
  for (uint8_t i = 0; i < MAX_STYLES; i++) total += advanceTableSize_[i];
  advanceSavedTotal_ = total;
  advanceDirty_ = false;
  LOG_DBG("SDCF", "loadAdvanceCache: 从 %s 恢复 %u 条 advance 记录", advanceCachePath(contentHash_).c_str(), total);
  return true;
}

bool SdCardFont::saveAdvanceCache() const {
  if (!loaded_) return false;
  uint32_t total = 0;
  for (uint8_t i = 0; i < MAX_STYLES; i++) total += advanceTableSize_[i];
  if (total == 0) return false;  // 空表无需落盘

  Storage.mkdir(kAdvCacheDir, true);
  HalFile f;
  if (!Storage.openFileForWrite("SDCF", advanceCachePath(contentHash_), f)) {
    LOG_ERR("SDCF", "saveAdvanceCache: 打开失败 %s", advanceCachePath(contentHash_).c_str());
    return false;
  }
  bool ok = true;
  ok &= writeU32(f, kAdvCacheMagic);
  ok &= writeU32(f, kAdvCacheVersion);
  ok &= writeU32(f, contentHash_);
  ok &= writeU8(f, static_cast<uint8_t>(MAX_STYLES));  // 固定写 MAX_STYLES 条(与 loadAdvanceCache 对齐)
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    // 表为惰性分配: 指针为 null 时视作空表(防御 size 与指针不一致的异常情况, 保持落盘格式自洽)。
    const uint32_t sz = advanceTable_[i] ? advanceTableSize_[i] : 0;
    ok &= writeU8(f, static_cast<uint8_t>(i));
    ok &= writeU32(f, sz);
    for (uint32_t j = 0; j < sz; j++) {
      ok &= writeU32(f, advanceTable_[i][j].codepoint);
      ok &= writeU16(f, advanceTable_[i][j].advanceX);
    }
  }
  f.close();
  if (!ok) LOG_ERR("SDCF", "saveAdvanceCache: 写回不完整 %s", advanceCachePath(contentHash_).c_str());
  return ok;
}

bool SdCardFont::advanceTableLookup(uint8_t styleIdx, uint32_t codepoint, uint16_t* outAdvance) const {
  const AdvanceEntry* table = advanceTable_[styleIdx];
  const uint32_t size = advanceTableSize_[styleIdx];
  if (!table || size == 0) return false;
  uint32_t lo = 0, hi = size;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (table[mid].codepoint < codepoint) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo < size && table[lo].codepoint == codepoint) {
    if (outAdvance) *outAdvance = table[lo].advanceX;
    return true;
  }
  return false;
}

void SdCardFont::mergeIntoAdvanceTable(uint8_t styleIdx, const AdvanceEntry* sortedNew, uint32_t newCount) {
  if (newCount == 0) return;
  const uint32_t oldSize = advanceTableSize_[styleIdx];
  if (oldSize >= advanceCacheLimit_) return;  // already full

  // Cap the merged size at ADVANCE_CACHE_LIMIT. Anything past the cap is
  // dropped from the tail of the sorted merge — a deterministic, bounded loss
  // that doesn't bias which codepoints get cached on subsequent passes.
  uint32_t mergedCap = oldSize + newCount;
  if (mergedCap > advanceCacheLimit_) mergedCap = advanceCacheLimit_;

  // [2026-10-27 一次性分配] 首次用到该 style 时 new 一块固定 ADVANCE_CACHE_LIMIT 容量的表; 之后所有 merge 都复用同一块
  //   (不再 per-call new[mergedCap], 消除原 ~6KB/次 + 墓碑搅动造成的堆碎片)。表 ADVANCE_CACHE_LIMIT 容量恒够, 不会扩容。
  //   [UI-only 轻量缓存] 容量取实例字段 advanceCacheLimit_(阅读器 ADVANCE_CACHE_LIMIT / UI-only 192)。
  if (!advanceTable_[styleIdx]) {
    advanceTable_[styleIdx] = new (std::nothrow) AdvanceEntry[advanceCacheLimit_];
    if (!advanceTable_[styleIdx]) {
      LOG_ERR("SDCF", "mergeIntoAdvanceTable: table alloc failed (%u) style %u", (unsigned)advanceCacheLimit_, styleIdx);
      return;  // 优雅失败: 表保持空, 布局走慢路径(避免 OOM 中止)
    }
  }
  // 共享 scratch 同样惰性一次性分配(合并串行, 单块足够), 之后复用。
  if (!advanceMergeScratch_) {
    advanceMergeScratch_ = new (std::nothrow) AdvanceEntry[advanceCacheLimit_];
    if (!advanceMergeScratch_) {
      LOG_ERR("SDCF", "mergeIntoAdvanceTable: scratch alloc failed (%u)", (unsigned)advanceCacheLimit_);
      return;
    }
  }
  // 在 scratch 里做 sorted-merge(old 取自固定表, new 来自调用方; 固定表容量 ADVANCE_CACHE_LIMIT 恒足), 合并完 memcpy 回表。
  AdvanceEntry* dst = advanceMergeScratch_;
  const AdvanceEntry* a = advanceTable_[styleIdx];
  const AdvanceEntry* b = sortedNew;
  uint32_t i = 0, j = 0, k = 0;
  while (k < mergedCap && (i < oldSize || j < newCount)) {
    if (i < oldSize && (j >= newCount || a[i].codepoint <= b[j].codepoint)) {
      dst[k++] = a[i++];
    } else {
      dst[k++] = b[j++];
    }
  }

  // 拷回固定表(块大小恒定不释放, 故 merge 期间无 UAF; 仅 unload 时 clearPersistentCache 走墓碑释放)。
  memcpy(advanceTable_[styleIdx], dst, k * sizeof(AdvanceEntry));
  advanceTableSize_[styleIdx] = k;
  advanceDirty_ = true;  // 表已变化, 等待节流写回 SD
}

bool SdCardFont::hasAdvanceTable() const {
  // 表为惰性一次性分配(首次 merge/load 前指针为 null), 用 size>0 判定"是否有可用数据"最稳妥
  //   (指针非空但 size 可能为 0, 如刚分配未填)。
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (advanceTableSize_[i] > 0) return true;
  }
  return false;
}

uint16_t SdCardFont::getAdvance(uint32_t codepoint, uint8_t style) const {
  // [2026-10-26 跨核 UAF 修复] loopTask 量字宽必经之路: 顺带收割过期墓碑(空环时为
  //   一次无锁读快速返回, 热路径开销可忽略), 保证本核也让墓碑如期物理释放。
  reapFontTombstones();
  style &= (MAX_STYLES - 1);
  if (!advanceTable_[style]) return 0;
  const AdvanceEntry* table = advanceTable_[style];
  const uint32_t size = advanceTableSize_[style];
  // Binary search sorted by codepoint
  uint32_t lo = 0, hi = size;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (table[mid].codepoint < codepoint) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo < size && table[lo].codepoint == codepoint) {
    return table[lo].advanceX;
  }
  return 0;
}

// Given a sorted array of unique codepoints, resolve glyph indices per style,
// batch-read advanceX from SD, and merge into the persistent advance table.
// Caller owns the codepoints buffer.
int SdCardFont::fetchAdvancesForCodepoints(uint32_t* codepoints, uint32_t cpCount, uint8_t styleMask) {
  int totalMissed = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (!(styleMask & (1 << si)) || !styles_[si].present) continue;
    const auto& s = styles_[si];

    // Stop fetching once the cache is full — further inserts would be dropped
    // by the merge anyway. The renderer fast path tolerates missing entries
    // (returns 0); the slow path is still correct for those codepoints.
    if (advanceTableSize_[si] >= advanceCacheLimit_) continue;

    // For each codepoint in `codepoints`, skip those already cached, then
    // resolve to a glyph index. Build a parallel array sorted by glyph index
    // for sequential SD reads.
    struct CpIdx {
      uint32_t codepoint;
      int32_t glyphIndex;
    };
    std::unique_ptr<CpIdx[]> mappings(new (std::nothrow) CpIdx[cpCount]);
    if (!mappings) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to allocate mappings for style %u", si);
      totalMissed += cpCount;
      continue;
    }

    uint32_t needCount = 0;
    uint32_t missedThisStyle = 0;
    const int32_t replacementIdx = findGlobalGlyphIndex(s, REPLACEMENT_GLYPH);
    for (uint32_t i = 0; i < cpCount; i++) {
      const uint32_t cp = codepoints[i];
      if (advanceTableLookup(si, cp, nullptr)) continue;  // already cached
      int32_t idx = findGlobalGlyphIndex(s, cp);
      if (idx < 0) {
        if (replacementIdx < 0) {
          missedThisStyle++;
          continue;
        }
        idx = replacementIdx;
      }
      mappings[needCount].codepoint = cp;
      mappings[needCount].glyphIndex = idx;
      needCount++;
    }
    totalMissed += static_cast<int>(missedThisStyle);

    if (needCount == 0) continue;

    // Sort by glyph index so SD reads are mostly sequential.
    std::sort(mappings.get(), mappings.get() + needCount,
              [](const CpIdx& a, const CpIdx& b) { return a.glyphIndex < b.glyphIndex; });

    // Open file once and read advanceX for each needed glyph.
    HalFile file;
    if (!Storage.openFileForRead("SDCF", filePath_, file)) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to open .cpfont for style %u", si);
      continue;
    }

    std::unique_ptr<AdvanceEntry[]> staged(new (std::nothrow) AdvanceEntry[needCount]);
    if (!staged) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to allocate staging for style %u", si);
      file.close();
      continue;
    }

    uint32_t fetched = 0;
    EpdGlyph tempGlyph;
    int32_t lastReadIndex = INT32_MIN;
    // 作用: 本循环对 needCount 个字形逐个做 SD 卡 seekSet+read, 中文一页常有数百个不重复码位 → 累计耗时远超
    // task_wdt 默认 5s。循环运行在 loopTask(CPU1) 上且不返回 loop(), 看门狗无机会在 loop() 顶部被喂。
    // 每隔 16 次读主动 esp_task_wdt_reset() 一次, 防止被看门狗强杀重启(方案 A 止血; UI 在预取期间仍会卡顿, 根治见方案 B/C)。
    for (uint32_t i = 0; i < needCount; i++) {
      if ((i & 0xF) == 0) resetTaskWatchdogIfSubscribed();  // 仅当前任务已订阅 TWDT 才喂(本函数在 loopTask 上运行, 此处生效; 未订阅时为静默 no-op)
      int32_t gIdx = mappings[i].glyphIndex;
      uint32_t fileOff = s.glyphsFileOffset + static_cast<uint32_t>(gIdx) * sizeof(EpdGlyph);
      if (gIdx != lastReadIndex + 1) {
        if (!file.seekSet(fileOff)) {
          LOG_ERR("SDCF", "buildAdvanceTable: failed to seek to glyph %d (style %u)", gIdx, si);
          break;
        }
      }
      if (file.read(reinterpret_cast<uint8_t*>(&tempGlyph), sizeof(EpdGlyph)) != sizeof(EpdGlyph)) {
        LOG_ERR("SDCF", "buildAdvanceTable: short glyph read (style %u, glyph %d)", si, gIdx);
        break;
      }
      lastReadIndex = gIdx;
      staged[fetched].codepoint = mappings[i].codepoint;
      staged[fetched].advanceX = tempGlyph.advanceX;
      fetched++;
    }
    file.close();

    if (fetched > 0) {
      // Sort staged by codepoint, then merge into the persistent table.
      std::sort(staged.get(), staged.get() + fetched,
                [](const AdvanceEntry& a, const AdvanceEntry& b) { return a.codepoint < b.codepoint; });
      mergeIntoAdvanceTable(si, staged.get(), fetched);
    }

    LOG_DBG("SDCF", "Advance table style %u: +%u from SD, total=%u/%u", si, fetched, advanceTableSize_[si],
            (unsigned)advanceCacheLimit_);
  }

  // 作用: 表变化后按节流写回 SD。填满(ADVANCE_CACHE_LIMIT)或较上次落盘增长超过 kAdvSaveDelta 才写, 避免每次翻页都写盘。
  // 写成功后更新节流计数, 使"改 orientation 等布局变更"复用已恢复的表, 不再从 .cpfont 整表重读。
  if (advanceDirty_) {
    uint32_t total = 0;
    for (uint8_t si = 0; si < MAX_STYLES; si++) total += advanceTableSize_[si];
    if (total >= advanceCacheLimit_ || total - advanceSavedTotal_ >= kAdvSaveDelta) {
      if (saveAdvanceCache()) {
        advanceSavedTotal_ = total;
        advanceDirty_ = false;
      }
    }
  }

  return totalMissed;
}

template <typename Iter>
int SdCardFont::buildAdvanceTableRange(Iter begin, Iter end, bool includeSpace, bool includeHyphen, uint8_t styleMask,
                                       const char* extraText) {
  if (!loaded_) return -1;
  styleMask = resolveStyleMask(styleMask);
  if (styleMask == 0) return 0;

  unsigned long startMs = millis();

  // 作用: 喂 loopTask 看门狗 —— 本函数在排版/跳转时按段落被同步调用, 若下方 16KB 分配失败并退化为
  //       逐字 SD 读取, 整段排版可能 >5s 不返回 loop() 而触发 TWDT。进入即重置一次计数, 保证字体指标
  //       构建阶段不被看门狗强杀(仅当当前任务已订阅 TWDT; 未订阅时由封装静默跳过, 不再刷 task not found)。
  resetTaskWatchdogIfSubscribed();

  // +2 reserved slots for space and hyphen injected after the main scan.
  // 作用: 收集不重复码位的临时缓冲。e39p1 无 PSRAM、DRAM 仅约 76KB 且 largest free ~30KB, 单次 16KB
  //       连续分配在堆碎片化时极易失败(即本次崩溃根因的表象)。故从 MAX_UNIQUE_CODEPOINTS(4096→16KB) 起
  //       逐次减半重试, 直到能在受限堆里分到; 下限 kMinCpCap 兜底, 仍分不到才放弃。cap 缩小只让"单段落超出
  //       cap 的码位"退化为逐字 fallback(已有下方 "cap hit" 日志与近似布局), 不会崩溃。
  static constexpr uint32_t MAX_UNIQUE_CODEPOINTS = 4096;
  static constexpr uint32_t kMinCpCap = 256;
  uint32_t cap = MAX_UNIQUE_CODEPOINTS;
  uint32_t* codepoints = nullptr;
  while (cap >= kMinCpCap) {
    codepoints = new (std::nothrow) uint32_t[cap + 2];
    if (codepoints) break;
    cap /= 2;  // 堆紧张时缩小缓冲再试, 直到 fit 或触底
  }
  if (!codepoints) {
    LOG_ERR("SDCF", "buildAdvanceTable: failed to allocate codepoint buffer");
    return -1;
  }
  uint32_t cpCount = 0;
  bool hitCap = false;

  for (auto it = begin; it != end && !hitCap; ++it) {
    hitCap = collectUniqueCodepoints(asCStr(*it), codepoints, cpCount, cap);
  }
  if (extraText && !hitCap) {
    hitCap = collectUniqueCodepoints(extraText, codepoints, cpCount, cap);
  }

  if (includeSpace && std::none_of(codepoints, codepoints + cpCount, [](uint32_t c) { return c == ' '; }))
    codepoints[cpCount++] = ' ';
  if (includeHyphen && std::none_of(codepoints, codepoints + cpCount, [](uint32_t c) { return c == '-'; }))
    codepoints[cpCount++] = '-';

  if (hitCap) {
    LOG_ERR("SDCF", "buildAdvanceTable: unique codepoint cap (%u) hit, layout may be approximate", cap);
  }
  std::sort(codepoints, codepoints + cpCount);
  int totalMissed = fetchAdvancesForCodepoints(codepoints, cpCount, styleMask);
  delete[] codepoints;
  stats_.prewarmTotalMs = millis() - startMs;
  return totalMissed;
}

int SdCardFont::buildAdvanceTable(const char* utf8Text, uint8_t styleMask, const char* extraText) {
  return buildAdvanceTableRange(&utf8Text, &utf8Text + 1, false, false, styleMask, extraText);
}

int SdCardFont::buildAdvanceTable(const std::vector<std::string>& words, bool includeHyphen, uint8_t styleMask,
                                  const char* extraText) {
  return buildAdvanceTableRange(words.begin(), words.end(), words.size() > 1, includeHyphen, styleMask, extraText);
}

// --- Stats ---

void SdCardFont::logStats(const char* label) {
  LOG_DBG("SDCF", "[%s] total=%ums sd_read=%ums seeks=%u glyphs=%u bitmap=%u bytes", label, stats_.prewarmTotalMs,
          stats_.sdReadTimeMs, stats_.seekCount, stats_.uniqueGlyphs, stats_.bitmapBytes);
}

void SdCardFont::resetStats() { stats_ = Stats{}; }

// --- Public accessors ---

EpdFont* SdCardFont::getEpdFont(uint8_t style) {
  style &= (MAX_STYLES - 1);
  if (!styles_[style].present) return nullptr;
  return &styles_[style].epdFont;
}

bool SdCardFont::hasStyle(uint8_t style) const { return styles_[style & (MAX_STYLES - 1)].present; }

uint8_t SdCardFont::resolveStyle(uint8_t style) const {
  static const uint8_t kFallbacks[MAX_STYLES][MAX_STYLES] = {
      // REGULAR: REGULAR -> BOLD -> ITALIC -> BOLD_ITALIC
      {EpdFontFamily::REGULAR, EpdFontFamily::BOLD, EpdFontFamily::ITALIC, EpdFontFamily::BOLD_ITALIC},
      // BOLD: BOLD -> REGULAR -> BOLD_ITALIC -> ITALIC
      {EpdFontFamily::BOLD, EpdFontFamily::REGULAR, EpdFontFamily::BOLD_ITALIC, EpdFontFamily::ITALIC},
      // ITALIC: ITALIC -> REGULAR -> BOLD_ITALIC -> BOLD
      {EpdFontFamily::ITALIC, EpdFontFamily::REGULAR, EpdFontFamily::BOLD_ITALIC, EpdFontFamily::BOLD},
      // BOLD_ITALIC: BOLD_ITALIC -> BOLD -> ITALIC -> REGULAR
      {EpdFontFamily::BOLD_ITALIC, EpdFontFamily::BOLD, EpdFontFamily::ITALIC, EpdFontFamily::REGULAR},
  };

  const uint8_t styleBits = style & (MAX_STYLES - 1);
  for (uint8_t candidate : kFallbacks[styleBits]) {
    if (styles_[candidate].present) return candidate;
  }
  return EpdFontFamily::REGULAR;
}

uint8_t SdCardFont::resolveStyleMask(uint8_t styleMask) const {
  uint8_t resolvedMask = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (styleMask & (1 << si)) {
      resolvedMask |= static_cast<uint8_t>(1u << resolveStyle(si));
    }
  }
  return resolvedMask;
}

// --- On-demand glyph loading (overflow buffer) ---

// [2026-10-27 SD 失败熔断] 成员 sdFailStreak_/sdCooldownUntil_(实例字段, 堆上, 零 .bss 成本):
//   连续 SD 失败满 16 次 → 冷却 5s, 期间 onGlyphMiss/prewarmStyle 直接放弃不碰 SD ——
//   打断"SD 故障 → 每字 2 次 SD 往返(真字+U+FFFD 替换) + 每条 ERR log"的风暴
//   (2026-10-27 实测: 单帧 GFX 1182ms、log 刷屏数百行)。冷却到点自动重试一次,
//   SD 恢复则首个成功清零计数; 仍在故障则再满 16 次又进冷却。跨任务读写为良性竞态
//   (render 与 loop 都可能调; 最坏多一次重试), 无需加锁。

// 【作用】判断是否处于 SD 失败冷却期(期间跳过所有字体 SD 访问)。
// 【入参】无。 【返回值】bool — true=冷却中(调用方直接放弃本次 SD 访问)。
bool SdCardFont::sdCooldownActive() const {
  // millis() 差值用 int32_t 回卷安全比较
  return sdCooldownUntilMs_ != 0 && static_cast<int32_t>(millis() - sdCooldownUntilMs_) < 0;
}

// 【作用】记录一次字体 SD 访问失败: 计满 16 的倍数时进入 5s 冷却, 并打一条带堆快照的日志
//   (free/largest 一次就够 —— 2026-10-27 教训: SD 层全线失败八成是堆被打穿, log 里必须能直接看到)。
// 【入参】where — 失败环节名(仅日志用)。 【返回值】无。
void SdCardFont::sdNoteFailure(const char* where) {
  sdFailStreak_++;
  if (sdFailStreak_ == 16u || (sdFailStreak_ > 16u && (sdFailStreak_ & 15u) == 0)) {
    // [2026-10-27 方案C] 冷却 5s→2s: 用户实测"要等一会字体才出来"就是在等冷却到期;
    //   2s 已足够打断失败风暴(真 SD 故障时每字 2 次 SD 往返的雪崩), 又把缺字黑窗缩短 60%。
    sdCooldownUntilMs_ = millis() + 2000;
    // [2026-10-27 v13->v14 拆除整堆 dump] 原 v13 诊断(首次风暴时 heap_caps_dump 打印全部堆块)
    //   **已实锤致命并拆除**: dump 在 multiheap 锁内逐块打印数百行串口日志, 中断被长期压制
    //   -> "Interrupt wdt timeout on CPU1" 整机重启。ELF f2914f782 与 92f00455c 两次独立
    //   崩溃 addr2line 均落同一点(tlsf_dump_pool <- sdNoteFailure), 且 92f00455c 是普通
    //   翻页 SDCF 风暴期触发 —— 不只是构建期问题。堆结构信息改由下行 free/largest 两个
    //   标量承担(只占锁一次, 微秒级): free 大而 largest 小 = 碎洞, 足够判断碎片化。
    LOG_ERR("SDCF", "font SD failures x%u (%s) -> cooldown 2s (free=%u largest=%u)",
            (unsigned)sdFailStreak_, where,
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  }
}

// [2026-12-01 取证补桩] 绘制态字形 miss 计数(定义见 SdCardFont.h 尾部注释)
static uint32_t s_dbgDrawGlyphMissCount = 0;
void sdFontDebugResetDrawGlyphMiss() { s_dbgDrawGlyphMissCount = 0; }
uint32_t sdFontDebugGetDrawGlyphMiss() { return s_dbgDrawGlyphMissCount; }

const EpdGlyph* SdCardFont::onGlyphMiss(void* ctx, uint32_t codepoint) {
  auto* oc = static_cast<OverflowContext*>(ctx);
  auto* self = oc->self;
  uint8_t styleIdx = oc->styleIdx;
  // [2026-10-26 跨核 UAF 修复][2026-10-27 墓碑饿死修复] 收割必须在【所有早退之前】:
  //   原位置在熔断/堆闸早退之后, SD 故障风暴期 → 冷却早退 → 无人收割 → 僵尸墓碑
  //   (~25KB)把堆钉死 → SD 持续失败 → 冷却持续续期 → 永不收割(自锁死循环,
  //   2026-10-27《阮陈恩静》35099~43733 free 恒 7.6KB 达 8.6s 实证)。
  //   收割本身不碰 SD、无失败路径, 放最前面零风险。
  reapFontTombstones();
  // [2026-10-27 SD 失败熔断] 冷却期内直接放弃(不碰 SD), 风暴刹车。
  // [2026-10-27 丢字可观测] 冷却期 = 整窗丢字(tofu)主因, 但"每字形都触发"会刷屏
  //   (冷却窗口内整帧/整页每个 miss 都走此早退)。用 lastDropLogMs_ 节流到每实例约 1s 一条,
  //   让用户直接看到"此刻正因冷却而丢字(tofu)", 与下方低堆闸门共用节流字段避免淹没日志。
  if (self->sdCooldownActive()) {
    uint32_t now = millis();
    if (now - self->lastDropLogMs_ > 1000u) {
      self->lastDropLogMs_ = now;
      LOG_ERR("SDCF", "glyph DROP(cooldown): U+%04X style %u skipped -> tofu until cooldown ends",
              codepoint, styleIdx);
    }
    return nullptr;
  }
  // [2026-10-27 方案C·堆闸不计熔断][v2 阈值修正] largest 过低时 SD 字体装载基本必败
  //   (SdFat 内部 FAT 项链/目录缓冲拿不到连续块 —— 2026-10-27 实测 largest=7156 时
  //   seek-bitmap x16 连环失败)。此时跳过尝试且【不计入失败熔断】: 缺字只缺当前帧,
  //   下一帧堆回弹即自动补上; 不再出现"低堆失败 16 次 → 熔断 → 整页白板干等冷却"放大。
  //   阈值 8KB→4KB(实测修正): 阅读稳态 largest 本来就只有 5~9KB(用户 2026-10-27 实测
  //   log: free=9.3KB/largest=5.2KB 仍正常出字), 8KB 闸门把稳态下大部分按需装载也
  //   拦掉 → 截图大面积空白方块。4KB 依据: 单字形装载链路实际需求 = 位图(~200~500B)
  //   + SdFat 簇链零星缓冲(数百字节级), 4KB 已足够兜住; 与 prewarm 绝望闸(3KB)梯度
  //   一致(4KB > 3KB: 按需装载比整页重建多吃一点 SD 缓冲)。lowered=gate 更少误杀,
  //   真失败仍由熔断兜底。
  {
    uint32_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (largest < 4u * 1024u) {
      // [2026-11-27 低堆自愈·新增] 先就地释放本 style 的位图 arena 换回连续大块, 再决定是否丢字。
      //   背景(2026-11-27 真机): 堆被压到 largest=3.9KB(< 4KB 闸门)后整屏豆腐, 且【永不恢复】——
      //   唯一的低水位回弹(trimForNextPage 内 kReadingPressureReleaseLargest)只挂在【阅读页渲染
      //   结束】上, 进菜单后阅读页不再渲染 → 回弹停摆 → 豆腐锁死(用户实测: 菜单中文全是方块)。
      //   这里把"释放 arena"下沉到闸门内部: 释放走墓碑(2s 宽限, 不 UAF), 墓碑由本函数入口的
      //   reapFontTombstones 收割回堆 → 约 2s 后堆回弹, 下一帧自动补上字形, 不再需要重启。
      //   2s 节流: 避免堆长期紧张时每次 miss 都重复走释放路径(释放是幂等的, 但会打断本帧绘制)。
      const uint32_t nowMs = millis();
      if (nowMs - self->lastPressureReleaseMs_ >= 2000u) {
        self->lastPressureReleaseMs_ = nowMs;
        self->releasePressureForLargest(styleIdx);
        largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        LOG_ERR("SDCF", "low-heap self-heal: released glyph arena for style %u (largest=%u now)",
                styleIdx, (unsigned)largest);
      }
    }
    if (largest < 4u * 1024u) {
      // [2026-10-27 丢字可观测] 低堆闸门原是静默 return(nullptr) —— 用户上下翻菜单时堆在 4KB
      //   临界反复横跳, 字形被丢却无任何日志, 表现为"部分字号突然不显示(tofu)"。此处把闸门
      //   触发时的 largest 快照打出来, 区分两种 tofu 成因: cooldown(上方) vs 低堆(此处)。
      //   同样用 lastDropLogMs_ 节流到约 1s 一条, 避免堆持续低于 4KB 时刷屏。
      uint32_t now = millis();
      if (now - self->lastDropLogMs_ > 1000u) {
        self->lastDropLogMs_ = now;
        LOG_ERR("SDCF", "glyph DROP(low-heap): U+%04X style %u skipped (largest=%u < 4KB) -> tofu this frame",
                codepoint, styleIdx, (unsigned)largest);
      }
      return nullptr;
    }
  }
  // [2026-10-26 跨核 UAF 修复] 每次 miss 都可能伴随淘汰, 入口先收割过期墓碑。
  //   (主收割已上移到函数入口; 此处保留原调用点无副作用——空环快速返回。)
  reapFontTombstones();
  // [2026-10-13 方向A] 测量态: 跳过位图分配/读取, 仅取 advanceX 度量。
  const bool measure = self->measureMode_;

  if (!self->loaded_ || styleIdx >= MAX_STYLES || !self->styles_[styleIdx].present) return nullptr;
  const auto& s = self->styles_[styleIdx];
  if (!s.fullIntervals && !s.bmpIntervals) return nullptr;

  // Check overflow cache first (matching both codepoint and style)
  for (uint32_t i = 0; i < self->overflowCount_; i++) {
    if (self->overflow_[i].codepoint == codepoint && self->overflow_[i].styleIdx == styleIdx) {
      // 方向A: 测量态写入的条目可能无位图(bitmap==nullptr)。绘制态命中此类条目须跳过、重新拉位图,
      //       否则渲染空白。零宽字形(dataLength==0)本就无位图, 绘制态可直接复用, 不跳过。
      if (!measure && self->overflow_[i].bitmap == nullptr && self->overflow_[i].glyph.dataLength > 0) continue;
      return &self->overflow_[i].glyph;
    }
  }

  // [2026-12-01 取证补桩] 绘制态 miss 计数(放在 ring 检查之后): 走到此处 = mini 字形表与
  //   8 槽 overflow ring 都未命中 → 本次调用必然发起一次 SD 往返(seek+读元数据+seek+读位图,
  //   句柄常驻后 ~1-3ms)。计数只增不清零(取数接口见 SdCardFont.h sdFontDebug*), 渲染侧
  //   每帧"清零→读数"即可得到本帧逐字 SD 读次数。
  //   注: findGlobalIdx<0(字库缺字)也会被计入, 属少量高估, 不影响量级判断。
  if (!measure) s_dbgDrawGlyphMissCount++;

  // [2026-11-27 测宽二级缓存] 测量态(排版/建索引)在 overflow 环未命中后, 先查 RAM 二级缓存:
  //   表外字宽度 / 字库缺字标记直接命中, 免一次 seek+read SD 查询(~1-3ms/字)。建索引期每页
  //   ~30 个表外字全部走这里, 《三国演义》实测 66ms/页 → 预计 ~15ms/页。绘制态不查(无位图,
  //   缓存无法满足绘制), 落下方正常装载链。命中缺字负缓存 = 静态 tofu, 与下方 globalIdx<0
  //   同款日志节流。
  if (measure) {
    uint16_t cachedAdv = 0;
    const int wch = self->wideCacheGet(codepoint, styleIdx, cachedAdv);
    if (wch == 1) {
      EpdGlyph& g = self->synthGlyphs_[self->synthNext_++ & 7u];
      g = EpdGlyph{};
      g.advanceX = cachedAdv;  // 测量调用方只读 advanceX 即弃(合成槽轮换, 无保留)
      g.dataLength = 0;
      return &g;
    }
    if (wch == 2) {
      uint32_t now = millis();
      if (now - self->lastDropLogMs_ > 1000u) {
        self->lastDropLogMs_ = now;
        LOG_ERR("SDCF", "glyph DROP(missing-in-font): U+%04X style %u not in .cpfont -> tofu (coverage gap, cached)",
                codepoint, styleIdx);
      }
      return nullptr;
    }
  }

  // Look up global glyph index via full intervals
  int32_t globalIdx = self->findGlobalGlyphIndex(s, codepoint);
  if (globalIdx < 0) {
    // [2026-10-27 丢字可观测] 字形不在本 .cpfont 覆盖区间 = 字库缺字(非堆问题)。
    //   这种 tofu 与上方 cooldown/低堆不同: 它是静态缺失(该码点永远画不出), 不会随堆回弹自愈。
    //   节流到约 1s 一条, 让用户在菜单卡顿/缺字时一眼区分"字库没这字"还是"堆被打穿"。
    // [2026-11-27 测宽二级缓存] 静态缺字回填负缓存: 后续同字测量直接命中, 免重复 SD 查询
    //   (字体覆盖缺口是固定集合, 建索引期每页重复白查 —— 真机 log U+FE54 每 2s 一条的根因)。
    self->wideCachePut(codepoint, styleIdx, 0, false);
    uint32_t now = millis();
    if (now - self->lastDropLogMs_ > 1000u) {
      self->lastDropLogMs_ = now;
      LOG_ERR("SDCF", "glyph DROP(missing-in-font): U+%04X style %u not in .cpfont -> tofu (coverage gap)",
              codepoint, styleIdx);
    }
    return nullptr;
  }

  // Pick overflow slot (ring buffer). Read into temporaries first so the
  // existing slot stays valid if SD I/O fails. Bookkeeping (count/next)
  // is deferred until after all I/O succeeds to avoid inconsistent state.
  uint32_t slot = self->overflowNext_;
  bool wasAtCapacity = (self->overflowCount_ == OVERFLOW_CAPACITY);

  // 作用: 喂 loopTask TWDT —— 本函数是逐字按需加载: 每次调用 = 一次完整的 open+seek+读元数据+
  //       seek+读位图 SD 往返(约 10~30ms)。当 prewarm 因堆紧张分不到 mini bitmap 而提前退出时,
  //       drawText 对整页每个字形都走到这里(8 槽 ring 不停逐出重读), 数百字形累计远超 5s 且
  //       无人喂狗 → TWDT(2026-09-18 跳转 156 页实测)。走到的每次调用必伴随一次 SD 往返,
  //       就地喂一次即可; 缓存命中在上方 1616 行已提前返回, 不会白喂。
  resetTaskWatchdogIfSubscribed();

  // Read glyph metadata into temporary
  // [2026-10-21 冷装载提速] 句柄常驻: 仅首次 miss 走 openFileForRead(FAT 路径解析, ~10-30ms),
  //   之后单字装载只剩 seek+read(~1-3ms)。句柄由 clearOverflow() 统一关闭(清缓存/析构全覆盖)。
  if (!self->overflowFileOpen_) {
    // 作用: Storage.openFileForRead(label, path, HalFile&) -> bool, 打开只读文件句柄
    if (!Storage.openFileForRead("SDCF", self->filePath_, self->overflowFile_)) {
      LOG_ERR("SDCF", "Overflow: failed to open .cpfont");
      self->sdNoteFailure("open");  // [2026-10-27 熔断] 计入连续失败, 满 16 次进冷却
      return nullptr;
    }
    self->overflowFileOpen_ = true;
  }
  HalFile& file = self->overflowFile_;

  EpdGlyph tempGlyph = {};
  uint32_t glyphFileOff = s.glyphsFileOffset + static_cast<uint32_t>(globalIdx) * sizeof(EpdGlyph);
  if (!file.seekSet(glyphFileOff)) {
    LOG_ERR("SDCF", "Overflow: failed to seek to glyph for U+%04X style %u", codepoint, styleIdx);
    self->closeOverflowFile();  // 流状态不可信, 关闭待下次 miss 重开
    self->sdNoteFailure("seek-glyph");
    return nullptr;
  }
  if (file.read(reinterpret_cast<uint8_t*>(&tempGlyph), sizeof(EpdGlyph)) != sizeof(EpdGlyph)) {
    LOG_ERR("SDCF", "Overflow: failed to read glyph metadata for U+%04X style %u", codepoint, styleIdx);
    self->closeOverflowFile();  // 流状态不可信, 关闭待下次 miss 重开
    self->sdNoteFailure("read-glyph");
    return nullptr;
  }
  // [2026-11-27 测宽二级缓存] 元数据成功取到 → 回填正缓存(绘制态也回填, 后续测量态受益);
  //   只存静态事实(advanceX 与字体文件绑定不变), 冷却/低堆等瞬态失败不会走到这里、不污染缓存。
  self->wideCachePut(codepoint, styleIdx, tempGlyph.advanceX, true);

  // Read bitmap data into temporary (if any)
  // [2026-10-13 方向A] 测量态(measure==true)只取 advanceX 度量, 跳过位数组分配与 SD 读:
  //   索引构建期长行排版反复走 onGlyphMiss 拉位图会挤占 decodeToUtf8 的 lineMap 等连续堆块(见 Encoding.cpp)。
  //   度量只需 advanceX, 已在上方 tempGlyph 元数据读中取得, 故无需位图。
  uint8_t* tempBitmap = nullptr;
  uint32_t tempBitmapCap = 0;
  bool reusedBuffer = false;  // true=复用目标槽旧缓冲(本次零分配零释放)
  if (!measure && tempGlyph.dataLength > 0) {
    // [2026-10-27 槽内缓冲复用·掐断垃圾源] 优先复用目标槽旧位图缓冲(容量够就直接用):
    //   旧行为 = 每次装载 new 位图 + 每次淘汰 free 位图(全进墓碑排 2s) → 密集页每页
    //   60~90 次 new/free ≈ 12~20KB 僵尸在堆里滚动 → free 跌破 8KB → mini 被紧急阀拆除
    //   → largest 钉 7156 → SD 失败风暴; 2s 后墓碑过期收割又恢复(用户观察"翻回去字又
    //   出来了"= 垃圾过期, 非碎片化自愈)。复用后: 同尺寸级字形轮转零分配零释放, 墓碑
    //   只在"新字形比槽旧缓冲大"时偶发。UI 菜单路径同样受益。
    if (wasAtCapacity && self->overflow_[slot].bitmap != nullptr &&
        self->overflow_[slot].bitmapCap >= tempGlyph.dataLength) {
      tempBitmap = self->overflow_[slot].bitmap;
      tempBitmapCap = self->overflow_[slot].bitmapCap;
      reusedBuffer = true;
    } else {
      tempBitmap = new (std::nothrow) uint8_t[tempGlyph.dataLength];
      if (!tempBitmap) {
        LOG_ERR("SDCF", "Overflow: failed to allocate %u bytes for U+%04X bitmap", tempGlyph.dataLength, codepoint);
        return nullptr;
      }
    }
    if (!file.seekSet(s.bitmapFileOffset + tempGlyph.dataOffset)) {
      LOG_ERR("SDCF", "Overflow: failed to seek to bitmap for U+%04X", codepoint);
      if (!reusedBuffer) delete[] tempBitmap;
      self->closeOverflowFile();  // 流状态不可信, 关闭待下次 miss 重开
      self->sdNoteFailure("seek-bitmap");
      return nullptr;
    }
    if (file.read(tempBitmap, tempGlyph.dataLength) != static_cast<int>(tempGlyph.dataLength)) {
      LOG_ERR("SDCF", "Overflow: failed to read bitmap for U+%04X", codepoint);
      if (!reusedBuffer) delete[] tempBitmap;
      self->closeOverflowFile();  // 流状态不可信, 关闭待下次 miss 重开
      self->sdNoteFailure("read-bitmap");
      return nullptr;
    }
  }

  // [2026-10-27 熔断] 本次 SD 往返(元数据+位图)全部成功 → SD 健康, 清零失败计数。
  self->sdNoteSuccess();

  // All reads succeeded — commit to slot and advance ring buffer
  if (wasAtCapacity) {
    // [2026-10-26 跨核 UAF 修复] 被逐出槽的旧位图可能正被另一核 drawText 读取,
    //   改走墓碑延迟释放(槽结构体本身在下一行被原地覆写, 属已知残留竞态,
    //   命中需"读槽与回收同一槽"精确交织, 概率远低于整块 delete[] 竞态)。
    // [2026-10-27 槽内缓冲复用] 复用缓冲时旧指针就是新指针, 严禁 free;
    //   measure 态提交(无位图)时旧缓冲放掉走墓碑(测量装载主要发生在索引构建期, 低频)。
    if (!reusedBuffer && self->overflow_[slot].bitmap != nullptr) {
      deferredFreeFontBlock(self->overflow_[slot].bitmap);
    }
  } else {
    self->overflowCount_++;
  }
  self->overflowNext_ = (slot + 1) % OVERFLOW_CAPACITY;
  self->overflow_[slot].glyph = tempGlyph;
  self->overflow_[slot].bitmap = tempBitmap;
  self->overflow_[slot].bitmapCap = tempBitmapCap;
  self->overflow_[slot].codepoint = codepoint;
  self->overflow_[slot].styleIdx = styleIdx;

  // LOG_DBG("SDCF", "Overflow: loaded U+%04X style %u on demand (slot %u/%u)", codepoint, styleIdx, slot,
  //         OVERFLOW_CAPACITY);

  return &self->overflow_[slot].glyph;
}

bool SdCardFont::isOverflowGlyph(const EpdGlyph* glyph) const {
  for (uint32_t i = 0; i < overflowCount_; i++) {
    if (&overflow_[i].glyph == glyph) return true;
  }
  return false;
}

const uint8_t* SdCardFont::getOverflowBitmap(const EpdGlyph* glyph) const {
  for (uint32_t i = 0; i < overflowCount_; i++) {
    if (&overflow_[i].glyph == glyph) {
      return overflow_[i].bitmap;
    }
  }
  return nullptr;
}

SdCardFont* SdCardFont::fromMissCtx(void* ctx) { return static_cast<OverflowContext*>(ctx)->self; }

void SdCardFont::reapTombstonesNow() {
  // [2026-10-27 墓碑饿死修复] 公开收割入口(见 SdCardFont.h 注释)。
  //   供 render 跳帧等「不走字形查找」的路径调用; 收割只 free 已过宽限期的堆块, 不碰 SD。
  reapFontTombstones();
}

void SdCardFont::reapTombstonesForce() {
  // [2026-11-03 Fix A] 强制收割入口: 绕过 2s 宽限期, 物理释放环 + 溢出 FIFO 内的【全部】墓碑堆块。
  //   仅允许在「退出阅读器 onExit」路径调用 —— 该路径经 ActivityManager::exitActivity() 持有
  //   RenderLock(renderingMutex), 渲染任务(core1)须先取此锁才能 render()(renderTaskLoop 内的
  //   RenderLock lock 在 currentActivity->render 之前), 故 onExit 期间渲染任务被挡在锁外,
  //   绝无并发读这些字体数组的可能, 强制释放零 UAF 窗口。
  //   作用: 退出时 releaseRenderCache() 把字形/advance 缓存经 deferredFreeFontBlock 推入墓碑环
  //   (freedAtMs=now), 若无本调用, 这些块要等 2s 后才被普通收割释放; 而退出后落在内置 UI 屏
  //   (最近阅读/主页)不再触碰 SD 字体 → 无人触发 reap → 整块 ~29KB 浮亏在环里把堆切碎
  //   (largest 30.9KB→8.4KB 实证)。本调用立即把它们真正还给堆。
  reapFontTombstones(true);
}
