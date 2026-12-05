#include "NvsStore.h"

#include <Logging.h>

#include "WifiCredentialStore.h"  // WifiCredentialStore::getInstance().clearAll() —— 清缓存时连带清除已存 Wi-Fi 凭据

NvsStore& NvsStore::instance() {
  static NvsStore inst;
  return inst;
}

bool NvsStore::begin() {
  // 【作用】打开 NVS 命名空间。Preferences::begin 内部调用 nvs_open, Arduino-ESP32 框架已在
  //        启动早期完成 nvs_flash_init()(默认分区表含 nvs 分区), 这里直接 open 即可。
  // 【入参】kNamespace —— 本应用专用命名空间, 与 WiFi/其它组件隔离；false=read-write。
  // 【返回值】bool —— 成功返回 true 并将 ready_ 置位；失败记录错误并返回 false。
  if (prefs_.begin(kNamespace, false)) {
    ready_ = true;
  } else {
    LOG_ERR("NVS", "Failed to open NVS namespace '%s' (partition missing?)", kNamespace);
    ready_ = false;
  }
  return ready_;
}

bool NvsStore::hasBootPassword() const {
  if (!ready_) return false;
  return prefs_.isKey(kKeyBootPw);
}

bool NvsStore::getBootPassword(std::string& out) const {
  if (!ready_ || !prefs_.isKey(kKeyBootPw)) return false;
  // getString 返回 arduino String, 经 c_str() 构造 std::string(避免隐式转换差异)
  out = prefs_.getString(kKeyBootPw, "").c_str();
  return true;
}

void NvsStore::setBootPassword(const std::string& pw) {
  if (!ready_) return;
  prefs_.putString(kKeyBootPw, pw.c_str());
  LOG_INF("NVS", "Boot password saved (%zu chars)", pw.size());
}

void NvsStore::clearBootPassword() {
  if (!ready_) return;
  prefs_.remove(kKeyBootPw);
  LOG_INF("NVS", "Boot password cleared");
}

bool NvsStore::hasPowerOffScreen() const {
  if (!ready_) return false;
  return prefs_.isKey(kKeyPowerOffScreen);
}

uint8_t NvsStore::getPowerOffScreen() const {
  if (!ready_) return 0;  // POWER_OFF_DEFAULT
  return prefs_.getUChar(kKeyPowerOffScreen, 0);
}

void NvsStore::setPowerOffScreen(uint8_t v) {
  if (!ready_) return;
  prefs_.putUChar(kKeyPowerOffScreen, v);
}

bool NvsStore::hasShowButtonLabels() const {
  if (!ready_) return false;
  return prefs_.isKey(kKeyShowButtonLabels);
}

uint8_t NvsStore::getShowButtonLabels() const {
  if (!ready_) return 1;  // 默认显示标签
  return prefs_.getUChar(kKeyShowButtonLabels, 1);
}

void NvsStore::setShowButtonLabels(uint8_t v) {
  if (!ready_) return;
  // 归一化: 非 0 一律记 1, 避免脏值(如 2/255)导致后续读取歧义。
  const uint8_t norm = v ? 1 : 0;
  prefs_.putUChar(kKeyShowButtonLabels, norm);
  LOG_INF("NVS", "Show Button Labels saved: %u", norm);
}

bool NvsStore::hasUploadBookProgress() const {
  if (!ready_) return false;
  return prefs_.isKey(kKeyUploadBookProgress);
}

uint8_t NvsStore::getUploadBookProgress() const {
  if (!ready_) return 0;  // 默认关闭(用户 2026-10-26 拍板)
  return prefs_.getUChar(kKeyUploadBookProgress, 0);
}

void NvsStore::setUploadBookProgress(uint8_t v) {
  if (!ready_) return;
  // 归一化: 非 0 一律记 1, 避免脏值(如 2/255)导致后续读取歧义。
  const uint8_t norm = v ? 1 : 0;
  prefs_.putUChar(kKeyUploadBookProgress, norm);
  LOG_INF("NVS", "Upload Book Progress saved: %u", norm);
}

