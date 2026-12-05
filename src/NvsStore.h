#pragma once
#include <Preferences.h>
#include <cstdint>
#include <string>

// 【作用】NVS 封装单例：在 ESP32 默认 nvs 分区持久化"开机密码"与"关机画面"两项配置。
//   这两项属安全/体验相关设置, 按用户要求存于 NVS(而非 settings.json), 断电不丢且与 SD 卡无关。
//   用法：在 setup() 早期调用 NvsStore::instance().begin() 打开命名空间；其余地方用 instance() 读写。
//   若 NVS 分区不可用, begin() 返回 false, 相关功能优雅降级(开机密码不生效、关机画面回退默认)。
class NvsStore {
 public:
  static NvsStore& instance();

  // 【作用】打开(或创建) NVS 命名空间 crosspt, read-write。setup() 早期调用一次。
  // 【返回值】bool —— true=打开成功；false=失败(分区缺失等)。
  bool begin();

  // ---- 开机密码 ----
  // 【返回值】bool —— true=NVS 中已存在开机密码。
  bool hasBootPassword() const;
  // 【作用】读取已保存的开机密码到 out。
  // 【返回值】bool —— true=读取成功(out 有效)；false=无密码或尚未初始化。
  bool getBootPassword(std::string& out) const;
  // 【作用】写入/覆盖开机密码到 NVS(自由文本, 上限由调用方控制, 建议 ≤ 63 字符)。
  void setBootPassword(const std::string& pw);
  // 【作用】删除 NVS 中的开机密码(即"清除密码/禁用开机锁")。
  void clearBootPassword();

  // ---- 关机画面 ----
  // 【返回值】bool —— true=NVS 中已保存关机画面选择。
  bool hasPowerOffScreen() const;
  // 【返回值】uint8_t —— 关机画面枚举值(POWER_OFF_DEFAULT/AI_LOGO/CUSTOM)；无记录时返回 0(Default)。
  uint8_t getPowerOffScreen() const;
  // 【作用】写入/覆盖关机画面选择到 NVS。
  void setPowerOffScreen(uint8_t v);

  // ---- 物理按键标签显示开关(Show Button Labels) ----
  // [2026-09-04] 设置项"Show Button Labels"持久化到 NVS: 控制是否在屏上绘制物理按键提示条
  //   (BaseTheme::drawButtonHints / drawSideButtonHints)。与开机密码/关机画面同策略——断电不丢、不依赖 SD 卡。
  //   0=隐藏标签, 1=显示标签(默认)。存 NVS 而非 settings.json, 因该项由 BaseTheme 在渲染期实时读取,
  //   且希望无 SD 卡时也能记住用户选择。
  // 【返回值】bool —— true=NVS 中已保存该开关。
  bool hasShowButtonLabels() const;
  // 【返回值】uint8_t —— 1=显示(默认), 0=隐藏; 无记录时返回 1。
  uint8_t getShowButtonLabels() const;
  // 【作用】写入/覆盖该开关到 NVS(v 归一化为 0/1)。
  void setShowButtonLabels(uint8_t v);

  // ---- 阅读进度上传开关(Upload Book Progress) ----
  // [2026-10-26] 设置项"是否上传图书进度"持久化到 NVS: 控制退书时是否连网上报 setBookProgress。
  //   0=关闭(默认, 用户拍板), 1=启用。与 Show Button Labels 同策略——断电不丢、不依赖 SD 卡。
  //   闸门在 ReadProgressReporter 提交点判定处; 关闭期间 NVS 阅读计数/时长缓存照常推进(纯离线)。
  // 【返回值】bool —— true=NVS 中已保存该开关。
  bool hasUploadBookProgress() const;
  // 【返回值】uint8_t —— 1=启用, 0=关闭(默认); 无记录时返回 0。
  uint8_t getUploadBookProgress() const;
  // 【作用】写入/覆盖该开关到 NVS(v 归一化为 0/1)。
  void setUploadBookProgress(uint8_t v);

  // ---- 首页选中功能按钮下标(跨静默重启/断电保留) ----
  // [2026-10-14] 修复: 首页跳到 PhonePush(Cloud)再退出后, 若发生静默重启, 因原 lastSelectorIndex 是
  //   DRAM 静态变量(重启归零), 重启后 Home 选中项回到第 0 格(Book)而非 Cloud。改为存 NVS: 掉电/重启都保留,
  //   与 Show Button Labels 同策略(无 SD 卡时也记住)。有效值 0..3(对应 4 个功能按钮), -1 表示无记录。
  // 【返回值】int —— 已保存的选中项下标; NVS 未初始化/无记录时返回 -1(调用方回退到静态 lastSelectorIndex)。
  int getHomeSelectedIndex() const;
  // 【作用】写入首页选中项下标到 NVS(v 应已钳制在 0..getMenuItemCount()-1)。
  // 【入参】idx —— 选中功能按钮的网格下标(0=Book,1=Folders,2=Settings,3=Cloud)。
  // 【返回值】无。NVS 未初始化时静默跳过。
  void setHomeSelectedIndex(int idx);

  // ---- 关机壁纸图片路径(Custom 模式显示这张图) ----
  // 由 FileBrowserActivity 的「Set Power-off Wallpaper」菜单项写入: 用户在文件浏览器里
  // 选中一张 png/jpg/bmp, 路径存这里; SleepActivity 的 Custom 分支优先显示它, 没有记录
  // 或文件失效时才回退到 /Cloud/Image/ 目录首张图的旧逻辑(壁纸/封面/屏保混放, 取字典序首张)。
  // 【返回值】bool —— true=读取成功(out 为已保存路径); false=NVS 无记录或尚未初始化。
  bool getPowerOffWallpaperPath(std::string& out) const;
  // 【作用】写入/覆盖关机壁纸图片路径到 NVS(SD 卡绝对路径, 建议 ≤ 255 字符)。
  void setPowerOffWallpaperPath(const std::string& path);
  // 【作用】删除 NVS 中的关机壁纸路径记录(回退到目录扫描逻辑)。
  void clearPowerOffWallpaperPath();