// ---- 首页选中功能按钮下标(跨静默重启/断电保留, 见 NvsStore.h 顶部说明) ----
// [2026-10-14] 由 HomeActivity 在 onEnter / 选择变更时读写: getHomeSelectedIndex() 取上次保存的下标,
//   setHomeSelectedIndex(idx) 把当前选中项下标写回。用 int(32 位)是为了能用 -1 表示"无记录"
//   (有效下标 0..3 与该语义不冲突); Preferences::getInt 原生支持。键 "homesel" 在命名空间 crosspt。

// 【作用】读取首页上次保存的选中功能按钮下标。
// 【入参】无。
// 【返回值】int —— 已保存的下标(0..getMenuItemCount()-1); NVS 未初始化/无记录时返回 -1。
int NvsStore::getHomeSelectedIndex() const {
  if (!ready_) return -1;
  // 作用: prefs_.getInt(key, default) -> int, 键不存在时返回 default(此处 -1=无记录)。
  return prefs_.getInt(kKeyHomeSelectedIndex, -1);
}

// 【作用】写入首页选中功能按钮下标到 NVS。
// 【入参】idx —— 选中功能按钮的网格下标(0=Book,1=Folders,2=Settings,3=Cloud, 应已钳制在合法范围)。
// 【返回值】无。NVS 未初始化时静默跳过(降级: 重启后回退静态 lastSelectorIndex)。
void NvsStore::setHomeSelectedIndex(int idx) {
  if (!ready_) return;
  // 作用: prefs_.putInt(key, v) —— 把 32 位整数写入 NVS(命名空间 crosspt, 键 "homesel")。
  prefs_.putInt(kKeyHomeSelectedIndex, idx);
  LOG_DBG("NVS", "Home selected index saved: %d", idx);
}

bool NvsStore::getPowerOffWallpaperPath(std::string& out) const {
  if (!ready_ || !prefs_.isKey(kKeyPowerOffWallpaper)) return false;
  // 【作用】prefs_.getString(key, default) -> String: 从 NVS 读字符串, 键不存在时返回默认值。
  //        经 .c_str() 转 std::string 返回(与 getBootPassword 同款写法, 避免 String/std::string 隐式转换差异)。
  // 【返回值】true=读到有效路径(out 已赋值); false=NVS 未初始化或无记录(SleepActivity 据此回退目录扫描)。
  out = prefs_.getString(kKeyPowerOffWallpaper, "").c_str();
  return !out.empty();  // 空串视为"无记录", 避免存了空路径还去解码
}

void NvsStore::setPowerOffWallpaperPath(const std::string& path) {
  if (!ready_) return;
  // 【作用】prefs_.putString(key, value): 把字符串写入 NVS(长度上限受 NVS 单条目限制, 路径一般 < 255 字符)。
  prefs_.putString(kKeyPowerOffWallpaper, path.c_str());
  LOG_INF("NVS", "Power-off wallpaper path saved: %s", path.c_str());
}

void NvsStore::clearPowerOffWallpaperPath() {
  if (!ready_) return;
  // 【作用】prefs_.remove(key): 删除该键; 下次 getPowerOffWallpaperPath 返回 false, 走目录扫描回退。
  prefs_.remove(kKeyPowerOffWallpaper);
  LOG_INF("NVS", "Power-off wallpaper path cleared");
}

bool NvsStore::hasShownFirstBootScanQR() const {
  if (!ready_) return false;
  // 【作用】prefs_.isKey(key) -> bool: 判断该键是否存在。
  //       用"键是否存在"当标记而非读值, 省一次取值; 语义等价(键存在 = 已展示过扫码页)。
  // 【返回值】true=已展示过(下次启动不再自动打开); false=首次开机。
  return prefs_.isKey(kKeyFirstBootScanQR);
}