  // ---- 静默重启后续进记录(type=1 PhonePush 续开 / 2 VRCode 重进 / 3~5 传书页重进) ----
  // [2026-09-14] 背景: 长运行 TLS 会话后堆碎片化, Activity 退出/进页时的 _prevFb 恢复、
  //   NimBLE 建栈或 Web 服务构造可能失败而触发 silentRestart —— 用户动作被打断, 重启后默认
  //   只能回主页。为此在重启【前】把「type + 可选路径」写入 NVS, 重启后 setup() 路由块按 type 续进:
  //     type=1: PhonePushActivity 确认打开已下载文件时 _prevFb 恢复失败 -> 按 getReopenPath()
  //             的路径续开(扩展名分派由 ReaderActivity::onEnter 完成), 用完即清;
  //     type=2: VRCodeActivity 的 NimBLE 建栈失败 -> 直接重进配对页(VR_BLE_RESTART_MAX=3 预算), 不读路径;
  //     type=3: PhoneTransferActivity 起服务时释放 _prevFb 后堆仍不足(<20KB) -> 重进手机传书页;
  //     type=4: CrossPointWebServerActivity(Computer Transfer 入口, STA 自动连网)同款 -> 重进电脑传书;
  //     type=5: CrossPointWebServerActivity 的"Other Transfer"流程(热点直入/模式选择入口)同款 ->
  //             重进 OtherTransferActivity 传书指南页(Confirm 可一键回到热点流程)。
  //     type=6: ImageViewerActivity 退出时 _prevFb 恢复失败 -> 按 getReopenPath() 的图片路径重开
  //             文件浏览器并定位到该图所在目录(选中本图), 即"回到打开图片前的界面+恢复目录结构",
  //             而非重开图片(用户 09-22 明确要求); 用完即清。
  //     type=7: 阅读器(PDF/EPUB/TXT/XTC 等)退出时 _prevFb 恢复失败 -> 按 getReopenPath() 的文件路径
  //             重开文件浏览器并定位到该文件所在目录(选中本文件), 与 type=6 完全同构(区别仅在来源:
  //             6=图片查看器, 7=阅读器); 即"回到打开文件前的界面+恢复目录结构", 而非重开文件/回主页
  //             (用户 09-04 在 PDF 退出场景明确同款要求); 用完即清。
  //     type=8: 阅读器由"最近阅读"(RecentBooksPickerActivity, 整行黑底反白的选择器)打开时退出
  //             _prevFb 恢复失败 -> 直接重进该选择器, 即"回到打开书之前的界面(最近阅读)", 而非回文件
  //             浏览器; 本 type 不读路径(回最近阅读界面无需定位到某文件); 与 type=7 完全同构(区别仅在
  //             来源: 7=文件浏览器/其它, 8=最近阅读); 用完即清。
  //             [2026-10-23 合并] 原 RecentBooksActivity(线框+图标样式)已并入选择器, 故不再区分
  //             "列表页/选择器"两种 type(原计划的 type=10 取消)。
  //   type=3/4/5 共用 transferRestartCount 预算(main.cpp, 连续超 3 次退回主页防死循环),
  //   Web 服务启动成功时 transferRestartBudgetReset() 清零。
  //   存 NVS(而非 RTC_NOINIT/SD): NVS 写入只需极少量堆, 低碎片场景可靠; 且不依赖 SD 卡。
  // 【返回值】uint8_t —— 0=无记录(默认); 1=按路径打开文件; 2=重进 VRCode; 3=重进 PhoneTransfer;
  //           4=重进 Computer Transfer; 5=重进 Other Transfer; 6=重开文件浏览器定位到图片目录;
  //           7=重开文件浏览器定位到阅读器文件目录; 8=重进最近阅读(RecentBooksPickerActivity);
  //           9=回主页(Home): 阅读器由首页继续阅读挂件/PhonePush/Web/KOReader 等"无文件目录来源"入口打开时退出,
  //             回主页而非错误地跳文件浏览器(用户 09-24 要求"记住上一级界面, 不能都跳 sdcard"); 其它值预留(回主页)。
  //           11=TXT 开书建索引需借帧(52KB)才能建完 → 重开【本书】(扩展名分派到 TxtReaderActivity), 原来源
  //             =FileBrowser; 12=同 11 但原来源=RecentBooks; 13=同 11 但原来源=None(其它入口); 三态把 readerOrigin_
  //             还原为原来源, 使重开后的 Back 仍回原来源界面(不退化回主页)。落盘前已以 eofReached_=1 写完整缓存,
  //             重开命中完整缓存即不再借帧, 差分快刷阅读会话(见 TxtReaderActivity::initializeReader 2026-10-26)。
  uint8_t getReopenType() const;
  // 【作用】读取续开文件路径。仅在 getReopenType()==1 时有意义(type=2 不读路径)。
  // 【入参】out —— 输出型引用, 读到的 SD 卡绝对路径写回此处。
  // 【返回值】bool —— true=读到非空路径; false=无记录/路径为空/NVS 未初始化。
  bool getReopenPath(std::string& out) const;
  // 【作用】写入续进记录(type + 可选文件路径)。在 silentRestart() 前调用。
  // 【入参】type —— 1=重启后按路径打开文件(原 PhonePush 续开语义, 现已不用); 2=重启后重进 VRCode 配对页(此值 path 传空串);
  //        7=重启后按路径重开文件浏览器并定位到阅读器文件所在目录(与 type=6 同路由, 仅来源不同);
  //        8=重启后重进最近阅读界面(RecentBooks, 不读 path);
  //        9=重启后回主页(Home, 不读 path): 首页继续阅读挂件/PhonePush/Web/KOReader 等入口退出时回主页;
  //        11/12/13=TXT 开书借帧构建完成后重开【本书】(11=原来源 FileBrowser / 12=RecentBooks / 13=None),
  //             路径分派到 TxtReaderActivity 并还原 readerOrigin_; 见 main.cpp 2026-10-26 路由分支。
  //        path —— type=1/7/11/12/13 时为要打开/重开的 SD 卡绝对路径; type=2/8/9 时传空串或未使用。
  // 【返回值】无。
  void setReopenFile(uint8_t type, const std::string& path);
  // 【作用】清除续进记录(type 归 0)。setup() 路由块消费后、以及非静默启动发现陈旧记录时调用。
  // 【入参】无。【返回值】无。
void clearReopen();