void NvsStore::setShownFirstBootScanQR() {
  if (!ready_) return;
  // 【作用】prefs_.putUChar(key, 1): 写入 1 字节标记(值固定为 1, 仅作"已展示"占位)。
  prefs_.putUChar(kKeyFirstBootScanQR, 1);
  LOG_INF("NVS", "First-boot ScanQR shown flag set (下次启动不再自动打开扫码页)");
}

// ---- 静默重启后续开记录(见 NvsStore.h 顶部 60-92 行的 type 枚举: 1 PhonePush / 2 VRCode /
//      3~5 传书页 / 6 图片查看器回文件浏览器 / 7 阅读器回文件浏览器) ----
// [2026-09-14] 记录由各 Activity 的 onExit 在 silentRestart() 前写入(setReopenFile(type, path)),
//   setup() 路由块消费(getReopenType()==N -> 对应续进动作)后 clearReopen() 归零。
//   仅 type=0 表示无记录, 路由块回主页; type 1~7 各有语义(见 NvsStore.h 注释), 不再"无定义"。

// 【作用】读续开记录类型。
// 【入参】无。
// 【返回值】uint8_t —— 0=无记录(NVS 未初始化/键不存在均归此值); 1=重启后按 getReopenPath() 路径打开文件。
uint8_t NvsStore::getReopenType() const {
  if (!ready_) return 0;
  // 作用: prefs_.getUChar(key, default) -> uint8_t, 键不存在时返回 default(此处 0=无记录)。
  return prefs_.getUChar(kKeyReopenType, 0);
}

// 【作用】读续开文件路径(仅在 getReopenType()==1 时有意义)。
// 【入参】out —— 输出型引用, 读到的 SD 卡绝对路径写回此处。
// 【返回值】bool —— true=读到非空路径; false=无记录/路径为空/NVS 未初始化(out 不被修改为有效值)。
bool NvsStore::getReopenPath(std::string& out) const {
  if (!ready_ || !prefs_.isKey(kKeyReopenPath)) return false;
  // 作用: prefs_.getString(key, default) -> String, 经 c_str() 构造 std::string(与 getBootPassword 同款写法)。
  out = prefs_.getString(kKeyReopenPath, "").c_str();
  return !out.empty();  // 空串视为无记录(存了空路径没有可打开的对象)
}

// 【作用】写入续进记录(type + 可选文件路径), 在 silentRestart() 前调用。
// 【入参】type —— 1=重启后按路径打开文件(PhonePush 续开); 2=重启后重进 VRCode 配对页(此值 path 传空串);
//        path —— type=1 时为要打开的文件 SD 卡绝对路径(建议 ≤ 255 字符)。
// 【返回值】无。NVS 未初始化时静默跳过(重启后路由块读不到记录, 回主页, 功能优雅降级)。
void NvsStore::setReopenFile(uint8_t type, const std::string& path) {
  if (!ready_) return;
  // 作用: prefs_.putUChar(key, v) / prefs_.putString(key, v) —— 各写一个 NVS 键值条目。
  //   两条 put 原子性: NVS 逐条提交, 重启发生在两写之间时最坏只留下 type 而无 path,
  //   路由块对"读不到路径"按无记录处理(回主页), 不会误开(type=2 本就不读路径, 不受影响)。
  prefs_.putUChar(kKeyReopenType, type);
  prefs_.putString(kKeyReopenPath, path.c_str());
  LOG_INF("NVS", "Reopen record saved (type=%u, path=%s)", type, path.c_str());
}

// 【作用】清除续开记录(type 键删除, 路径键一并删除)。
// 【入参】无。【返回值】无。
void NvsStore::clearReopen() {
  if (!ready_) return;
  // 作用: prefs_.remove(key) —— 删除单个键; type 删掉后 getReopenType() 回落到默认 0(无记录)。
  prefs_.remove(kKeyReopenType);
  prefs_.remove(kKeyReopenPath);
  LOG_INF("NVS", "Reopen record cleared");
}