  // ---- 阅读次数节流计数器(每 READ_PROGRESS_CYCLE 次阅读触发一次 setBookProgress, 每本书独立计数) ----
  // [2026-09-24 改造] 计数由"全局一个"改为"每本书独立": key = 前缀 "rc_" + 图书内容特征码(8 位 hex)。
  //   故新书有自己独立的周期(第 1 读即上报), 不会因为全局计数而永远对不上上报边界(用户明确否决全局计数)。
  //   仍存 NVS(而非静态变量): 本设备频繁静默重启/断电, 内存计数器会归零使节流失效; NVS 断电不丢。
  //   用 int(32 位)而非 uint8_t: 单书计数只增不减, 设备/单书生命周期内可能超过 255; int 远够用且 Preferences::getInt 原生支持。
  //   键长: "rc_"(3) + 特征码(8) = 11 ≤ NVS 键上限 15, 安全; 命名空间 crosspt, 与开机密码/续开记录同分区。
  //   读写在主循环线程(NVS API 线程安全, 但避免在 pthread worker 内写)。
  // 【入参】bookId —— 图书内容特征码(8 位 hex, 来自 FeatureCode::computeFileFeatureCode), 作 per-book 计数的 key。
  // 【返回值】int —— 该书已记录的"阅读次数"(本读之前的累计值); 无记录/未初始化时返回 0。
  int getReadCountForBook(const std::string& bookId) const;
  // 【作用】写入某书的"阅读次数"计数到 NVS(自增后的值)。
  // 【入参】bookId —— 特征码; v —— 新的计数值(调用方负责 c+1)。
  // 【返回值】无。NVS 未初始化时静默跳过(节流降级为"每次都上报", 不影响功能)。
  void setReadCountForBook(const std::string& bookId, int v);

  // ---- 阅读时长"待提交缓存"累加器(每 READ_PROGRESS_CYCLE 周期才 flush 一次, 每本书独立) ----
  // [2026-09-24] 背景: setBookProgress 的 time(阅读分钟)按 5 周期节流, 仅周期内首次阅读才连网上报;
  //   但"非提交周期"的阅读时长并非作废——用户要求把每个周期的阅读分钟累积到一个 per-book 缓存,
  //   等到该提交的那一次, 把缓存 + 本次会话分钟一并提交, 避免中间周期的时间丢失。
  //   缓存 key = 前缀 "rt_" + 图书内容特征码(8 位 hex), 与 "rc_" 阅读次数计数同构、同命名空间(crosspt)、
  //   同持久策略(NVS, 跨静默重启/断电不丢)。每次会话结束: 读缓存 cached → 加本次分钟 minutes →
  //   若该会话是提交点(report==true)则把累计值提交并清零; 否则仅把缓存写回(累加)不连网。
  //   符合 DRAM 铁律: 仅用 NVS + 函数, 无新增全局/静态变量。键长: "rt_"(3) + 特征码(8) = 11 ≤ 15, 安全。
  // 【入参】bookId —— 图书内容特征码(8 位 hex); v —— 缓存的待提交分钟数(调用方负责读后算好)。
  // 【返回值】int —— 该书已缓存的分钟数(本会话之前的累计值); 无记录/未初始化时返回 0。
  int getReadTimeForBook(const std::string& bookId) const;
  // 【作用】写入某书"待提交分钟缓存"到 NVS。
  // 【入参】bookId —— 特征码; v —— 新的缓存分钟数(0=提交后清零 / 或累加后的新值)。
  // 【返回值】无。NVS 未初始化时静默跳过(降级: 时间不累积, 但单次上报仍按本次会话分钟)。
  void setReadTimeForBook(const std::string& bookId, int v);

// ---- 首次开机已展示扫码页标记 ----
  // [2026-08-29 用户要求] 首次开机(含首次刷机后)主动打开 ScanQR 界面; 展示过一次后把标记写成 1,
  //   之后每次 setup() 启动读到 1 就不再打开, 走常规启动路由。
  //   用 NVS(而非 settings.json / APP_STATE)是因为它不依赖 SD 卡, 未插卡时也能正确记住。
  // 【返回值】bool —— true=已经展示过 ScanQR(标记=1); false=从未展示过(首次开机)。
  bool hasShownFirstBootScanQR() const;
  // 【作用】把"已展示首次开机扫码页"标记写入 NVS(值固定为 1)。
  void setShownFirstBootScanQR();