// ---- 阅读次数节流计数器(见 NvsStore.h: 每本书独立计数, key = "rc_" + 特征码) ----
// [2026-09-24 改造] 由 ReadProgressReporter 在每次阅读会话结束时读写: getReadCountForBook(bookId) 取该书旧值
//   判断本读是否触发上报, setReadCountForBook(bookId, c+1) 把自增后的值写回。用 int 而非 uint8_t 以容纳
//   单书全生命周期累计(只增不减)。

// 【作用】读取某书已记录的阅读次数(本读之前的累计值)。
// 【入参】bookId —— 图书内容特征码(8 位 hex), per-book 计数的 key。
// 【返回值】int —— 该书累计阅读次数; NVS 未初始化/无记录时返回 0(降级为"首次即上报", 不影响功能)。
int NvsStore::getReadCountForBook(const std::string& bookId) const {
  if (!ready_) return 0;
  // 作用: prefs_.getInt(key, default) -> int, 键不存在时返回 default(此处 0=该书从未记录)。
  const std::string key = std::string(kKeyReadCountPrefix) + bookId;
  return prefs_.getInt(key.c_str(), 0);
}

// 【作用】写入某书自增后的阅读次数到 NVS。
// 【入参】bookId —— 特征码; v —— 新的计数值(调用方负责 +1)。
// 【返回值】无。NVS 未初始化时静默跳过(节流降级)。
void NvsStore::setReadCountForBook(const std::string& bookId, int v) {
  if (!ready_) return;
  // 作用: prefs_.putInt(key, v) —— 把 32 位整数写入 NVS(命名空间 crosspt, 键 "rc_<特征码>")。
  const std::string key = std::string(kKeyReadCountPrefix) + bookId;
  prefs_.putInt(key.c_str(), v);
  LOG_DBG("NVS", "Read count [%s] = %d", bookId.c_str(), v);
}

// ---- 阅读时长"待提交缓存"累加器(见 NvsStore.h: 每本书独立, key = "rt_" + 特征码) ----
// [2026-09-24] 由 ReadProgressReporter 在每次阅读会话结束时读写: getReadTimeForBook(bookId) 取该书已缓存分钟,
//   与本次会话分钟相加; 若为提交点(settleReadingTime 内部判断)则随 setBookProgress 一并提交并清零,
//   否则写回累加值(不连网)。用 int 容纳单书全生命周期累计分钟(只增到 flush 才归零)。

// 【作用】读取某书已缓存的"待提交分钟"。
// 【入参】bookId —— 图书内容特征码(8 位 hex), 作 per-book 缓存的 key。
// 【返回值】int —— 该书累计待提交分钟(本会话之前的); NVS 未初始化/无记录时返回 0(降级为仅本次会话分钟)。
int NvsStore::getReadTimeForBook(const std::string& bookId) const {
  if (!ready_) return 0;
  // 作用: prefs_.getInt(key, default) -> int, 键不存在时返回 default(此处 0=该书无待提交缓存)。
  const std::string key = std::string(kKeyReadTimePrefix) + bookId;
  return prefs_.getInt(key.c_str(), 0);
}

// 【作用】写入某书"待提交分钟缓存"到 NVS。
// 【入参】bookId —— 特征码; v —— 新的缓存分钟数(调用方负责读后算好: 0=提交后清零 / 累加值)。
// 【返回值】无。NVS 未初始化时静默跳过(降级)。
void NvsStore::setReadTimeForBook(const std::string& bookId, int v) {
  if (!ready_) return;
  // 作用: prefs_.putInt(key, v) —— 把 32 位整数写入 NVS(命名空间 crosspt, 键 "rt_<特征码>")。
  const std::string key = std::string(kKeyReadTimePrefix) + bookId;
  prefs_.putInt(key.c_str(), v);
  LOG_DBG("NVS", "Read time cache [%s] = %d min", bookId.c_str(), v);
}