  // ---- 整命名空间清空(供"清除缓存"功能的 NVS 复位) ----
  // 【作用】删除本应用 NVS 命名空间(crosspt)内的全部键: 开机密码(bootpw) / 关机画面选择(poffscr) /
  //        关机壁纸路径(poffwp) / 首次开机扫码标记(fbsqr)。命名空间本身保留(下次读写自动重建)。
  //        等价于依次 remove 这 4 个键; 与"恢复出厂 NVS 设置"语义一致, 但不触碰 WiFi 等其它命名空间。
  // 【返回值】bool —— true=清空成功(或命名空间本就为空); false=NVS 未初始化(begin() 未成功, 无法操作)。
  bool clearAll();

  // ---- 整命名空间清空(供"恢复出厂设置"的 NVS 复位) ----
  // 【作用】恢复出厂专用的 NVS 全清: 与 clearAll()(逐键保留 rc_*/rt_* 图书数据)不同, 本函数
  //        直接 prefs_.clear() 删除 crosspt 命名空间【全部键】—— 9 个固定设置键 + rc_<特征码>/
  //        rt_<特征码> 图书阅读计数/分钟缓存一个不留, 并连带清 Wi-Fi 凭据(crosspoint 命名空间)。
  //        命名空间本身保留, 下次读写自动重建。
  // 【入参】无。
  // 【返回值】bool —— true=清空成功(或本就为空); false=NVS 未初始化(begin() 未成功, 无法操作)。
  bool clearAllForFactoryReset();

 private:
  NvsStore() = default;
  mutable Preferences prefs_;  // mutable: 供 const 读取接口(isKey/getUChar)在只读语义下访问 NVS
  bool ready_ = false;
  static constexpr const char* kNamespace = "crosspt";
  static constexpr const char* kKeyBootPw = "bootpw";
  static constexpr const char* kKeyPowerOffScreen = "poffscr";
  static constexpr const char* kKeyPowerOffWallpaper = "poffwp";
  static constexpr const char* kKeyFirstBootScanQR = "fbsqr";
  static constexpr const char* kKeyShowButtonLabels = "btnlbl";  // 物理按键标签显示开关(Show Button Labels)
  static constexpr const char* kKeyUploadBookProgress = "uplbp";  // [2026-10-26] 阅读进度上传开关(Upload Book Progress)
  static constexpr const char* kKeyHomeSelectedIndex = "homesel";  // [2026-10-14] 首页选中功能按钮下标(跨静默重启/断电保留)
  static constexpr const char* kKeyReopenType = "reopnT";        // 静默重启续开记录: 类型(1=按路径打开文件)
  static constexpr const char* kKeyReopenPath = "reopnP";        // 静默重启续开记录: 文件 SD 卡绝对路径
  static constexpr const char* kKeyReadCountPrefix = "rc_";      // [2026-09-24] per-book 阅读次数计数 key 前缀; 完整 key = "rc_" + 8位特征码(≤15字符)
  static constexpr const char* kKeyReadTimePrefix = "rt_";       // [2026-09-24] per-book 阅读"待提交分钟"缓存 key 前缀; 完整 key = "rt_" + 8位特征码(≤15字符), 与 rc_ 同命名空间/同持久策略
};