bool NvsStore::clearAll() {
  if (!ready_) return false;
  // [2026-10-26 用户要求改] 不再 prefs_.clear() 全清 crosspt 命名空间 —— 逐键删除, 保留
  //   rc_<特征码> / rt_<特征码> 两类【图书数据】键(每本书阅读次数节流计数 + 待提交分钟缓存):
  //   清掉它们会让"5 周期节流"归零(下次阅读立即触发上传)且已累积未提交的阅读分钟丢失。
  //   ⚠️ crosspt 新增固定 key 时必须同步加进 kKeysToClear, 否则该键清缓存后残留。
  const char* const kKeysToClear[] = {
      kKeyBootPw,              // 开机密码
      kKeyPowerOffScreen,      // 关机画面选择
      kKeyPowerOffWallpaper,   // 关机壁纸路径
      kKeyFirstBootScanQR,     // 首次开机扫码标记 fbsqr(清掉后下次开机可能再弹扫码页, 既有预期)
      kKeyShowButtonLabels,    // 物理按键标签显示开关
      kKeyUploadBookProgress,  // 阅读进度上传开关
      kKeyHomeSelectedIndex,   // 首页选中功能按钮下标
      kKeyReopenType,          // 静默重启续开记录: 类型
      kKeyReopenPath,          // 静默重启续开记录: 路径
  };
  for (const char* key : kKeysToClear) {
    // 作用: prefs_.remove(key) —— 删除命名空间内指定键(键不存在时为 no-op, 不报错)。
    prefs_.remove(key);
  }
  const bool ok = ready_;  // 逐键 remove 无整体失败语义; ready_ 已确认为 true
  LOG_INF("NVS", "NVS namespace '%s' cleared (book data rc_*/rt_* preserved)", kNamespace);

  // [2026-09-04 用户要求] 清缓存时连带清除已存 Wi-Fi 凭据: WifiCredentialStore 用独立的 "crosspoint" 命名空间
  //   (与上面的 crosspt 不同), 上面的逐键删除够不着, 必须显式调用其 clearAll()。
  //   作用: WifiCredentialStore::getInstance().clearAll() —— 删 NVS("crosspoint"/"wifi")全部凭据 JSON
  //         + 清空 lastConnectedSsid(下次启动不再自动连旧网络)。其返回 void(内部自带 LOG), 故此处不判返回值。
  WifiCredentialStore::getInstance().clearAll();

  return ok;
}

// 【作用】恢复出厂专用的 NVS 全清(见 NvsStore.h 声明处注释): prefs_.clear() 删除 crosspt
//   命名空间全部键(9 个固定设置键 + rc_*/rt_* 图书阅读计数/分钟缓存), 并连带清 Wi-Fi 凭据。
//   与 clearAll() 的差异: clearAll 逐键删、保留图书数据键("清除缓存"用); 本函数全清("恢复出厂"用)。
// 【入参】无。
// 【返回值】bool —— true=prefs_.clear() 成功(或本就为空); false=NVS 未初始化, 无法操作。
bool NvsStore::clearAllForFactoryReset() {
  if (!ready_) return false;
  // 作用: Preferences::clear() —— 删除当前命名空间(crosspt)内全部键值对, 命名空间本身保留。
  //       返回 bool(成功 true)。恢复出厂语义下 rc_*/rt_* 图书数据键也在清除范围内(与"清除缓存"
  //       的保留策略相反), 故不再逐键、直接全清。
  const bool ok = prefs_.clear();
  LOG_INF("NVS", "NVS namespace '%s' fully cleared for factory reset (rc_*/rt_* included)", kNamespace);

  // 作用: WifiCredentialStore::getInstance().clearAll() —— 清独立 "crosspoint" 命名空间的已存
  //         Wi-Fi 凭据 + lastConnectedSsid(与 clearAll() 同款连带清除, 见上方注释)。
  WifiCredentialStore::getInstance().clearAll();

  return ok;
}
