#include "CloudBookDownloadActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>

#include <ArduinoJson.h>
#include <HalStorage.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <memory>
#include <mutex>
#include <pthread.h>
#include "network/TaskWorker.h"  // TaskWorker::instance().submit()：常驻后台线程, 承接所有 pthread 网络任务
#include <string>
#include <unordered_set>
#include <vector>

#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "I18nKeys.h"
#include "activities/ActivityManager.h"
#include "network/HttpApi.h"        // Http::DONAME
#include "network/HttpDownloader.h" // HttpDownloader::downloadToFileResume
#include "network/ReaderApi.h"      // ReaderApi::setTaskFinish / CloudFileItem
#include "network/WifiReconnect.h"  // connectSavedWifiBlocking（worker 内自行按需联网, 避免关联前忙轮询饿死 IDLE0）
#include "WifiCredentialStore.h"     // WIFI_STORE 宏 + WifiCredential / getLastConnectedSsid()/findCredential()/getCredentials()
#include "SdCardFontSystem.h"  // [2026-11-30 方案A] 全局 sdFontSystem: 进入本界面卸载 SD 字库并抑制重载, 全页走内置简体字
#include "PersistableStore.h"  // PersistableStoreBase::writeDocToFile / readDocFromFile
#include <HalDisplay.h>  // 全局 display 对象: releasePrevFrameBuffer()/ensurePrevFrameBuffer()/forceFullClearNext()/forceSoftClearNext()
#include "SilentRestart.h"  // silentRestart(): 软重启整理堆碎片(跳过启动屏直进主页)
#include <esp_heap_caps.h>  // heap_caps_get_largest_free_block: 释放 _prevFb 前后打印【最大连续块】(largest 才是 TLS 握手的真正瓶颈)

#include <WiFi.h>  // WiFi.status()/localIP()/mode()/getMode()（判断/控制射频）

static const char* const TAG = "CloudDL";

// 落盘记录路径: 记已完成项 id,供重进/重启后续传。
static constexpr const char* kDlStatePath = "/.aireader/cloud_dl_state.json";

// [e39p1 低内存救急 2026-08-31] 首帧渲染完成后才释放 _prevFb 的延迟(ms)。值取 1500 与 PhoneTransferActivity
//   对齐(下载是长耗时传输, 给首帧列表充分时间推到面板再回收基准帧); 释放过早会打断首帧差分。
static constexpr unsigned long kReleasePrevFbDelayMs = 1500;

namespace {

// 列表行高/内边距(与截图一致: 无图标, 顶行百分比/大小/状态, 进度条, 底部文件名,
// 圆角线框画在 row 最外缘, 内容统一内缩不压线)。
// [2026-12-01 分页] 原 constexpr int kRowH = 120 已删: 行高自 2026-11-21 起随状态动态计算,
//   它只被旧的"固定行高滚动钳制"引用, 该钳制已被 scrollOffset_ ≤ total-1 取代。
constexpr int kInnerPad = 16;        // 行内左右边距(内容相对线框的内缩)
constexpr int kGapTop = 14;          // 顶行文字距行顶
constexpr int kGapStatusBar = 20;    // [2026-11-21] 状态行与进度条的间距(进度条上边距; 实机反馈 10px 太挤, +10 -> 20)
constexpr int kGapTextBar = 10;      // 进度条与文件名的间距(进度条下边距; 非 DOWNLOADING 行则退回"顶行-文件名"间距)
constexpr int kBarH = 8;             // [2026-11-21] 进度条高度(px)
constexpr int kGapBarPct = 5;        // [2026-11-21] 进度条与右侧百分比文字的间距(px)
constexpr int kRowGap = 8;           // [2026-11-21 动态行框] 行与行线框之间的间距(原固定行高 120 - 框高 112)
constexpr int kRowBottomPad = 8;     // [2026-11-21 动态行框] 文件名行底到线框底边的内边距
// [2026-11-21 低堆节流] 进度步进重绘的最小间隔(ms): 见 loop() 节流注释。项翻转重绘不受限。
constexpr unsigned long kProgressRedrawMinMs = 2500;
constexpr int kStatusFont = UI_12_FONT_ID;
constexpr int kTitleFont = NOTOSANS_14_FONT_ID;  // [2026-08-19] activity 标题字号 UI_12→NOTOSANS_14

// 【作用】FNV-1a 32 位哈希: 把字符串映成稳定的 32 位摘要, 供文件名超长截断后的去重后缀使用。
// 【入参】s — 待哈希字符串(完整清洗名, 截断前)。
// 【返回值】uint32_t — 哈希值; 相同输入恒得相同值, 保证下载/续传/setTaskFinish 上报/消费侧打开路径完全一致。
static uint32_t fnv1a32(const std::string& s) {
  uint32_t h = 2166136261u;  // FNV offset basis
  for (unsigned char c : s) {
    h ^= c;
    h *= 16777619u;  // FNV prime
  }
  return h;
}

// 【作用】文件名清洗: 替换路径分隔符及若干非法字符为下划线(同调度器); 并强制把组件长度压到
//        FAT32 长文件名(LFN, FF_MAX_LFN=255)安全上限以内, 避免 Storage.open(O_WRITE|O_CREAT)
//        因文件名过长返回 FR_INVALID_NAME -> FILE_ERROR(下载失败, result=2)。
//        【2026-09-02 修复】实测 Gutenberg #19031 书名清洗后达 278 字符, 超 255 上限 27 字符, 导致
//        downloadToFileResume 在"打开文件写"一步必失败。超长时截断前缀并追加 8 位 FNV 哈希后缀
//        (基于完整清洗名), 既保证组件 <= kMaxFatName, 又避免"不同项前 N 字相同被截到同一名互相覆盖"
//        (确定性后缀 -> 下载/续传/localFileComplete/setTaskFinish 上报路径完全一致, 消费侧也能打开)。
// 【入参】name — 原始文件名。
// 【返回值】std::string — 清洗后且长度受控(<=255)的安全文件名。
std::string sanitizeFileName(const std::string& name) {
  static const struct { const char* from; char to; } kUnicodeMap[] = {
      {"\u2014", '-'}, {"\u2013", '-'}, {"\u201C", '"'}, {"\u201D", '"'},
      {"\u2018", '\''}, {"\u2019", '\''}, {"\u00A0", ' '},
  };
  std::string out = name;
  for (const auto& m : kUnicodeMap) {
    size_t pos = 0;
    const size_t flen = strlen(m.from);
    while ((pos = out.find(m.from, pos)) != std::string::npos) {
      out.replace(pos, flen, 1, m.to);
      pos += 1;
    }
  }
  for (char& c : out) {
    if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>') c = '_';
  }
  if (out.empty()) out = "book";
  // FAT32 LFN 单组件上限 255; 预留扩展名(<=5, 如 .jpeg/.webp)+ 余量, 故 base 上限取 240。
  // 截断发生时追加 "_%08x"(FNV 哈希, 基于截断前完整清洗名, 保证确定性), 最终长度 keep+9 <= 240 << 255。
  constexpr size_t kMaxFatName = 240;
  if (out.size() > kMaxFatName) {
    char suf[16];
    snprintf(suf, sizeof(suf), "_%08x", (unsigned)fnv1a32(out));
    const size_t sufLen = strlen(suf);  // = 9 ("_" + 8 hex)
    const size_t keep = (kMaxFatName > sufLen) ? (kMaxFatName - sufLen) : 0;
    out = out.substr(0, keep) + suf;
  }
  return out;
}

// 【作用】去掉文件名末尾的 ".xxx" 后缀(如 "三生三世.epub" -> "三生三世"; "photo.jpg" -> "photo")。
//        [2026-09-08 需求] 云端 item.name 常自带后缀(如 "书名.epub"/"图片名.png"), 而 落盘路径的
//        扩展名由 bookFileExt(书籍, 按下载链接后缀) 或 魔数/链接后缀(图片) 单独决定 —— 若不剥离,
//        会拼出 "/Cloud/Book/书名.epub/书名.epub.pdf" 这类"目录带后缀 + 文件双重后缀"的乱名。
//        判定条件(全部满足才剥离, 防止误伤真实书名):
//          1) 末段 '.' 存在且不在首位(首位是 ".hidden" 式隐藏名, 整体即名字, 不剥);
//          2) '.' 之后 1~12 个字符且【全为字母/数字】("Mrs. Dalloway" 后段含空格 -> 是真名, 不剥;
//             "三体.第一部" 后段是中文 -> 不剥; ".epub"/".PDF"/"v1.2" 均命中剥离)。
// 【入参】name — 云端列表项的原始 name 字段。
// 【返回值】std::string — 剥离后的名字; 不满足剥离条件时原样返回。
std::string stripNameExtension(const std::string& name) {
  const size_t dot = name.find_last_of('.');
  if (dot == std::string::npos || dot == 0) return name;   // 无 '.' 或 '.' 在首位(".hidden")
  const size_t elen = name.size() - dot - 1;
  if (elen == 0 || elen > 12) return name;                 // 空("Book.")或异常长 -> 不视为后缀
  for (size_t i = dot + 1; i < name.size(); ++i) {
    // 作用: std::isalnum(c) -> int, 字母/数字返回非 0; 含空格/中文/符号则判为真实书名的一部分, 不剥。
    if (!std::isalnum(static_cast<unsigned char>(name[i]))) return name;
  }
  return name.substr(0, dot);
}

// 【作用】拼云端书籍落盘子目录 /Cloud/Book/<清洗后的书名>(书籍类 type 0 落盘位置;
//        [2026-09-07] 由旧版 /Cloud/<id> 改为 /Cloud/Book/<书名>: 书名即文件夹名,
//        id 不再编入路径, 改在同目录另存空标记文件 bookId_<id>(见 createBookIdMarker)。
//        bookName 为空时回退 item.type_id(与文件名基础保持一致)。
std::string makeCloudBookDir(const std::string& bookName) {
  return std::string("/Cloud/Book") + "/" + sanitizeFileName(bookName);
}

// 【作用】拼接书籍落盘最终路径 /Cloud/Book/<书名>/<清洗后的书名>.<ext>。
//        <书名> 同时作为文件夹名与文件名基础(空书名回退 type_id); ext 为目标格式, 由 bookFileExt 从下载链接后缀判定。
//        若基础已以 .<ext> 结尾则不重复追加(避免 "书名.pdf.pdf")。
//        id 标记文件 bookId_<id> 由 createBookIdMarker 在同目录另建(本函数只负责落盘路径)。
std::string makeCloudBookPath(const std::string& bookName, const std::string& ext) {
  std::string base = sanitizeFileName(bookName);
  const size_t l = base.size();
  const size_t el = ext.size();
  // 基础已以 .<ext> 结尾(大小写不敏感)则不重复追加
  if (el > 0 && l > el + 1 && base.compare(l - el - 1, el + 1, "." + ext) == 0)
    return makeCloudBookDir(bookName) + "/" + base;
  return makeCloudBookDir(bookName) + "/" + base + "." + ext;
}

// 【作用】在书籍落盘目录内创建空标记文件 bookId_<id>(无内容), 供上层/后续按 id 反查该书籍目录。
//        以截断写方式打开即建立空文件, 关闭即落盘; 已存在则不动其内容。
// 【入参】dir — 书籍目录(/Cloud/Book/<书名>); id — 云端书籍 id。
// 【返回值】无。
void createBookIdMarker(const std::string& dir, uint32_t id) {
  char name[32];
  snprintf(name, sizeof(name), "bookId_%u", (unsigned)id);
  const std::string fullPath = dir + "/" + std::string(name);
  HalFile f;
  if (Storage.openFileForWrite("DL", fullPath, f)) {
    f.close();
    // [2026-09-07] 创建后打一条成功日志, 便于用户在 serial log 核对"id 标记文件确实落盘";
    //   FileBrowserActivity::loadFiles 按扩展名白名单过滤, 不命中任何 hasXxxExtension 的
    //   bookId_<id> 在文件浏览器里看不到(见 FileBrowserActivity.cpp:loadFiles), 但磁盘上是有的。
    LOG_DBG(TAG, "createBookIdMarker: created [%s]", fullPath.c_str());
  } else {
    LOG_ERR(TAG, "createBookIdMarker: open failed [%s]", fullPath.c_str());
  }
}

// 图片类(type 1/2/3/4)落盘约定: 统一保存到 /Cloud/Image/<清洗后的 name>.<真实格式>。
//   四类(壁纸/封面/屏保/图片)不再分目录, 全部落同一目录 /Cloud/Image; 文件名保留云端列表项的 name 字段
//   (经 sanitizeFileName 清洗), 不再使用固定前缀 wallpager/bookcover/screencover。
//   <ext> 由下载后按文件魔数嗅探真实格式得到(见 detectImageExt), 不依赖 URL 扩展名(推送 URL 常无扩展名)。
//   注: 目录位于 /Cloud 下, 下载前由 ensureDirRecursive 新建(不存在则建, 含父目录 /Cloud)。
constexpr const char* kImageDir = "/Cloud/Image";

// 字体类(.font 后缀)落盘约定: [2026-11-24 需求] 云端推送的字体文件(item.name 或下载链接以 .font 结尾,
//   大小写不敏感)统一保存到 /Cloud/Font/<清洗后的 name>.font。判定与落盘为独立分支(插在图片判定之后、
//   书籍分支之前), 不改动既有 type 0(书籍)/1/2/3/4(图片) 的任何路径; 下载方式与书籍一致
//   (tmpDest==finalDest, 复用 downloadToFileResume 的断点续传/416 判完整逻辑)。
constexpr const char* kFontDir = "/Cloud/Font";

// 【作用】返回图片类 type 对应的落盘目录(末无 '/'); type 1/2/3/4 统一返回 /Cloud/Image; 非图片类返回 nullptr。
// 【入参】type — 云端业务类型(FILE_TYPE_WALPAGE / BOOKCOVER / SCREENCOVER / IMAGE)。
// 【返回值】const char* — 目录路径(/Cloud/Image); 非图片类返回 nullptr。
const char* imageDirForType(int type) {
  switch (type) {
    case FILE_TYPE_WALPAGE:
    case FILE_TYPE_BOOKCOVER:
    case FILE_TYPE_SCREENCOVER:
    // [2026-09-08] type=4(图片) 与壁纸同归一类: 落 /Cloud/Image, 处理逻辑与 FILE_TYPE_WALPAGE 完全一致
    case FILE_TYPE_IMAGE: return kImageDir;
    default: return nullptr;
  }
}

// 【作用】返回图片类项的落盘文件名基础(不含扩展名): 用云端列表项的 name 字段, 先经 stripNameExtension
//         剥掉自带的 ".xxx" 后缀(如 "photo.jpg" -> "photo", 扩展名由下载后的链接后缀/魔数判定单独拼),
//         再经 sanitizeFileName 清洗; name 为空时回退 item.type_id 转字符串。
// 【入参】item — 云端列表项(取 name / type_id)。
// 【返回值】std::string — 清洗后的文件名基础(供拼 <base>.<ext>)。
std::string imageBaseNameForItem(const CloudFileItem& item) {
  const std::string raw = item.name.empty() ? std::to_string(item.type_id) : item.name;
  return sanitizeFileName(stripNameExtension(raw));
}

// 【作用】返回书籍类(type 0)项的落盘文件名基础(不含扩展名): 用云端列表项的 name 字段, 先经
//         stripNameExtension 剥掉自带的 ".xxx" 后缀(扩展名由 bookFileExt 按下载链接后缀另行决定),
//         name 为空时回退 item.type_id 转字符串。与 imageBaseNameForItem 同构, 供三处调用点
//         (resolveFinalPath / downloadThreadEntry / createBookIdMarker) 共用, 保证目录名与文件名基础一致。
// 【入参】item — 云端列表项(取 name / type_id)。
// 【返回值】std::string — 剥后缀后的书名(未经 sanitizeFileName, 由 makeCloudBookPath/Dir 内部统一清洗)。
std::string bookBaseNameForItem(const CloudFileItem& item) {
  const std::string raw = item.name.empty() ? std::to_string(item.type_id) : item.name;
  return stripNameExtension(raw);
}

// 【作用】按图片文件魔数嗅探真实格式, 返回小写扩展名(不含点): png/jpg/bmp/gif/webp。
//        无法识别时回退 "jpg"(最通用, 壁纸选择器亦支持)。
// 【入参】path — 已下载的图片临时文件(.tmp)。
// 【返回值】std::string — 扩展名串(无点)。
std::string detectImageExt(const std::string& path) {
  HalFile f;
  if (!Storage.openFileForRead("DL", path.c_str(), f) || !f) return "jpg";
  uint8_t hdr[12] = {0};
  const int got = f.read(hdr, sizeof(hdr));
  f.close();
  if (got < 3) return "jpg";
  if (got >= 4 && hdr[0] == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' && hdr[3] == 'G') return "png";  // PNG: 89 50 4E 47
  if (hdr[0] == 0xFF && hdr[1] == 0xD8 && hdr[2] == 0xFF) return "jpg";                              // JPEG: FF D8 FF
  if (hdr[0] == 'B' && hdr[1] == 'M') return "bmp";                                                   // BMP: "BM"
  if (got >= 4 && hdr[0] == 'G' && hdr[1] == 'I' && hdr[2] == 'F' && hdr[3] == '8') return "gif";    // GIF: "GIF8"
  if (got >= 12 && hdr[0] == 'R' && hdr[1] == 'I' && hdr[2] == 'F' && hdr[3] == 'F' &&                // WEBP: "RIFF"...."WEBP"
      hdr[8] == 'W' && hdr[9] == 'E' && hdr[10] == 'B' && hdr[11] == 'P') return "webp";
  return "jpg";
}

// 【作用】补全为完整 https URL(列表 url 可能是相对路径)。
// 【入参】url — 原始 url。
// 【返回值】std::string — 完整 url(已含协议则原样返回)。
// 【关键·2026-08-14 修复】gutenberg 的 `ebooks/<id>.txt.utf-8` 入口会 302 重定向到明文
//   `http://www.gutenberg.org/cache/epub/<id>/pg<id>.txt`, 而本下载器对 https→http 降级处理有 bug
//   (SecureHttpClient 对 http URL 的裸明文路径握手失败 → 0 字节 → 进度恒 0; mbedTLS/wolfSSL  alike)。
//   故在此把这类入口直接改写成"服务器实际指向的那个文件"的 https 直连地址, 去掉重定向,
//   彻底绕开跨协议降级。仅命中 gutenberg ebooks 纯文本入口才改写, 其它域名/路径原样返回。
std::string resolveAbsoluteUrl(const std::string& url) {
  if (url.empty()) return url;

  // gutenberg ebooks 纯文本入口 -> 同文件 https 直连(去掉 302→http 降级)。
  static const char* kGutEbooks = "www.gutenberg.org/ebooks/";
  const size_t eb = url.find(kGutEbooks);
  if (eb != std::string::npos) {
    const std::string after = url.substr(eb + std::strlen(kGutEbooks));  // 形如 "14314.txt.utf-8"
    size_t i = 0;
    while (i < after.size() && after[i] >= '0' && after[i] <= '9') ++i;  // 提取前导数字 id
    if (i > 0) {
      const std::string id = after.substr(0, i);     // "14314"
      const std::string rest = after.substr(i);      // ".txt.utf-8"
      if (rest == ".txt.utf-8" || rest == ".txt" || rest == ".txt.utf-8\r" || rest == ".txt.utf-8\n") {
        const std::string rewritten =
            "https://www.gutenberg.org/cache/epub/" + id + "/pg" + id + ".txt";
        LOG_DBG(TAG, "resolveAbsoluteUrl: gutenberg ebooks->https direct: %s -> %s", url.c_str(), rewritten.c_str());
        return rewritten;
      }
    }
  }

  if (url.find("://") != std::string::npos) return url;
  if (url.front() == '/') return std::string(Http::DONAME) + url.substr(1);
  return std::string(Http::DONAME) + url;
}

// 【作用】从 URL 提取小写扩展名(不含点), 用于决定【目标文件格式】(方案 A: 以下载链接后缀为准)。
//        先去掉 #fragment 与 ?query, 仅保留 path; 再在 path 最后一段(最后一个 '/' 之后)找最后一个 '.',
//        取其后部分转小写。域名里的点(如 host.com)因在 '/' 之前而被忽略。
//        无扩展名 / 末尾点 / 异常长(>12)时返回空串。
// 【入参】url — 待解析的(已 resolveAbsoluteUrl 的)下载链接。
// 【返回值】std::string — 小写扩展名(无点), 如 "pdf"/"epub"; 无则 ""。
std::string urlExtension(const std::string& url) {
  size_t end = url.find('#');
  if (end == std::string::npos) end = url.find('?');
  if (end == std::string::npos) end = url.size();
  const std::string path = url.substr(0, end);
  const size_t slash = path.find_last_of('/');   // 只在最后一段内取扩展名
  const size_t dot = path.find_last_of('.');
  if (dot == std::string::npos || dot < slash) return "";  // 无点, 或点在目录名里
  if (dot + 1 >= path.size()) return "";                    // 末尾点(无扩展名)
  std::string ext = path.substr(dot + 1);
  if (ext.size() > 12) return "";                            // 异常长, 视为无
  for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return ext;
}

// 【作用】返回书籍(type 0)目标文件扩展名: 以下载链接后缀为准(方案 A);
//        仅当后缀属于 {pdf, epub, mobi, txt} 才采用, 否则回退 "txt"
//        (覆盖网关/通用端点/重定向无扩展名或带非书籍后缀的情形)。
// 【入参】item — 云端书籍项(取 url, 经 resolveAbsoluteUrl 去相对路径/去重定向)。
// 【返回值】std::string — 小写扩展名(无点): pdf / epub / mobi / txt。
std::string bookFileExt(const CloudFileItem& item) {
  const std::string ext = urlExtension(resolveAbsoluteUrl(item.url));
  if (ext == "pdf" || ext == "epub" || ext == "mobi" || ext == "txt") return ext;
  return "txt";  // [2026-09-07 需求] 链接后缀不在允许集合内 -> 统一 .txt
}

// 【作用】判断扩展名是否为受支持的图片格式。
// 【入参】ext — 小写扩展名(无点), 如 "png"; 空串返回 false。
// 【返回值】bool — true=图片格式。
static bool isImageExt(const std::string& ext) {
  return (ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "bmp" || ext == "gif" || ext == "webp");
}

// 【作用】取云端文件名 item.name 的扩展名(小写, 无点)。
// 【入参】name — 云端列表项的 name 字段(常自带 ".xxx" 后缀)。
// 【返回值】std::string — 小写扩展名; 无点/末尾点/异常长(>12)时返回空串。
static std::string nameExtension(const std::string& name) {
  const size_t dot = name.find_last_of('.');
  if (dot == std::string::npos || dot + 1 >= name.size()) return "";
  std::string ext = name.substr(dot + 1);
  if (ext.size() > 12) return "";
  for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return ext;
}

// 【作用】判断云端项是否为字体文件: item.name 或下载链接以 ".font" 后缀结尾(大小写不敏感)。
//   [2026-11-24 需求] .font 项落盘到 /Cloud/Font/, 不走书籍(.txt 回退)或图片分支。
// 【入参】item — 云端列表项(取 name / url)。
// 【返回值】bool — true=字体文件。
bool isFontItem(const CloudFileItem& item) {
  if (nameExtension(item.name) == "font") return true;
  return urlExtension(resolveAbsoluteUrl(item.url)) == "font";
}

// 【作用】拼接字体项落盘最终路径 /Cloud/Font/<清洗后的 name>.font。
//   name 先经 stripNameExtension 剥掉自带 ".xxx" 后缀(防 "字体.font.font" 双重后缀), 再经
//   sanitizeFileName 清洗; name 为空时回退 type_id 转字符串。扩展名固定 ".font"(.font 项的定义即如此)。
//   与 downloadThreadEntry 的字体落盘分支、resolveFinalPath 的字体分支同源共用。
// 【入参】item — 云端字体列表项。
// 【返回值】std::string — 完整落盘路径。
std::string makeFontPath(const CloudFileItem& item) {
  const std::string raw = item.name.empty() ? std::to_string(item.type_id) : item.name;
  return std::string(kFontDir) + "/" + sanitizeFileName(stripNameExtension(raw)) + ".font";
}

// 【作用】决定该项落盘到【图片目录】还是按【书籍】处理: 先按 type, 未知 type 再按后缀兜底。
//   [2026-09-08 修复] 服务器下发的 type 可能超出 ReaderApi.h 已定义的 0/1/2/3/4(实机出现过 type=4 的
//   .png 项; 现 type=4 已正式定义为 FILE_TYPE_IMAGE, 兜底留给将来可能出现的其它未知 type)。
//   原逻辑 imageDirForType(4) -> default -> nullptr -> 走【书籍分支】, 把图片存成
//   /Cloud/Book/<name>/<name>.txt, 带来两个后果:
//     ① 扩展名错(图片被命名成 .txt);
//     ② 该 .txt 若残留 partial 字节, 续传会拿它的大小当 Range 起点(实测 range 532480-539647),
//        起点超过源文件实际大小 -> 源站对越界 Range 返回 416 或不响应 -> 客户端阻塞到
//        HTTP_TIMEOUT_MS(60s) 才报错, 表现为"解析出下载链接后一直没有下载进度"。
// 【入参】item — 云端列表项(取 type / url / name)。
// 【返回值】const char* — 图片目录 /Cloud/Image; 非图片返回 nullptr(走书籍分支)。
const char* imageDirForItem(const CloudFileItem& item) {
  const char* byType = imageDirForType(item.type);
  if (byType) return byType;
  // 未知 type: 先按下载链接后缀判定, 链接无后缀再退而看云端文件名
  if (isImageExt(urlExtension(resolveAbsoluteUrl(item.url)))) return kImageDir;
  if (isImageExt(nameExtension(item.name))) return kImageDir;
  return nullptr;
}

// 【作用】递归创建目录(逐段 mkdir),供下载前建 /Cloud/<type_id>。
// 【入参】path — 目标目录。
// 【返回值】bool — 最终目录是否就绪。
bool ensureDirRecursive(const std::string& path) {
  bool ok = true;
  for (size_t i = 1; i < path.size(); ++i) {
    if (path[i] == '/') {
      const std::string seg = path.substr(0, i);
      if (!Storage.exists(seg.c_str())) {
        Storage.mkdir(seg.c_str());
        if (!Storage.exists(seg.c_str())) { LOG_ERR(TAG, "ensureDir: mkdir failed for [%s]", seg.c_str()); ok = false; }
      }
    }
  }
  if (!Storage.exists(path.c_str())) Storage.mkdir(path.c_str());
  if (!Storage.exists(path.c_str())) { LOG_ERR(TAG, "ensureDir: directory still missing: [%s]", path.c_str()); ok = false; }
  return ok;
}

// 【作用】把字节数字符串格式化为人类可读大小(B/KB/MB/GB)。
std::string formatBytes(const std::string& byteStr) {
  if (byteStr.empty()) return "-";
  char* end = nullptr;
  errno = 0;
  const unsigned long long bytes = std::strtoull(byteStr.c_str(), &end, 10);
  if (errno != 0 || end == byteStr.c_str()) return "-";
  const char* units[] = {"B", "KB", "MB", "GB", "TB"};
  size_t ui = 0;
  double val = static_cast<double>(bytes);
  while (val >= 1024.0 && ui < 4) { val /= 1024.0; ++ui; }
  char buf[32];
  if (ui == 0) snprintf(buf, sizeof(buf), "%llu %s", bytes, units[ui]);
  else snprintf(buf, sizeof(buf), "%.1f %s", val, units[ui]);
  return std::string(buf);
}

// 【作用】绘制单行文本, 超长按宽度截尾部追加 "..."(普通截断, 不做任何后缀处理)。
//   [2026-11-30 两次撤回说明] 当日先后试过"截断保后缀"(drawTruncatedKeepExt)与"文件名换
//   顶行 + 定长 5 字"(shortenTitleTo5), 均按用户指令撤回, 恢复本函数的原始语义: 展示原始
//   名字, 超长按剩余宽度截尾加 "..."。仅保留顺手修复: kBuf-4 越界修复 / UTF-8 整字丢弃 /
//   按 CJK 重路由用 resolveTextFontId 测宽绘制(与 drawText 实际渲染字体一致, 防越界)。
void drawTruncated(GfxRenderer& r, int fontId, int x, int y, int maxW, const char* text,
                   EpdFontFamily::Style style = EpdFontFamily::REGULAR) {
  if (!text || *text == '\0' || maxW <= 0) return;
  const int fid = r.resolveTextFontId(fontId, text, style);
  if (static_cast<int>(r.getTextWidth(fid, text, style)) <= maxW) { r.drawText(fid, x, y, text, true, style); return; }
  constexpr size_t kBuf = 128;  // 截断显示缓冲(超长名先截到缓冲上限再按宽度收缩, 与原实现视觉等价)
  char buf[kBuf];
  size_t cut = strnlen(text, kBuf - 4);  // [2026-11-30] 原 kBuf-3 在名字>=125 字节时 buf[cut+3] 写越界 1 字节, 收紧 1 字节
  memcpy(buf, text, cut);
  buf[cut] = '\0';
  const char* ellipsis = "...";
  const int fitW = std::max(0, maxW - static_cast<int>(r.getTextWidth(fid, ellipsis, style)));
  while (cut > 0) {
    buf[cut] = '\0';
    if (static_cast<int>(r.getTextWidth(fid, buf, style)) <= fitW) break;
    --cut;
    // [2026-11-30] 落在 UTF-8 多字节序列中间则整字丢弃, 避免汉字被切成残字(原实现按字节硬切)。
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
  }
  buf[cut] = '.'; buf[cut + 1] = '.'; buf[cut + 2] = '.'; buf[cut + 3] = '\0';
  r.drawText(fid, x, y, buf, true, style);
}

// 【作用】居中单行文本,超长截断。(低堆去碎片化: 固定栈缓冲替代 std::string, 渲染路径零堆分配。)
void drawCenteredTruncated(GfxRenderer& r, int fontId, int cx, int y, int maxW, const char* text,
                           EpdFontFamily::Style style = EpdFontFamily::REGULAR) {
  if (!text || *text == '\0' || maxW <= 0) return;
  constexpr size_t kBuf = 128;
  char buf[kBuf];
  size_t cut = strnlen(text, kBuf - 4);  // [2026-11-30] 原 kBuf-3 在超长名时 buf[cut+3] 写越界 1 字节, 收紧 1 字节
  memcpy(buf, text, cut);
  buf[cut] = '\0';
  if (static_cast<int>(r.getTextWidth(fontId, buf, style)) > maxW) {
    const char* ellipsis = "...";
    const int fitW = std::max(0, maxW - static_cast<int>(r.getTextWidth(fontId, ellipsis, style)));
    while (cut > 0) {
      buf[cut] = '\0';
      if (static_cast<int>(r.getTextWidth(fontId, buf, style)) <= fitW) break;
      --cut;
    }
    buf[cut] = '.'; buf[cut + 1] = '.'; buf[cut + 2] = '.'; buf[cut + 3] = '\0';
  }
  const int w = static_cast<int>(r.getTextWidth(fontId, buf, style));
  r.drawText(fontId, cx - w / 2, y, buf, true, style);
}

// 【作用】把字节数格式化为人类可读串: 0 -> "-"(未知); >=1MB -> "x.xx MB"; >=1KB -> "x.x KB"; 否则 "n B"。
//   [2026-11-21 低堆去碎片化] 由 std::string 返回值改为调用方栈缓冲填充: 渲染路径每行每次渲染
//   一次 std::string 堆分配, 高频刷屏时搅动 301KB 全局堆, 加速 TLS 握手所需 largest 连续块的
//   碎片化(实机 largest 被磨到 3KB 触发低堆静默重启)。渲染路径全面零堆分配。
// 【入参】buf/bufLen — 调用方缓冲(建议 >=24 字节); bytes — 字节数。
void formatSizeTo(char* buf, size_t bufLen, size_t bytes) {
  if (bytes == 0) { snprintf(buf, bufLen, "-"); return; }
  constexpr double KB = 1024.0;
  constexpr double MB = 1024.0 * 1024.0;
  if (bytes >= MB)
    snprintf(buf, bufLen, "%.2f MB", bytes / MB);
  else if (bytes >= KB)
    snprintf(buf, bufLen, "%.1f KB", bytes / KB);
  else
    snprintf(buf, bufLen, "%u B", static_cast<unsigned>(bytes));
}

// 【作用】取项状态文案(绘制与行框高度计算共用同一数据源, 保证两处字体解析一致)。
//   [2026-09-08 UI 语义分离] SAVED = 文件已存好、只差服务器确认 -> 显示 "Saved (pending)",
//   只有真正没落盘(ERROR)才显示 "Failed", 避免"下载明明成功却被判失败"的误读。
//   [2026-09-14 修复] DOWNLOADING 此前误映射为 STR_LOADING("Loading..."), 与 WAITING 同文案 ——
//   实机表现即"log 里 chunk 都在下了, 行内状态还停在 Loading"(用户截图 2026-09-14)。
//   loop() 的 WAITING->DOWNLOADING 全刷机制本身是好的(右侧大小 1.29MB 已被进度回调填上 = 行确实重绘过),
//   只是两种状态画了同一串字。现 DOWNLOADING 改用 STR_DOWNLOADING("Downloading..."), WAITING 保持 "Loading..."。
const char* itemStatusStr(CloudBookDownloadActivity::ItemStatus st) {
  return st == CloudBookDownloadActivity::DONE ? tr(STR_DONE)
       : st == CloudBookDownloadActivity::SAVED ? tr(STR_SAVED_PENDING)
       : st == CloudBookDownloadActivity::DOWNLOADING ? tr(STR_DOWNLOADING)
       : st == CloudBookDownloadActivity::ERROR ? tr(STR_FAILED_LOWER) : tr(STR_LOADING);
}

// 【作用】动态计算单行线框高度([2026-11-21 实机修复] 固定 112px 行框在"边距 +10 + 恢复进度条行"后
//   文件名压出线框, 故行框必须随内容自适应):
//   行框高度 = 顶距 + 状态行实际行高 + [进度条行(上边距20+条8+下边距10, 仅 DOWNLOADING)] + 文件名实际行高 + 底距。
//   [2026-11-30 撤回] "状态与文件名位置对调"版(文件名在顶行)按用户指令撤回, 恢复本口径。
//   【关键】"实际行高"按实际渲染字体测量: 文案含 CJK 时 drawText 内部把整串重路由到 14pt CJK
//   后备字体(resolveTextFontId), 行高比 UI_12/NOTOSANS_14 原生行高大 —— 用原字体行高计算会把
//   进度条画进文字里、文件名顶出线框(实机截图 2026-11-21)。
// 【入参】r — 渲染器; st — 项状态; title — 文件名(空/缺失时按"未知数据"兜底文案计)。
// 【返回值】int — 该行线框高度(px)。
int rowFrameHeight(GfxRenderer& r, CloudBookDownloadActivity::ItemStatus st, const char* title) {
  const char* statusStr = itemStatusStr(st);
  const char* titleStr = (title && *title != '\0') ? title : tr(STR_UNKNOWN_DATA);
  const int statusLH =
      r.getLineHeight(r.resolveTextFontId(kStatusFont, statusStr, EpdFontFamily::REGULAR));
  const int titleLH =
      r.getLineHeight(r.resolveTextFontId(kTitleFont, titleStr, EpdFontFamily::REGULAR));
  int h = kGapTop + statusLH;
  if (st == CloudBookDownloadActivity::DOWNLOADING) {
    h += kGapStatusBar + kBarH + kGapTextBar;  // 进度条行整体占位
  } else {
    h += kGapTextBar;  // 无进度条: 文件名紧贴顶行下方
  }
  return h + titleLH + kRowBottomPad;
}

// 【作用】绘制单条下载任务行([2026-11-21 迭代] 进度条仅 DOWNLOADING 状态显示, 其余状态两段布局):
//   圆角线框: drawRoundedRect 画在 row 矩形最外缘(线宽 1px), 所有内容内缩, 不与线框重叠/越出。
//   row 高度由 renderList 按本行实际内容动态给出(见 rowFrameHeight), 本函数不再受固定行高约束。
//   顶行(从左到右): 状态(左, 向左靠齐) / 文件大小(右, 向右靠齐), 两者同基线横向排布。
//   [仅 DOWNLOADING] 进度条行: 条左边缘与状态文字对齐(innerX), 上边距 kGapStatusBar(20px,
//     实机反馈 10px 太挤)、下边距 kGapTextBar(10px); 右侧百分比文字右边缘与大小串右边缘对齐
//     (innerRight), 条与百分比之间留 kGapBarPct(5px); 条宽 = innerW - 百分比文字宽 - 5,
//     先量文字再定条宽, 任意屏宽下线框内元素互不越界。
//   其余状态(WAITING/DONE/SAVED/ERROR): 不画进度条与百分比, 文件名紧贴顶行下方(kGapTextBar)。
//   底部: 文件名【向左靠齐】, 画在线框内, 超长走 drawTruncated 截断(尾部 "...")。
//   [2026-11-30 撤回] "状态与文件名位置对调 + 文件名定长 5 字"版按用户指令撤回, 恢复本布局。
// 【入参】r — 渲染器; row — 本行矩形; title — 文件名; sizeStr — 大小串("-" 表示未知);
//         st — 项状态; progressPct — 该项进度百分比(仅 DOWNLOADING 使用, 0~100); type — 云端业务类型(未使用)。
// 【返回值】无。
void drawItemRow(GfxRenderer& r, const Rect& row, const char* title, const char* sizeStr,
                 CloudBookDownloadActivity::ItemStatus st, int progressPct, int /*type*/) {
  // 圆角外框: 画在 row 最外缘(1px 描边), 即"圈在 item 之外"的边界; 内容全部内缩不压线。
  r.drawRoundedRect(row.x, row.y, row.width, row.height, 1, 10, true);

  const int innerX = row.x + kInnerPad;             // 内容左界(距线框 kInnerPad)
  const int innerRight = row.x + row.width - kInnerPad;  // 内容右界
  const int innerW = innerRight - innerX;           // 内容可用宽度
  const int topTextY = row.y + kGapTop;            // 顶行文字顶边(距行顶 kGapTop)
  // 状态行实际行高: 按实际渲染字体测量(CJK 文案重路由到 14pt 后备, 行高更大), 与
  // rowFrameHeight 的口径一致, 保证进度条位置不压字、行框不裁字。
  const int statusLineH =
      r.getLineHeight(r.resolveTextFontId(kStatusFont, itemStatusStr(st), EpdFontFamily::REGULAR));
  const int statusBottom = topTextY + statusLineH;  // 顶行文字底边(行高含字体上下留白, 实际字形更高)

  const char* statusStr = itemStatusStr(st);
  r.drawText(kStatusFont, innerX, topTextY, statusStr, true, EpdFontFamily::REGULAR);

  // 大小串(右, 向右靠齐)。
  const int sizeW = static_cast<int>(r.getTextWidth(kStatusFont, sizeStr, EpdFontFamily::REGULAR));
  r.drawText(kStatusFont, innerRight - sizeW, topTextY, sizeStr, true, EpdFontFamily::REGULAR);

  // [2026-11-21 迭代] 进度条仅 DOWNLOADING 显示; 其余状态回退"顶行 + 文件名"两段布局。
  //   (每行独立绘制, 下载行多占的进度条行不会影响其它行的排版。)
  int titleBaseline = statusBottom + kGapTextBar;  // 默认: 文件名紧贴顶行下方
  if (st == CloudBookDownloadActivity::DOWNLOADING) {
    // 进度条行: 状态行下方 kGapStatusBar(20px)。
    //   百分比文字(右, 右边缘与大小串右边缘 innerRight 对齐, 与进度条垂直居中);
    //   进度条左边缘与状态文字对齐(innerX), 宽度 = innerW - 百分比宽 - kGapBarPct(5),
    //   innerW 不足时条宽钳为 0(只画百分比), 保证百分比本身不越出线框; pct 钳到 0~100 防御异常值。
    const int barTop = statusBottom + kGapStatusBar;
    const int pct = std::max(0, std::min(100, progressPct));
    char pctStr[8];
    snprintf(pctStr, sizeof(pctStr), "%d%%", pct);
    const int pctW = static_cast<int>(r.getTextWidth(kStatusFont, pctStr, EpdFontFamily::REGULAR));
    const int barW = std::max(0, innerW - pctW - kGapBarPct);
    const int pctLineH = static_cast<int>(r.getLineHeight(kStatusFont));
    const int pctY = barTop + (kBarH - pctLineH) / 2;  // 与进度条垂直居中(lineHeight 含上下留白, 偏上属正常)
    r.drawText(kStatusFont, innerRight - pctW, pctY, pctStr, true, EpdFontFamily::REGULAR);

    if (barW > 0) {
      // 外框 1px 描边 + 内部按百分比填充黑色(填充区再内缩 1px 不压边框)。
      r.drawRect(innerX, barTop, barW, kBarH, 1, true);
      const int fillW = std::min(barW - 2, (barW - 2) * pct / 100);
      if (fillW > 0) {
        r.fillRect(innerX + 1, barTop + 1, fillW, kBarH - 2, true);
      }
    }
    titleBaseline = barTop + kBarH + kGapTextBar;  // 文件名画在进度条下方(kGapTextBar)
  }

  // 底部: 文件名【向左靠齐】。
  //   [2026-11-21] title 为空串或缺失(nullptr)时兜底显示"未知数据"(i18n, EN "Unknown data"),
  //   避免行内文件名位置留白让用户误以为该行数据损坏。
  const char* safeTitle = (title && *title != '\0') ? title : tr(STR_UNKNOWN_DATA);
  // [2026-11-30 两次撤回] 先撤"截断保后缀"(drawTruncatedKeepExt), 再撤"顶行文件名 + 定长 5 字"
  //   (shortenTitleTo5) —— 均恢复 drawTruncated 普通宽度截断。
  drawTruncated(r, kTitleFont, innerX, titleBaseline, innerW, safeTitle, EpdFontFamily::REGULAR);
}

// 【作用】把已完成项 id 列表落盘(.crosspoint/cloud_dl_state.json),供续传。
// 【入参】s — 下载上下文(读 doneIds + items 计算)。
// 【返回值】无。
void persistDlState(CloudBookDownloadActivity::DlState& s) {
  JsonDocument doc;
  JsonArray arr = doc["done"].to<JsonArray>();
  {
    std::lock_guard<std::mutex> lk(s.doneMtx);
    for (uint32_t id : s.doneIds) arr.add(id);
  }
  if (!PersistableStoreBase::writeDocToFile(kDlStatePath, doc)) {
    LOG_ERR(TAG, "persistDlState: write failed");
  }
}

// 【作用】从 SD 记录恢复"曾确认完成"的 id 集合,装入 s.doneIds(供 persist 去重)。
//         【关键·2026-08-14 修复】不再据记录把项标 DONE 跳过! 传入本界面的项都是服务器
//         status==0(待处理), 本地记录绝不能跳过 setTaskFinish, 否则服务器永远停留在 pending
//         → 界面误显 "No download items"。旧 bug: setTaskFinish 即便失败也照标 DONE+落盘,
//         记录里残留 id, 下次进来被 `if(status==DONE) continue` 跳过 → 永远下不了。
//         现每项都走到 setTaskFinish 才算真正 DONE; 下载步由 downloadToFileResume 处理
//         (已完整文件触发 416→OK, 不重复下载), 故不会有浪费。
// 【入参】s — 下载上下文(只写 doneIds, 不动 status/doneCount)。【返回值】无。
void loadDlState(CloudBookDownloadActivity::DlState& s) {
  JsonDocument doc;
  if (!PersistableStoreBase::readDocFromFile(kDlStatePath, doc)) return;
  std::unordered_set<uint32_t> done;
  if (doc["done"].is<JsonArray>()) {
    for (JsonVariant v : doc["done"].as<JsonArray>()) {
      if (v.is<uint32_t>()) done.insert(v.as<uint32_t>());
    }
  }
  // 只装入"当前列表里存在"的已记录 id(过滤掉陈旧 id), 供后续 persist 去重; 不标 DONE、不累加 doneCount。
  std::lock_guard<std::mutex> lk(s.doneMtx);
  for (const auto& it : s.items) {
    if (done.count(it.id)) s.doneIds.push_back(it.id);
  }
}

// 【作用】判断某项是否已完整下载到本地(供重进本界面时"已下载过的书立刻补提交"——跳过重复下载)。
// 【入参】item — 云端列表项(含 type / type_id / name)。
// 【返回值】bool — 可安全跳过下载返回 true 的情况:
//   图片(type 1/2/3): <dir>/<base>.<png/jpg/bmp/gif/webp> 任一存在。部分下载只留 .tmp(此处不匹配),
//       故不会把"半张图"误判为完成, 安全跳过。
//   书籍(type 0): 一律返回 false —— 书籍 tmpDest==finalDest, 被中断的半截下载也会留下 .txt, 仅凭"文件存在"
//       无法区分完整/残缺, 误跳会把残缺书当完成提交给服务器(且本地文件损坏)。故书籍不走硬跳过,
//       而是落入下面 downloadToFileResume: 完整文件触发 416→OK(不重传字节, 等同"立刻完成"),
//       残缺文件触发 206 续传, 两种情形都正确。
//   【2026-08-27 需求】本函数现仅 type 3(ScreenCover) 的调用处使用: type 1(Wallpaper)/type 2(BookCover)
//       不再判断本地文件是否存在, 始终重新下载并覆盖(见 downloadThreadEntry 的 canSkipByLocal 条件)。
bool localFileComplete(const CloudFileItem& item) {
  const char* imgDir = imageDirForItem(item);
  if (!imgDir) return false;  // 书籍不硬跳过(见上方注释)
  const std::string base = imageBaseNameForItem(item);
  static const char* const kExts[] = {"png", "jpg", "bmp", "gif", "webp"};
  for (const char* e : kExts) {
    const std::string p = std::string(imgDir) + "/" + base + "." + e;
    if (Storage.exists(p.c_str())) return true;
  }
  return false;
}

// 【作用】拼出某项的"已落盘最终路径", 供逐项提交 setTaskFinish 上报(与下载成功后的 finalDest 等价)。
// 【入参】item — 云端列表项。
// 【返回值】std::string — 最终落盘路径; 图片类若尚未改名则回退 .jpg(不会命中的正常场景, 仅作兜底)。
std::string resolveFinalPath(const CloudFileItem& item) {
  // [2026-11-24 需求] 字体项: 落盘 /Cloud/Font/<name>.font(与下载分支 makeFontPath 同源)。
  if (isFontItem(item)) return makeFontPath(item);
  const char* imgDir = imageDirForItem(item);
  if (imgDir) {
    const std::string base = imageBaseNameForItem(item);
    static const char* const kExts[] = {"png", "jpg", "bmp", "gif", "webp"};
    for (const char* e : kExts) {
      const std::string p = std::string(imgDir) + "/" + base + "." + e;
      if (Storage.exists(p.c_str())) return p;
    }
    return std::string(imgDir) + "/" + base + ".jpg";
  }
  // [2026-09-07] 书籍(type 0)落盘路径改为 /Cloud/Book/<书名>/<书名>.<ext>(原 /Cloud/<id>/...),
  //   ext 由下载链接后缀判定(bookFileExt: pdf/epub/mobi/txt, 否则 .txt); id 由同目录 bookId_<id> 标记文件承载。
  //   [2026-09-08] baseName 经 bookBaseNameForItem 剥掉 item.name 自带的 ".xxx" 后缀,
  //   避免目录名/文件名出现 "书名.epub/书名.epub.pdf" 双重后缀(与 downloadThreadEntry 完全同源)。
  return makeCloudBookPath(bookBaseNameForItem(item), bookFileExt(item));
}

}  // namespace

// 【作用】构造列表视图: 记录待下载列表(按值移动),内部持有。
// 【入参】renderer / mappedInput — 透传基类; items — status==0 待下载项。
// 【返回值】无。
CloudBookDownloadActivity::CloudBookDownloadActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                                     std::vector<CloudFileItem> items)
    : Activity("CloudBookDownload", renderer, mappedInput), items_(std::move(items)) {}

// 【作用】拼接落盘路径(公开静态,供 PhonePushActivity 打开已下载项复用)。
//        [2026-09-07] 书籍落盘改用 /Cloud/Book/<书名>/<书名>.txt; 文件夹名即书名(baseName),
//        id 由同目录 bookId_<id> 标记文件承载 —— 此处 idStr 不再参与路径拼接。
std::string CloudBookDownloadActivity::makeCloudPath(const std::string& idStr, const std::string& baseName) {
  (void)idStr;  // [2026-09-07] id 改由 bookId_<id> 标记文件保存, 不再编入路径
  // 注: 打开已下载项时扩展名取决于原下载链接(由 bookFileExt 判定); 此处无 URL 上下文,
  //     仅作无扩展名信息时的兜底(实际打开走文件浏览器按真实落盘名匹配)。
  //     [2026-09-08] baseName 先剥 ".xxx" 后缀(与下载落盘路径同源), 防拼出双重后缀。
  return makeCloudBookPath(stripNameExtension(baseName), "txt");
}

// 【作用】进入界面: 建下载上下文、从 SD 记录恢复已完成项、仅在有 SD 卡时启动下载线程。
// 【入参】无。【返回值】无。
void CloudBookDownloadActivity::onEnter() {
  Activity::onEnter();

  // [2026-09-14 交接全刷·兜底] 若进入本界面时差分基准帧 _prevFb 已经缺失(PhonePush 交接路径: 它
  //   onExit 刻意跳过 ensure 恢复, 把那 52KB 留给本页的 TLS 握手), 首帧【必须】全清 ——
  //   否则 displayBuffer 入口会把基准重建为全白, 与面板上残留的 PhonePush 列表画面不一致,
  //   差分刷新会把旧文字/旧按钮留在屏上(残影)。
  //   正常情况下本界面自身首帧就显式强制全清(见下行), 不依赖 ActivityManager。[2026-10-14 更正]
  //   ActivityManager 切换已不再清黑屏/强制 GC, 故"下载页首帧必全刷"必须完全由本界面自身契约保证(标志位幂等)。
  //   _prevFb 存在时不动: 沿用切换时的既有安排, 不额外制造一次全刷。
  //   [2026-10-22 白刷] 全清预约走 forceSoftClearNext(白闪过渡)。
  //   [2026-10-22 白刷回滚] UC8279 白刷表实测驱黑已删, 驱动侧 soft 预约现回落 LUT_GC 黑闪,
  //   本调用暂等价 forceFullClearNext(); 待厂商验证白刷表到位后驱动单点恢复, 本处不动。
  //   [2026-11-06 噪点排查·白→黑] 白刷表已恢复(LUT_SOFT v2.7), 用户要求手机传输链路白刷改黑刷:
  //   显式改 forceFullClearNext()(LUT_GC 黑闪 ~880ms), 对照白刷与撤场噪点的相关性。
  if (display.getPrevFrameBuffer() == nullptr) {
    display.forceFullClearNext();
    LOG_DBG(TAG, "enter with _prevFb missing -> first frame forced to full refresh (GC black flash)");
  }

  dl_ = std::make_shared<DlState>();
  dl_->items = items_;  // 拷一份到上下文,worker 不引用本 Activity
  dl_->status.assign(items_.size(), WAITING);
  dl_->itemBytes.assign(items_.size(), 0);  // 每项大小未知(0), 下载开始由 worker 写入
  dl_->finalPaths.assign(items_.size(), "");  // 逐项提交 setTaskFinish 上报用的落盘路径(下标对齐 items)
  // [2026-12-01 需求] 分页状态复位: 翻页路径栈清空、页首归零(renderLastVisible_ 由首帧 render 回写)。
  pageStartStack_.clear();
  scrollOffset_ = 0;
  renderLastVisible_ = 0;
  loadRecord();  // 从 SD 记录恢复已完成项(续传)

  // [2026-11-30 方案A·本页禁用 SD 字库, 用内置简体字(用户拍板)] 替换原 2026-11-21 的"SD 全量字库预载"。
  //   预载与下载闸门【结构性冲突】(2026-11-30 真机日志复证): onEnter 的 ensureLoaded 把 boot 的
  //   UI-only 轻量实例升级为全量实例(advance 固定表 6KB + merge scratch 6KB + 区间表目录), 随后
  //   首帧渲染书名几十个不同字形 → mini arena 按 largest-8KB 预算(上限 16KB, SdCardFont.cpp:103/:1522)
  //   合法吃掉最大连续块 → largest 30.9KB→4KB→2KB; 下载启动时 HttpDownloader 的 12KB 闸门必然触发
  //   → 低堆静默重启(表现为"书名豆腐 + 一进下载就闪退回主页")。自愈释放 arena 走 2s 墓碑宽限,
  //   救不了 ~100ms 后就到闸门口的下载, 此冲突与列表条数无关, 1 条 item 也必现。
  //   本页改走 suppressForUiOnlyPage(): 卸载 SD 字体 + 打开重载抑制(渲染线程 CJK miss 钩子不会
  //   把字体拉回来), 全部文字(固定文案 + 动态书名)走 flash 烘焙简体字(候选①, 画字零 DRAM 分配),
  //   12KB 最大连续块完整留给下载/TLS。固定文案(STR_CLOUD_DOWNLOAD/各项状态/弹窗)已逐字核对
  //   全在烘焙 778 字集内(chinese.yaml 全部 STR_* 的 CJK 字均被 bake_ui_cjk.py 收录);
  //   动态书名超出 778 字集的字显示豆腐(与传书页同语义, 非回归)。
  //   【持锁】suppressForUiOnlyPage 内部 unloadForIdle 会 delete 字体对象 → 必须持 RenderLock
  //   (ActivityManager 调 onEnter 前已释放锁, 本处自取, 与 PhoneTransferActivity::onEnter 同款)。
  //   onExit 里 releaseForUiOnlyPage() 关闭抑制, 回首页后 CJK miss 钩子按需重载。
  {
    RenderLock lock(*this);
    sdFontSystem.suppressForUiOnlyPage(renderer);
  }

  // [2026-08-27 需求2] 跳转进入即刷一次首帧: 先见界面(标题栏 + 列表, 进度/进度条已隐藏)再起下载。
  //   早前"握手期不点亮屏"的顾虑在此已不成立——requestUpdate 触发的首帧 GC 全清(~880ms)在 spawnWorker
  //   起后台线程、worker 真正连网握手之前就已完成, 二者不并发, 不会把 largest 切小导致 -342。
  const bool sdOk = requireSdCard();
  if (!sdOk) { requestUpdate(); return; }   // 无卡: 弹英文提示并停留本界面, 刷一次首帧

  // [2026-11-30 方案A] 原 2026-11-21 的"SD 全量字库预载"整块删除(fontsDiscovered catch-up begin()
  //   + ensureLoaded 升级全量实例) —— 见上方 suppressForUiOnlyPage 处的冲突分析。本页不再触碰
  //   SD 字库的加载路径; 字体注册表(fontsDiscovered)不需要本页补扫, 首页 Home 的常规流程会做。

  // 【2026-08-13 线程安全修复】Wi-Fi 凭据的读取(WIFI_STORE.load() 走 NVS, 内部 flash)必须在【主线程】(本函数)
  // 完成, 解析出 ssid/password 拷入 dl_, 再由 worker 只读使用——避免后台 pthread 并发碰持久化存储 →
  // 堆/FATFS 损坏 → Guru Meditation LoadStoreAlignment 崩溃。
  // 作用: WIFI_STORE.load() 从 NVS 重新载入已存凭据到内存单例。
  WIFI_STORE.load();
  const std::string& lastSsid = WIFI_STORE.getLastConnectedSsid();
  const WifiCredential* cred = nullptr;
  if (!lastSsid.empty()) {
    cred = WIFI_STORE.findCredential(lastSsid);  // 优先用"上次连过的 SSID"
  }
  if (!cred) {
    const auto& all = WIFI_STORE.getCredentials();
    if (!all.empty()) cred = &all.front();  // 退而取凭据列表里第一个
  }
  if (cred) {
    dl_->ssid = cred->ssid;
    dl_->password = cred->password;
    dl_->hasCred = true;
    LOG_DBG(TAG, "onEnter resolved cred ssid:%s", cred->ssid.c_str());
  }

  requestUpdate();    // [2026-08-27] 跳转进入刷一次: 标题栏 + 列表(进度/进度条已隐藏)先上屏
  enterMs_ = millis();  // 记首帧上屏时刻: loop() 据此在"首帧渲染完成之后"先释放 _prevFb, 释放成功后才正式起下载
  lastDrawnCurrent_ = -1;  // [2026-09-08] 重置下载态绘制跟踪: 首帧全 WAITING(current=-1), 避免复用实例残留脏值跳过首屏 Downloading 刷新
}

// 【作用】离开界面: 置 cancel 让 worker 中止(worker 在 detached pthread 中 self-clean,不引用本 Activity)。
//         [2026-08-25 Next] 同时置 exited 否决位: 若 worker 恰在"清 cancel"前后被 onExit 插队,
//         worker 的 exited 复检会按"整轮取消"处理, 不会在后台继续下载。
//         [2026-12-02 用户指令] Confirm Next(跳过当前项)功能已移除, exited 否决位仍保留作防御。
// 【入参】无。【返回值】无。
void CloudBookDownloadActivity::onExit() {
  if (dl_) {
    dl_->cancel = true;
    dl_->exited.store(true);
  }
  Activity::onExit();

  // [2026-11-30 方案A] 关闭 SD 字库重载抑制(reloadSuppressed_=false): 回到首页/推送列表后,
  //   CJK miss 钩子可按需重载 SD 字体。只写原子标志, 无锁要求(与 PhoneTransferActivity::onExit
  //   同款)。放在 Activity::onExit() 之后确保所有退出路径(含下方 silentRestart 提前 return 的
  //   低堆分支)都执行到; silentRestart 路径重启后标志天然复位, 此处执行只是防御性对齐。
  sdFontSystem.releaseForUiOnlyPage();

  // [e39p1 低内存救急 2026-08-31] 恢复被临时释放的差分基准帧缓冲 _prevFb。
  //   关键: 重建出来的 _prevFb 内容是全白, 与面板上残留的下载列表画面并不一致,
  //   必须再强制一次全清, 否则下一个界面会残留在屏上。
  //   若下载期间曾因渲染(终帧)自动重建, ensurePrevFrameBuffer() 幂等返回 true, 此处仍补全清。
  //   [2026-09-01 逐项完成全刷] prevFbReallocated_ 涵盖"全刷已请求/已完成把 _prevFb 重建为全白,
  //   但当前可能已重新释放(重挂周期)也可能仍占着"两种窗口 —— 都走同一恢复路径(ensure 幂等 + 全清)。
  //   [2026-10-22 白刷] 该全清由【下一个界面】的首帧 displayBuffer 消费(forceSoftClearNext 置
  //   _forceFullClear → 下一帧无论请求何 mode 都抬成 FULL_REFRESH)。[白刷回滚] UC8279 驱动侧
  //   soft 预约现回落 LUT_GC 黑闪, 待厂商验证白刷表后再恢复白闪过渡。
  //   [2026-11-06 噪点排查·白→黑] 显式改 forceFullClearNext()(LUT_GC 黑闪), 见 onEnter 同名注释。
  if (prevFbReleased_ || prevFbReallocated_) {
    if (display.ensurePrevFrameBuffer()) {
      // [2026-11-10 用户指令] 黑基模式(FLASH_SOFT_DU 下 e39p1 黑基常开)退出不再预约 GC 全清:
      //   forceFullClearNext 在黑基分支被消费为 LUT_GC 强驱(黑闪 ~880ms), 用户要求"退出云端不要黑闪"。
      //   黑基差分的台账恒黑(控制器 0x10), 下一界面首帧走 LUT_DU_BLACKBASE 差分 —— 新帧每个白像素
      //   被驱白(BW 组, 覆盖一切旧物理残留)、每个黑像素黑驱 14 帧(BB 组, 落在白像素上也能拉黑),
      //   语义等价于全幅重写, 无需也不应再做 GC 全清。ensurePrevFrameBuffer 在黑基模式恒返回 true
      //   (52KB _prevFb 已退休, 不会误入 silentRestart 兜底)。
      //   非 black-base 构建(旧白基差分路径)保持原行为: ensure 重建全白基准 + forceFullClearNext 对齐。
      if (display.isBlackBaseMode()) {
        LOG_DBG(TAG, "black-base mode: exit without forceFullClearNext (next frame = DU diff, no flash)");
      } else {
        display.forceFullClearNext();
        LOG_DBG(TAG, "restored _prevFb, forceFullClearNext armed (black flash)");
      }
    } else {
      LOG_ERR(TAG, "failed to restore _prevFb (low memory)");
      // [e39p1 低内存救急 2026-09-01] 与 CrossPointWebServerActivity::onExit 一致: 差分基准帧恢复失败 = 堆已碎片/不足,
      // 软重启整片 DRAM(重启后 _prevFb 自然重建为全白)以整理碎片, 避免后续界面因缺失基准帧 / 堆碎片化而异常。
      //   silentRestart() 写 RTC_NOINIT 标志并经 ESP.restart() 复位, boot 跳过启动屏直进主页(home)。
      // [2026-10-20] 软重启前弹"正在跳转"toast...(与 VRCode 范式一致)。
      GUI.drawPopup(renderer, tr(STR_JUMPING));
      delay(1200);  // 等 e-ink 物理刷新完成(BUSY ~0.4-0.9s)再重启, 保证 toast 真实上屏可见
      // [2026-11-02] 重启前真·黑刷已集中到 silentRestart() 内的 blackFlashBeforeRestart(), 此处删除避免双黑闪。

      silentRestart();  // target=home, 不返回
      return;           // ESP.restart() 为硬复位, 此处仅防御性收尾
    }
    prevFbReleased_ = false;
    prevFbReallocated_ = false;
  }
}

// 【作用】起 detached pthread worker(持 dl_ 的 shared_ptr 副本,Activity 销毁也不悬空)。
// 【入参】无。【返回值】无。
void CloudBookDownloadActivity::spawnWorker() {
  if (!dl_ || dl_->items.empty()) return;

  // [e39p1 低内存救急 2026-09-01] 记录下载真正启动时刻(供日志)。本函数现在由 loop() 在 _prevFb 释放成功后调用,
  //   故此刻 DRAM 已腾出 ~52KB, TLS 握手缓冲有空间分配。仅 worker 真正拉起成功才计时。
  dlStartedMs_ = millis();

  // 作用: 调试日志——在拉起 worker 前(主线程, 此时 dl_ 各向量尚未被 worker 并发写入, 读安全)打印 dl_ 全部数据,
  //       便于核对"待下载列表 / 各项状态 / 凭据"是否如预期(尤其 onEnter 主线程是否成功解析出 ssid/hasCred)。
  //       注意: password 为明文, 此处仅作调试输出, 正式发布前应移除或打码。
  LOG_DBG(TAG, "spawnWorker: dump dl_ | items=%u statusVec=%u itemBytes=%u doneIds=%u",
          (unsigned)dl_->items.size(), (unsigned)dl_->status.size(),
          (unsigned)dl_->itemBytes.size(), (unsigned)dl_->doneIds.size());
  for (size_t i = 0; i < dl_->items.size(); ++i) {
    const auto& it = dl_->items[i];
    const uint8_t st = (i < dl_->status.size()) ? dl_->status[i] : 0xFF;
    const size_t ib = (i < dl_->itemBytes.size()) ? dl_->itemBytes[i] : 0;
    LOG_DBG(TAG, "  [%u] name=%s type=%u srvStatus=%u dlStatus=%u id=%u type_id=%u user_id=%u device_id=%u bytes=%u url=%s",
            (unsigned)i, it.name.c_str(), (unsigned)it.type, (unsigned)it.status, (unsigned)st, it.id, it.type_id,
            it.user_id, it.device_id, (unsigned)ib, it.url.c_str());
  }
  LOG_DBG(TAG, "  current=%d progressPct=%d totalBytes=%u doneCount=%d finished=%d cancel=%d",
          dl_->current.load(), dl_->progressPct.load(), (unsigned)dl_->totalBytes.load(),
          dl_->doneCount.load(), dl_->finished.load() ? 1 : 0, dl_->cancel ? 1 : 0);
  {
    // 作用: 把已完成项 id 集合拼成逗号分隔串打印(续传依据)。
    std::string doneIdsStr;
    for (size_t i = 0; i < dl_->doneIds.size(); ++i) {
      char buf[16];
      snprintf(buf, sizeof(buf), "%u%s", dl_->doneIds[i], (i + 1 < dl_->doneIds.size()) ? "," : "");
      doneIdsStr += buf;
    }
    LOG_DBG(TAG, "  doneIds=[%s]", doneIdsStr.c_str());
  }

  auto* holder = new std::shared_ptr<DlState>(dl_);  // heap,worker 接管(shared_ptr 副本, Activity 销毁也不悬空)
  // 改[2026-08 TaskWorker]: 提交到开机常驻的 TaskWorker 线程, 不再运行时 pthread_create
  //   (栈 16KB 已在开机分配一次, 不存在堆碎片导致 rc=12)。队列满则直接放弃本次派发。
  if (!TaskWorker::instance().submit(std::bind(&CloudBookDownloadActivity::downloadThreadEntry, holder))) {
    LOG_ERR(TAG, "spawnWorker: TaskWorker submit failed");
    dlStartedMs_ = 0;  // 未真正拉起 worker(仅日志清零, 释放逻辑已不依赖它)
    delete holder;
    return;
  }
}

// =====================================================================================
// 【作用】worker 侧"UI 全刷周期"闸门: 逐项完成全刷期间, loopTask 会把 _prevFb 重新分配回来
//         (~52KB, 渲染需要), 并在渲染【确认完成】后再次释放。本函数让 worker 在每次 TLS 握手前
//         等这个周期走完, 保证渲染的 52KB 分配不与握手交错把 largest 打散(wolfSSL -112/-342 老病根)。
//         两阶段: ① 等 loopTask 认领(uiAckSeq 追上 termSeq, 一个 loop 周期 ~几十 ms);
//                 ② 等 uiPhase 回 0(全刷渲染完成 + _prevFb 已重新释放, ~2.5s)。
// 【入参】s — 下载上下文(DlState)。【返回值】无。
// 【超时】阶段① 上限 2s / 阶段② 上限 10s, 超时放行——宁可冒一次握手失败也不卡死下载(失败项下次重进可续传)。
// 【取消】s->cancel 置位(退出/Next)立即返回, 不多等。
// =====================================================================================
static void waitUiRefreshCycle(CloudBookDownloadActivity::DlState& s) {
  // 阶段①: 等 loopTask 认领所有已置终态的项。loop 周期 ~几十 ms, 正常一个 tick 内即认领。
  for (int w = 0; w < 100 && !s.cancel && s.uiAckSeq.load() < s.termSeq.load(); ++w) {
    delay(20);
  }
  // 阶段②: 等 UI 全刷周期结束(uiPhase 回 0 = 渲染完成且 _prevFb 已重新释放)。
  for (int w = 0; w < 200 && !s.cancel && s.uiPhase.load() != 0; ++w) {
    delay(50);
  }
  if (!s.cancel && s.uiPhase.load() != 0) {
    LOG_ERR(TAG, "ui refresh cycle timeout (uiPhase stuck=1), proceed anyway");
  }
}

// 【作用】worker 入口: 逐项"下载→提交"流水处理列表项(传入项均为服务器 pending, 不再跳过):
//   按列表顺序 for 循环, 每项: downloadToFileResume 下载/续传(已完整文件触发 416→OK 不重下) ->
//   落盘成功后【立即】调 setTaskFinish 提交(2026-12-02 用户确认语义):
//     - 提交返回 code==1 -> 才标 DONE(列表显示"已完成");
//     - 提交未确认(网络错/5xx/非 code==1) -> 标 SAVED(停在"下载完成(已落盘待确认)"这一档,
//       不显示"已完成"); 下次重进本界面由 localFileComplete / 书籍 416 补提交。
//   与旧"集中提交阶段"的区别: 状态翻转以服务器确认为准, 用户在列表上看到的"完成"即真实完成。
//   cancel 置位即中止: 已落盘未提交(或提交失败)项停在 SAVED 留在本地, 下次重进本界面由
//       localFileComplete 命中 / 书籍 416 -> 补提交。绝不引用 Activity this。
// 【入参】arg — std::shared_ptr<DlState>*(堆上)。
// 【返回值】nullptr。
void* CloudBookDownloadActivity::downloadThreadEntry(void* arg) {
  std::unique_ptr<std::shared_ptr<DlState>> holder(reinterpret_cast<std::shared_ptr<DlState>*>(arg));
  std::shared_ptr<DlState> s = std::move(*holder);

  // [2026-08-25 replace 路由配套·射频所有权交接] PhonePushActivity 改为 replaceActivity 跳转本界面后,
  //   其 onExit 的 wifiScheduleDeferredOff(10s) 会在下载中途把射频关掉(下载常跑几分钟, 10s 宽限远不够)。
  //   本 worker 一经启动即接管射频所有权: wifiRequestActive() 撤销该排定, 下载全程射频保持开启,
  //   整轮结束(成功/失败/取消)由本函数末尾统一 "power down Wi-Fi radio" 收尾, 生命周期闭合。
  //   作用: wifiRequestActive() -> void, 清零待关闭计时(g_wifiOffAtMs=0), 无返回值。
  //   兜底: 若 onEnter 因无 SD 卡/列表空/TaskWorker 提交失败而没拉起本 worker, 无人撤销 →
  //   10s 后延迟关闭照常执行关射频, 行为依然正确(不漏电)。
  wifiRequestActive();

  const int n = static_cast<int>(s->items.size());

  // 【2026-08-13 修复 task_wdt + 线程安全】进入下载界面时 Wi-Fi 可能已被 PhonePush 在"列表加载后"关掉射频,
  // 本 worker 需自行按需联网。已连上则直接复用; 未连上则扫描确认 AP 在范围后阻塞连上
  // (connectSavedWifiBlocking(ssid,password,...) 内部先 scan 再 begin, 避免"关联前"忙轮询饿死 IDLE0 → 整机重启)。
  // 凭据 ssid/password 已由主线程在 onEnter 解析好拷入 s, 本 worker 只读、不碰 SD 卡(避免 LoadStoreAlignment 崩溃)。
  // 连不上(无凭据/AP 不在范围/超时)则把所有项标记 ERROR 并结束, 绝不空跑或留下连不上的射频。
  if (!(WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0))) {
    if (!s->hasCred || !connectSavedWifiBlocking(s->ssid, s->password, TAG, 20000)) {
      LOG_ERR(TAG, "download worker: cannot connect WiFi, marking all items ERROR");
      for (int i = 0; i < n; ++i) {
        std::lock_guard<std::mutex> lk(s->statusMtx);
        s->status[i] = ERROR;
        s->termSeq.fetch_add(1);  // [2026-09-01] 通知 UI 又一项进入终态(finished 已置则仅认领, 终帧呈现)
      }
      s->finished.store(true);
      return nullptr;
    }
  }

  // =====================================================================================
  // [2026-12-02 逐项提交·用户确认语义] 每项落盘成功后【立即】setTaskFinish, 不再有集中提交阶段:
  //   - 返回 code==1 -> 才标 DONE(列表显示"已完成"), 累加 doneCount + 记 doneIds + 落盘记录;
  //   - 未确认(网络错/服务器 5xx/非 code==1) -> 标 SAVED(停在"下载完成(已落盘待确认)"这一档,
  //     不显示"已完成"; 不累加 doneCount、不写 doneIds, 否则下次会被当已完成跳过提交,
  //     服务器永远 pending)。本轮不重试(刚失败立即重试大概率同源, 还多一次握手)。
  //   堆安全(逐项后握手次数与旧集中提交完全相同, 只是排列不同): 提交握手前 closeCachedConnections
  //   (关掉下载握手可能残留的池连接 ~13KB) + waitUiRefreshCycle(等上一项全刷周期走完,
  //   _prevFb 52KB 重分配不与 TLS 握手交错 -> -112/-342 老病根); 下一项下载前的同款闸门继续兜住
  //   "全刷 vs 下载握手"。本地完整文件跳过下载的项(localFileComplete)也走本函数, 连发多项时
  //   这道闸门是唯一防线(它们没有下载前的 waitUiRefreshCycle)。
  //   取消: s->cancel 置位(用户退出)直接返回, 项保持当前状态(文件已落盘, 下次重进补提交)。
  // =====================================================================================
  auto commitItem = [s](int i, const CloudFileItem& item) {
    if (s->cancel) return;  // 用户已退出: 文件已落盘未提交, 下次重进补提交, 不再多握手
    HttpDownloader::closeCachedConnections();
    waitUiRefreshCycle(*s);
    // [2026-09-08] 上报真实落盘路径(finalPaths[i]): 服务器的 local_path 依赖该参数。
    const std::string sfRes = ReaderApi::setTaskFinish(std::to_string(item.id), s->finalPaths[i]);
    bool sfOk = false;
    {
      JsonDocument sdoc;
      if (!sfRes.empty() && deserializeJson(sdoc, sfRes) == DeserializationError::Ok) {
        sfOk = (sdoc["code"] == 1);
      }
    }
    LOG_INF(TAG, "commit taskFinish id=%u ok=%d len=%u path=%s", item.id, sfOk ? 1 : 0,
            (unsigned)sfRes.size(), s->finalPaths[i].c_str());
    if (sfOk) {
      { std::lock_guard<std::mutex> lk(s->statusMtx); s->status[i] = DONE; }  // 到这一步才显示"已完成"
      s->doneCount.fetch_add(1);
      // 去重 push: loadDlState 可能已从记录装入该 id, 避免重复。
      {
        std::lock_guard<std::mutex> lk(s->doneMtx);
        bool found = false;
        for (uint32_t id : s->doneIds)
          if (id == item.id) { found = true; break; }
        if (!found) s->doneIds.push_back(item.id);
      }
      persistDlState(*s);  // 服务器确认成功即更新记录, 崩溃/重启后可续传
    } else {
      LOG_ERR(TAG, "commit taskFinish NOT confirmed id=%u (file saved, will retry next round) resp='%s'",
              item.id, sfRes.c_str());
      // 只停在"下载完成(已落盘待确认)"这一档: 不标 ERROR(文件可打开, 显示 Failed 会误导),
      // 也不标 DONE(服务器没确认)。UI 显示 "Saved (pending)"。
      { std::lock_guard<std::mutex> lk(s->statusMtx); s->status[i] = SAVED; }
    }
    s->termSeq.fetch_add(1);  // 通知 UI: 本项进入终态(DONE 或 SAVED), 触发逐项全刷
  };

  for (int i = 0; i < n && !s->cancel; ++i) {
    const auto& item = s->items[i];

    // 【2026-08-26 选项2·重进续传】【2026-12-02 改逐项提交】本地已有完整文件 -> 跳过下载,
    //   记下落盘路径后【立即】commitItem 补提交(不再像旧方案那样先标 DONE 等集中提交阶段)。
    //   这样: 避免对本就已下好的书重复握手/重复落盘; 状态翻转同样以服务器确认为准。
    //   部分下载(.tmp 残留 / 书籍断点)不在此跳过, 仍走下面 downloadToFileResume 按 Range 续传。
    //   【2026-08-27 需求】type 1(Wallpaper)/type 2(BookCover) 不进行"本地已存在即跳过": 这两类链接依用户要求
    //       始终按原地址重新下载并覆盖原目录文件(无论文件是否已存在, 不判断原目录文件是否存在)。
    //       仅 type 3(ScreenCover) 与书籍(const 0)沿用旧逻辑: ScreenCover 走 localFileComplete 跳过, 书籍不硬跳过。
    //   【2026-09-08】type 4(Image) 与 type 1(Wallpaper) 处理一致, 同样不做"本地已存在即跳过"。
    const bool canSkipByLocal = (item.type != FILE_TYPE_WALPAGE && item.type != FILE_TYPE_BOOKCOVER &&
                                 item.type != FILE_TYPE_IMAGE) && localFileComplete(item);
    if (canSkipByLocal) {
      LOG_DBG(TAG, "download #%d id=%u already on disk, skip -> commit now", i, item.id);
      s->finalPaths[i] = resolveFinalPath(item);
      commitItem(i, item);
      continue;
    }

    // 【2026-08-14 修复】不再 `if(status==DONE) continue` 跳过: 传入项均为服务器 pending,
    //   每项都要走到 setTaskFinish 才算真正完成。已完整落盘的文件由 downloadToFileResume
    //   自动处理(发 Range→服务器回 416→判定 already complete→返回 OK),不会重复下载。
    { std::lock_guard<std::mutex> lk(s->statusMtx); s->status[i] = DOWNLOADING; }
    s->current.store(i);
    s->progressPct.store(0);
    s->totalBytes.store(0);

    // [2026-09-08] type 4(FILE_TYPE_IMAGE) 已归入图片类; 未知 type 再由 imageDirForItem 按后缀兜底,
    //   避免图片被当书籍存成 .txt
    const char* imgDir = imageDirForItem(item);
    // [2026-11-24 需求] .font 字体项判定: 仅在非图片类(item 不会落 /Cloud/Image)时生效,
    //   保证图片类既有行为完全不变; 字体分支插在图片之后、书籍之前, 避免字体被书籍分支
    //   存成 /Cloud/Book/<name>/<name>.txt。
    const bool isFont = (imgDir == nullptr) && isFontItem(item);
    std::string finalDest;   // 最终落盘路径(含正确扩展名; 图片类下载后由魔数判定改名)
    std::string tmpDest;     // 下载临时路径(图片类先下到 .tmp, 成功后再改名; 书籍/字体类与 finalDest 相同)
    if (imgDir) {
      // 图片类(type 1/2/3): 统一落盘到 /Cloud/Image, 文件名用云端 name(经清洗), 见 imageBaseNameForItem。
      const std::string base = imageBaseNameForItem(item);  // 云端列表 name(不再用固定前缀)
      ensureDirRecursive(std::string(imgDir));
      tmpDest = std::string(imgDir) + "/" + base + ".tmp";  // 先下到 .tmp
      finalDest = tmpDest;                                   // 占位; 下载成功后改名成带正确扩展名的路径
      // [2026-09-08] 图片类(type 1/2/3/4)语义是"始终重新下载覆盖"; 且 ai-reader.com.cn 实测对图片
      //   URL 【忽略 Range】(回 200 整包而非 206)。若沿用 .tmp 续传, 每次失败都会把整包 append 到旧
      //   partial 之后 -> .tmp 越滚越大、续传起点不断越界(实测 532KB→1.8MB→3.0MB→3.5MB 仍在涨)。
      //   故下载前先删残留 .tmp, 保证 have==0 从头开始, 也顺带满足"覆盖旧文件"的需求。
      if (Storage.exists(tmpDest.c_str())) {
        LOG_DBG(TAG, "image item: drop stale tmp before download: %s", tmpDest.c_str());
        Storage.remove(tmpDest.c_str());
      }
    } else if (isFont) {
      // [2026-11-24 需求] .font 字体项: 统一落盘 /Cloud/Font/<清洗后 name>.font。
      //   tmpDest==finalDest, 与书籍分支同构: 沿用 downloadToFileResume 的断点续传/416 判完整逻辑,
      //   不预删旧文件(半截文件按 Range 续传), 不做下载后改名。
      finalDest = makeFontPath(item);
      ensureDirRecursive(kFontDir);
      tmpDest = finalDest;
    } else {
      // type 0(书籍): [2026-09-07] 落盘 /Cloud/Book/<书名>/<书名>.<ext>;
      //   ext 由下载链接后缀判定(bookFileExt: pdf/epub/mobi/txt, 否则 .txt), 不再强制 .txt;
      //   id 在同目录另存空标记文件 bookId_<id>(下载落盘成功后创建, 见下方 createBookIdMarker)。
      //   [2026-09-08] baseName 经 bookBaseNameForItem 剥掉 item.name 自带的 ".xxx" 后缀
      //   (如 "书名.epub" -> "书名"), 扩展名只由 ext 单独拼, 不出现双重后缀。
      const std::string baseName = bookBaseNameForItem(item);
      const std::string ext = bookFileExt(item);  // 方案 A: 以下载链接后缀为准, 非书籍后缀回退 txt
      finalDest = makeCloudBookPath(baseName, ext);
      ensureDirRecursive(makeCloudBookDir(baseName));
      tmpDest = finalDest;
    }
    const std::string url = resolveAbsoluteUrl(item.url);//TODO 恢复
    // const std::string url = "https://845dec884cf04b539e69095e9f095086.bj6.agentos-app.net/english-sample.txt";
    // 作用: 同时打印【服务器原始链接 item.url】与【解析后实际使用的链接 url】, 便于排查"下载的是哪张图/链接是否被改写"
    //       (resolveAbsoluteUrl 会对 gutenberg 等做 https 直连改写, 仅 197 行对改写情形单独打过日志, 其余情形看不到原始值)。
    LOG_DBG(TAG, "download #%d id=%u type=%u raw_url='%s' resolved_url='%s' dest='%s'",
            i, item.id, item.type, item.url.c_str(), url.c_str(), finalDest.c_str());

    if (url.empty()) {
      { std::lock_guard<std::mutex> lk(s->statusMtx); s->status[i] = ERROR; }
      s->termSeq.fetch_add(1);  // [2026-09-01] 通知 UI: 又一项进入终态(触发逐项完成全刷)
      continue;
    }

    auto bookProgress = [s, i](size_t downloaded, size_t total) {
      // [2026-11-21 方案2] pct 钳到 100: 服务器忽略 Range 回 200 整包时, 分子(have+downloaded)会超过
      //   分母(Content-Length), 不钳会产出 100%~200% 的假进度(log 实测 105%→200%), 叠加 5% 步进刷新
      //   变成一串无意义刷屏。
      s->progressPct.store(total ? std::min(100, static_cast<int>(downloaded * 100 / total)) : 0);
      s->totalBytes.store(total);
      if (total) s->itemBytes[i] = total;  // 记录本项总字节(供列表显示大小)
    };

    // 【2026-08-25 堆余量修补】下载前关掉连接池里空闲的 keep-alive TLS 连接(上一项 setTaskFinish
    //   缓存的, ~13KB DRAM)。下载自身要另建 TLS(记录缓冲 8KB×2+结构 ~6KB, 握手大数运算还要临时堆),
    //   无 PSRAM 板堆本就紧张(实测 largest 可掉到 ~10KB, 握手报 wolfSSL -112/-342);
    //   池里那条空闲连接在文件下载期间纯属占地方, 关掉把 largest 顶上去。代价: 每项 setTaskFinish
    //   后的下一项下载要多一次握手, 可接受。
    HttpDownloader::closeCachedConnections();

    // [2026-09-01 逐项完成全刷配套] 等待 UI 全刷周期走完(loopTask 认领上一项完成 + _prevFb 已重新
    //   释放)再开始本项握手, 保证渲染的 52KB 分配不与本项 TLS 握手交错(largest 打散 -> -112/-342)。
    waitUiRefreshCycle(*s);

    // 作用: downloadToFileResume(url, dest, progress, cancel, username, password, expectedTotal) -> DownloadError。
    //   支持断点续传: 已有 partial 文件按 Range 续传; 已完整文件触发 416→OK(不重复下载)。
    //   [2026-09-28 方案A] 透传 item.size 作为 expectedTotal: 已完整书籍重开下载界面时, 在发 Range 前即判
    //   have==expectedTotal 直接 OK, 零重下。图片类已在上方(824行)删过 .tmp(have==0), 不会误触发短路。
    const auto result = HttpDownloader::downloadToFileResume(url, tmpDest, bookProgress, &s->cancel,
                                                            /*username*/ "", /*password*/ "",
                                                            static_cast<size_t>(item.size));

    // 【2026-08-25 Next 按钮→[2026-12-02 用户指令] Confirm Next 入口已移除】cancel 置位现只有一种
    //   来源(onExit 整轮取消, 只置 cancel/exited), 此处分流保留作防御:
    //   skipCurrent 已无置位入口(loop 的 Confirm 分支已删), 本 if 恒不命中 —— 真实路径只剩
    //   "cancel 置位 -> break 走收尾(关连接池+关射频)"。若将来恢复"跳到下一项"功能, 只需在 loop()
    //   加回置 cancel+skipCurrent 的 Confirm 分支, 本分流即可复用(含 exited 复检竞态防护)。
    if (s->cancel) {
      if (s->skipCurrent && !s->exited.load()) {
        s->skipCurrent = false;
        s->cancel = false;
        if (s->exited.load()) {  // 复检: onExit 恰好插队 -> 转整轮取消
          s->cancel = true;
          break;
        }
        LOG_INF(TAG, "Next: item %d skipped, partial kept for resume", i);
        { std::lock_guard<std::mutex> lk(s->statusMtx); s->status[i] = WAITING; }
        continue;  // for 循环 i+1 -> 下一项(外层条件 !s->cancel 已复位为可通过)
      }
      break;
    }

    if (result != HttpDownloader::OK) {
      LOG_ERR(TAG, "download failed id=%u result=%d", item.id, (int)result);
      { std::lock_guard<std::mutex> lk(s->statusMtx); s->status[i] = ERROR; }
      s->termSeq.fetch_add(1);  // [2026-09-01] 通知 UI: 又一项进入终态(触发逐项完成全刷)
      continue;
    }

    // 【2026-09-02 需求】图片类(type 1/2/3): 临时文件(.tmp)已落盘, 按魔数嗅探真实格式并改名为 <dir>/<name>.<ext>。
    //   文件名保留云端 name(见 imageBaseNameForItem), 不再用固定前缀; 下载前不再预删旧文件(保留文件名语义)。
    if (imgDir) {
      const std::string base = imageBaseNameForItem(item);
      // [2026-09-07 需求] 方案 A: 所有 type 优先用下载链接后缀作为格式; 仅当链接后缀不可识别为图片时,
      //   才回退魔数嗅探(推送 URL 常无扩展名, 纯靠 URL 会退化)。jpeg 归一为 jpg(对齐 FileBrowser 白名单)。
      std::string ext = urlExtension(resolveAbsoluteUrl(item.url));
      static const char* const kImgExts[] = {"png", "jpg", "jpeg", "bmp", "gif", "webp"};
      bool known = false;
      for (const char* e : kImgExts) if (ext == e) { known = true; break; }
      if (!known) ext = detectImageExt(tmpDest);  // 链接无扩展名/非图片后缀 -> 魔数兜底
      if (ext == "jpeg") ext = "jpg";             // FileBrowser 白名单认 .jpg, 不认 .jpeg
      const std::string realDest = std::string(imgDir) + "/" + base + "." + ext;
      if (realDest != tmpDest) {
        if (Storage.exists(realDest.c_str())) Storage.remove(realDest.c_str());  // 覆盖同名新下载(替换旧内容, FAT 重命名所需)
        HalFile tf;
        if (Storage.openFileForRead("DL", tmpDest.c_str(), tf) && tf) {
          if (!tf.rename(realDest.c_str())) LOG_ERR(TAG, "rename image failed: %s -> %s", tmpDest.c_str(), realDest.c_str());
          tf.close();
        } else {
          LOG_ERR(TAG, "open tmp for rename failed: %s", tmpDest.c_str());
        }
      }
      finalDest = realDest;  // setTaskFinish 上报最终路径
    }

    // 【2026-12-02 逐项提交】下载(或续传/416 已完整)成功 -> 记落盘路径后【立即】commitItem:
    //   setTaskFinish 返回 code==1 才标 DONE(显示"已完成"), 未确认标 SAVED(停在"下载完成"这一档)。
    //   状态翻转以服务器确认为准, 用户在列表看到的"完成"即真实完成(2026-12-02 用户确认语义)。
    //   注: 文件已落盘但尚未服务器确认, 若此刻被取消/崩溃, 下次重进本界面由 localFileComplete
    //   检测本地文件 -> 跳过下载 -> 立即补提交(见上方 commitItem 注释)。
    s->finalPaths[i] = finalDest;

    // [2026-09-07] 书籍(type 0)下载成功: 在同目录建空标记文件 bookId_<id>(无内容),
    //   保存 id → 书籍目录的映射, 供上层/后续按 id 反查。图片类(imgDir 非空)不建此标记。
    //   [2026-09-08] 目录名与落盘路径同源(bookBaseNameForItem 已剥 ".xxx"), 保证标记落在正确目录。
    //   [2026-11-24] 字体项(isFont)同样不建 —— 字体非书籍, 不进书籍 id 反查体系。
    //   [2026-12-02] 建标记只依赖"文件已落盘"(与提交成败无关), 移到 commitItem 之前。
    if (!imgDir && !isFont) {
      createBookIdMarker(makeCloudBookDir(bookBaseNameForItem(item)), item.id);
    }

    commitItem(i, item);
  }

  // [2026-12-02 逐项提交] 旧"集中提交阶段"已删除: setTaskFinish 移入每项的 commitItem
  //   (下载成功/本地已完整后立即提交, 见循环内注释)。收尾逻辑(关连接池/关射频)不变。

  s->current.store(-1);
  s->finished.store(true);
  // 【2026-08-13 修复 task_wdt】下载结束(成功/取消)后关掉射频: connectSavedWifiBlocking 已设
  // setAutoReconnect(false), AP 掉线不会再忙轮询; 此处关射频主要是省电 + 清掉空闲射频, 不留任何隐患。
  // 【2026-08-25 泄漏修补】下载整轮结束关连接池: 本 worker 每项 setTaskFinish 走 HttpDownloader
  //   缓存池(fetchUrl 成功会把 keep-alive TLS 连接放回池里, ~13KB DRAM/条)。原代码只关射频不关池,
  //   退出下载界面后这条 read.ai-calendar.cn 连接一直驻留 → free 持续少 ~13KB, 直到下次成功拉列表
  //   才被顺带回收。此处本 worker 已完成全部 HTTP, 关掉不影响在途请求(网络任务全在 TaskWorker
  //   单线程串行, 无并发使用者); PhonePush 随后的"返回刷新"会自己重建新连接, 语义不变。
  HttpDownloader::closeCachedConnections();
  if (WiFi.getMode() != WIFI_OFF) {
    LOG_INF(TAG, "download done: power down Wi-Fi radio");
    WiFi.mode(WIFI_OFF);
  }
  return nullptr;
}

// 【作用】从 SD 记录恢复已完成项(委托文件作用域 loadDlState)。
// 【入参】无(操作成员 dl_)。【返回值】无。
void CloudBookDownloadActivity::loadRecord() {
  if (dl_) loadDlState(*dl_);
}

// 【作用】每帧轮询: Back 退出; 状态变化(当前项/进度/完成数/结束)时请求重绘(节流)。
// 【入参】无。【返回值】无。
void CloudBookDownloadActivity::loop() {
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    // 作用: setResult 把本轮下载结果(doneCount/total)回传给父界面 PhonePushActivity(登记于
    //       startActivityForResult 的 resultHandler)。父界面据此在"整轮全部成功"时主动刷新一次
    //       getCloudList 列表(见 PhonePushActivity::onDownloadActivityResult)。
    //       dl_ 为空(理论不可达, onEnter 必建)则回传默认负载, 父界面视为无结果、不刷新。
    if (dl_) {
      setResult(ActivityResult{
          CloudDownloadResult{dl_->doneCount.load(), static_cast<int>(dl_->items.size())}});
    }
    finish();
    return;
  }

  if (!dl_) return;

  // [2026-12-01 需求] 列表分页: 任务行数超过一屏时, Up/Left = 上一页, Down/Right = 下一页
  //   (底部 "+N more" 提示同款键位)。行高随状态动态变化(下载行含进度条更高), 翻页采用"路径栈":
  //   下翻把当前页首压栈 + 跳到 renderLastVisible_(render 任务回写的"首个装不下项"), 上翻弹栈
  //   还原 —— 不依赖任何布局重算, 变行高下也能精确回到上一页页首; 栈空 ⇔ 第一页。
  //   状态翻转(项完成变矮)导致的页内漂移由 renderList 既有钳制兜底, 不会越界。
  {
    const int total = static_cast<int>(dl_->items.size());
    if (mappedInput.wasPressed(MappedInputManager::Button::Down) ||
        mappedInput.wasPressed(MappedInputManager::Button::Right)) {
      // 下翻条件: 还有装不下的行(renderLastVisible_ < total)且本屏非空(防 layout 异常死循环)。
      if (renderLastVisible_ > scrollOffset_ && renderLastVisible_ < total) {
        pageStartStack_.push_back(scrollOffset_);
        scrollOffset_ = renderLastVisible_;
        LOG_DBG(TAG, "page down: offset=%d (stack=%u)", scrollOffset_,
                static_cast<unsigned>(pageStartStack_.size()));
        requestUpdate();
      }
    } else if (mappedInput.wasPressed(MappedInputManager::Button::Up) ||
               mappedInput.wasPressed(MappedInputManager::Button::Left)) {
      // 上翻: 弹栈还原上一页页首; 栈空但 offset>0(状态变化导致漂移)则兜底回第一页。
      if (!pageStartStack_.empty() || scrollOffset_ > 0) {
        scrollOffset_ = pageStartStack_.empty() ? 0 : pageStartStack_.back();
        if (!pageStartStack_.empty()) pageStartStack_.pop_back();
        LOG_DBG(TAG, "page up: offset=%d", scrollOffset_);
        requestUpdate();
      }
    }
  }

  // [e39p1 低内存救急 2026-09-01] 首帧渲染【完成之后】再释放差分基准帧缓冲 _prevFb(51.75KB);
  //   释放成功后才正式起后台下载 worker —— 让 TLS 握手/下载缓冲在内存最充裕时分配, 缓解 low-heap 兜底拦掉(握手 -112/-342)。
  //   背景: 不释放时 DRAM 仅剩 ~10KB; 释放 _prevFb 把 largest 顶上去, 给 wolfSSL 记录缓冲(8KB×2)+ 结构(~6KB)+ 大数运算临时堆腾空间。
  //   安全: 释放条件加"renderDoneSeq_ > redrawReqSeq_"(最近一次绘制请求已实际渲染完成, displayBuffer 已返回),
  //   释放绝不与在途渲染竞态; 逐项完成全刷后本块会被重挂(见下方), 每个周期只回收内存, worker 只起一次。
  if (!prevFbReleased_ && enterMs_ != 0 &&
      millis() - enterMs_ > kReleasePrevFbDelayMs &&
      renderDoneSeq_.load() > redrawReqSeq_) {
    prevFbReleased_ = true;  // 先置位: 后续即便被 ensure 分配回来也不再重复释放, 本段不再重入
    const int heapBefore = ESP.getFreeHeap();
    // [2026-09-08] 同时记录【最大连续块】: free 总量会涨 52KB, 但 TLS 握手真正吃的是 largest。
    //   若释放后 largest 没涨到 ~52KB, 说明这 52KB 释放出的块被两侧存活分配夹住无法合并(碎片),
    //   或 displayBuffer()->ensurePrevFrameBuffer() 已在别处把它 realloc 回去了。
    const size_t largestBefore = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    display.releasePrevFrameBuffer();  // 释放 ~52KB 连续 DRAM, 给 TLS 握手腾空间
    const size_t largestAfter = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    dl_->uiPhase.store(0);  // 全刷周期结束: _prevFb 回到释放态, worker 闸门放行下一项/提交握手
    LOG_DBG(TAG, "released _prevFb: free %d -> %d, largest %u -> %u bytes",
            heapBefore, ESP.getFreeHeap(), (unsigned)largestBefore, (unsigned)largestAfter);
    if (!workerSpawned_) {  // 下载 worker 只起一次; 后续重挂周期只回收内存, 不重复起下载
      workerSpawned_ = true;
      spawnWorker();  // _prevFb 释放后再正式开始下载(此刻 DRAM 最充裕)
    }
  }

  // [2026-12-02 用户指令] Confirm 键的"Next(跳过当前项)"功能已整体移除: 底部按钮提示不再显示
  //   "Next"(见 renderList 底部 bar), 本按键响应分支也删除 —— 确认键在本页不再有任何功能响应,
  //   下载只能顺序进行或按 Back 整轮退出。worker 内的 skipCurrent 分流保留作防御
  //   (skipCurrent 现已无置位入口, 不会触发; DlState 字段保留, 恢复功能只需加回本分支)。

  // [2026-09-01 需求·逐项完成实时上屏] 下载进行中每有任务进入终态(DONE=落盘完成 / ERROR=失败)即【全刷】
  //   一次, 让列表上该项状态从 Downloading 实时变 Done/Failed 上屏(原先只在整轮结束才刷终帧,
  //   逐项完成期间屏幕一直停留在首帧)。
  //   全刷(而非 DU 差分)的原因: 下载期 _prevFb 已释放, 渲染时基准被重建为【全白】, 与面板残留不一致 ——
  //   直接差分会把旧文字/旧按钮残影留在屏上; forceFullClearNext()/forceSoftClearNext() 走真·全清
  //   (基准清白 + FULL_REFRESH), 面板与新帧严格对齐。[2026-10-22] 统一改走 forceSoftClearNext 白刷。
  {
    int terminal = 0;
    {
      std::lock_guard<std::mutex> lk(dl_->statusMtx);
      for (uint8_t st : dl_->status) {
        // [2026-09-08] SAVED 同属终态(本轮已处理完, 只是服务器未确认): 计入后 terminal 计数。
        //   [2026-12-02 逐项提交] 每项只在提交结果出来时翻转一次终态(DONE 或 SAVED), 不再有旧
        //   集中提交阶段"下载成功先标 DONE、提交失败再 DONE->SAVED"的两跳翻转(旧靠 SAVED 已计入
        //   terminal 避免二次全刷; 现每项天然只有一次 terminal 变化)。
        if (st == DONE || st == ERROR || st == SAVED) ++terminal;
      }
    }
    const bool newTerminal = (terminal != lastDrawnTerminal_);
    if (newTerminal) lastDrawnTerminal_ = terminal;  // 先记账; finished 已置的情形由终帧呈现
    const uint32_t ts = dl_->termSeq.load();
    const bool needRedraw = newTerminal && !dl_->finished.load();
    if (needRedraw) {
      dl_->uiPhase.store(1);  // 先关闸(先于认领与渲染): 杜绝 worker 在"已认领、未关闸"间隙开始下一项握手
      // [2026-11-10 用户指令] 云端逐项状态刷新改"黑色基刷"(不要全清): 黑基模式下不再预约
      //   forceFullClearNext(GC 强驱黑闪), requestUpdate → renderList → displayBuffer(FAST_REFRESH)
      //   走黑基分支常规帧 = LUT_DU_BLACKBASE 差分(台账恒黑, 新帧全幅重写语义, 无闪无残影)。
      //   非 black-base 构建(旧白基路径, _prevFb 重建为全白与面板不一致)保持原全清对齐行为。
      if (!display.isBlackBaseMode()) {
        display.forceFullClearNext();
      }
      requestUpdate();               // 重绘列表(该项状态变 Done/Failed)
      // 全刷会经 displayBuffer 入口把 _prevFb 重新分配回来(~52KB): 重挂释放计时(enterMs_),
      // 待本次渲染确认完成(renderDoneSeq_ 前进)且延时到点后由上方释放块再释放, 给下一项握手腾回内存。
      prevFbReallocated_ = true;      // 标记基准帧已被重建过(内容=全白), onExit 需走 ensure+全清恢复
      prevFbReleased_ = false;
      enterMs_ = millis();
      redrawReqSeq_ = renderDoneSeq_.load();
      LOG_DBG(TAG, "per-item status update: terminal=%d/%d -> full refresh", terminal, (int)dl_->items.size());
    }
    if (dl_->uiAckSeq.load() < ts) {
      dl_->uiAckSeq.store(ts);  // 认领 worker 到目前为止的全部终态标记(worker 闸门: 已认领 && uiPhase==0 才放行)
    }
  }

  // [2026-09-08 修复] WAITING -> DOWNLOADING 也要刷新: 否则屏幕一直停在 onEnter 首帧(全 WAITING),
  //   直到该项变成终态(DONE/ERROR/SAVED)才全刷, 用户看到的就是"Waiting 很久才变 Downloading/Done"。
  //   [2026-11-21 进度条 5% 步进刷新] 恢复行内进度条后, 触发条件从"当前项翻转"扩展为
  //   "当前项翻转 || 进度步进(progressPct/5)变化": progressPct atomic 每 chunk 都在变,
  //   若直接跟进度刷屏会每秒刷好几次; 除以 5 量化后每项至多 21 次重绘。复用终态全刷的同一套
  //   "关闸 + 全清 + 重挂释放"记账, 避免与渲染/握手竞态(_prevFb 的 52KB 分配/释放节奏不变,
  //   不产生新的内存碎片源 —— 与逐项完成全刷完全同路径)。
  if (!dl_->finished.load()) {
    const int cur = dl_->current.load();
    uint8_t curStRaw = WAITING;
    if (cur >= 0 && cur < (int)dl_->status.size()) {
      std::lock_guard<std::mutex> lk(dl_->statusMtx);
      curStRaw = dl_->status[cur];
    }
    const ItemStatus curSt = static_cast<ItemStatus>(curStRaw);
    const bool isDownloading =
        (cur >= 0 && cur < (int)dl_->status.size() && curSt == DOWNLOADING);
    const int progressStep = isDownloading ? dl_->progressPct.load() / 5 : -1;
    // [2026-11-21 低堆节流] 进度步进重绘额外要求距上次 ≥kProgressRedrawMinMs:
    //   每次重绘都会与 worker 的 TLS 传输/握手在时间轴上交织(一次握手的临时分配 ~22KB), 高频交织
    //   会把 largest 连续块逐步"钉死"变小(实机 31KB→14KB→7KB→3KB, 最终触发低堆静默重启)。
    //   项翻转(进入 Downloading)不受节流 —— 那是状态语义变化, 每项必刷一次。
    //   效果: 慢速大文件(5% 间隔 > 2.5s)保持 5% 粒度; 快速小文件自动合并为 ~2.5s 一刷, 少搅堆。
    const bool newItem = (cur != lastDrawnCurrent_);
    const bool newStep = (progressStep != lastProgressStep_);
    const bool throttled =
        (!newItem && newStep && millis() - lastProgressRedrawMs_ < kProgressRedrawMinMs);
    if (isDownloading && (newItem || (newStep && !throttled))) {
      dl_->uiPhase.store(1);  // 先关闸: 杜绝 worker 在"已认领、未关闸"间隙开始下一项握手
      // [2026-11-10 用户指令] 黑基模式下走"黑色基刷"(不预约 GC, FAST_REFRESH 走
      //   LUT_DU_BLACKBASE 差分无闪); 非 black-base 构建保持 forceFullClearNext 全清。
      if (!display.isBlackBaseMode()) {
        display.forceFullClearNext();
      }
      requestUpdate();               // 重绘列表(该项状态变 Downloading / 进度条前进 5%)
      prevFbReallocated_ = true;     // 标记基准帧已被重建过(内容=全白), onExit 需走 ensure+全清恢复
      prevFbReleased_ = false;
      enterMs_ = millis();           // 重挂释放计时: 待本次渲染完成 + 延时到点后再释放 _prevFb
      redrawReqSeq_ = renderDoneSeq_.load();
      lastDrawnCurrent_ = cur;
      lastProgressStep_ = progressStep;
      lastProgressRedrawMs_ = millis();
      LOG_DBG(TAG, "per-item status update: item %d -> Downloading, progress %d%% -> full refresh",
              cur, progressStep * 5);
    }
  }

  // [2026-08-27 需求2] 跳转时刷一次(见 onEnter) + 仅整轮完成时刷一次。
  //   下载期间逐项完成由上方"逐项完成全刷"块实时上屏; 本块只管终帧(整轮结束, doneCount 已定)。
  if (dl_->finished.load() && !lastFinished_) {
    lastFinished_ = true;
    // [2026-11-10 用户指令] 终帧同逐项刷新: 黑基模式下改"黑色基刷"(不预约 GC, FAST_REFRESH 走
    //   LUT_DU_BLACKBASE 差分, 无闪全幅重写); 非 black-base 构建保持 forceFullClearNext 全清
    //   (逐项提交可能把项翻成 SAVED/ERROR, 白基路径 _prevFb 为全白需全清对齐)。
    if (!display.isBlackBaseMode()) {
      display.forceFullClearNext();
    }
    prevFbReallocated_ = true;     // 终帧渲染也会把 _prevFb 重建为全白, onExit 需按"已重建"路径恢复
    requestUpdate();   // 终帧: 显示 Done/Failed 列表(含全部完成时的全 Done 列表, 不再弹 "No download items")
  }
}

// 【作用】绘制整页: 列表为空(无任何下载项)时居中 "No download items" 并画底部"返回"提示;
//   否则(含全部下载完成)标题栏 + 列表(项以 Done/Failed 状态呈现) + 底部按钮提示。
//   【2026-08-27 需求】全部完成后不再弹单独完成提示, 保持在列表视图。
// 【入参】RenderLock&& — 渲染互斥锁。【返回值】无。
void CloudBookDownloadActivity::render(RenderLock&& lock) {
  renderList(std::move(lock));
  // [2026-09-01 逐项完成全刷配套] 渲染完成计数(displayBuffer 已返回 = 面板已更新): loop() 据此确认
  //   "最近一次绘制请求已实际完成", 之后才释放 _prevFb / 放行 worker 下一项握手, 避免与渲染竞态。
  renderDoneSeq_.fetch_add(1);
}

void CloudBookDownloadActivity::renderList(RenderLock&&) {
  renderer.clearScreen();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();

  if (!dl_ || dl_->items.empty()) {
    renderer.drawCenteredText(UI_12_FONT_ID, pageHeight / 2, tr(STR_NO_DOWNLOAD_ITEMS));
    // 无下载项时也画底部"返回"提示, 否则用户无法退回(与完成页一致)。
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    // [2026-11-06 白刷→黑刷] 原 forceSoftClearNext()(白闪)改 forceFullClearNext()(LUT_GC 黑闪):
    //   用户指令"所有白刷都改回黑刷"。该 FULL_REFRESH 不武装时驱动侧同样走 LUT_GC 黑闪;
    //   显式预约走 displayBuffer 入口 _forceFullClear 分支(清白基准 + 强制全清), 语义一致。
    display.forceFullClearNext();
    renderer.displayBuffer(HalDisplay::FULL_REFRESH);
    return;
  }

  const int total = static_cast<int>(dl_->items.size());
  // 【2026-10-17 修复·标题栏计数与行状态不同步】改为渲染时遍历 status[] 统计 DONE 数, 不再读 doneCount。
  //   根因(旧集中提交方案): 行状态在"文件落盘成功"瞬间即被 worker 标 DONE, 行文案立刻变"完成";
  //   而 doneCount 要等提交阶段 setTaskFinish 服务器确认 code==1 才 +1 -> 下载期间必然出现
  //   "行显示 完成、计数仍 0/3"。
  //   [2026-12-02 逐项提交] 该根因已随方案消失: DONE 现在只在 setTaskFinish 确认后置位,
  //   行状态与 doneCount 语义天然对齐(都=服务器已确认); 本处仍直接读 status[] 保持单一数据源。
  //   改为与 drawItemRow 的行状态同一数据源(status[])、同一访问模式(render 只读 uint8 /
  //   worker 在 statusMtx 下写, 单字节读无撕裂), 计数与行状态永远一致。
  //   SAVED(文件已落盘但服务器未确认)的行文案是 "Saved (pending)" 而非 "完成", 故不计数,
  //   与头文件 :55 "SAVED 不计入 doneCount" 的语义对齐。doneCount 本身保留原语义(服务器
  //   确认完成数), 仍供 onExit 的 CloudDownloadResult(:1037) 使用, 此处不再读它。
  int done = 0;
  for (int i = 0; i < total; ++i) {
    if (static_cast<ItemStatus>(dl_->status[i]) == DONE) ++done;
  }
  // [2026-12-02] 原 const bool fin = dl_->finished.load() 已删: 它此前只喂 confirmLabel("Next")
  //   的显示条件, Confirm Next 移除后本函数不再需要 finished 态(底部恒显示"返回"+可选翻页提示)。

  // [2026-08-27 需求] 全部下载完成后【不再】单独弹 "No download items" 提示, 界面保持在列表视图:
  //   所有项在下方 drawItemRow 里以 "Done" 状态呈现, 用户可直接看到每项结果, 底部仍画 "返回" 提示可退回。
  //   即"完成态 == 普通列表(全 Done)", 不跳转、不弹额外完成提示。

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentBottom = pageHeight - metrics.buttonHintsHeight;
  const int availH = contentBottom - contentTop;

  // 钳制滚动偏移。
  //   [2026-12-01 分页] 旧钳制用固定 kRowH=120 粗估每屏行数(total - pageItems), 在动态行高
  //   (下载行含进度条更高、完成后变矮)下会把合法的翻页页首误钳回去(如最后一页 offset 被压回
  //   total - 粗估行数)。改为只保证"最后一行可作为页首"(scrollOffset_ ≤ total-1): 精确页界由
  //   render 两趟装框计算(本帧能画到哪项)与 loop() 的翻页路径栈管理, 粗估不再参与钳制。
  if (scrollOffset_ > total - 1) scrollOffset_ = total - 1;
  if (scrollOffset_ < 0) scrollOffset_ = 0;

  char hdrRight[16];
  snprintf(hdrRight, sizeof(hdrRight), "%d/%d", done, total);
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_CLOUD_DOWNLOAD), hdrRight);

  // [2026-11-21 视觉排序] 下载完成的任务沉底、正在下载的任务置顶(用户指令):
  //   视觉顺序 = 按状态三段稳定分区 —— ① DOWNLOADING(worker 活动项, 至多 1 项);
  //   ② WAITING(排队中, 保持原始相对顺序); ③ 终态 DONE/SAVED/ERROR(已处理完, 沉底, 原序)。
  //   【实现要点】worker 按【原始下标】for 循环下载且 current/status 均为下标语义, 绝不物理移动
  //   items/status 数组(会打乱 worker 迭代与下标对应); 排序只在渲染层做: 每帧按 status 现算
  //   视觉顺序, 零新增共享状态、零堆分配(三趟遍历代替排序)。状态翻转已有重绘触发(终态 termSeq
  //   全刷 / DOWNLOADING 翻转全刷), 新顺序随下一次全刷自动上屏 —— "UI 跟着刷新"无需新信号。
  //   scrollOffset_ 语义相应变为"视觉顺序中的起始可见位置"(实际恒 0, 无滚动处理), 钳制逻辑不变。
  auto forEachVisual = [&](auto&& visit) {
    for (int i = 0; i < total; ++i) {
      if (static_cast<ItemStatus>(dl_->status[i]) == DOWNLOADING && !visit(i)) return;
    }
    for (int i = 0; i < total; ++i) {
      if (static_cast<ItemStatus>(dl_->status[i]) == WAITING && !visit(i)) return;
    }
    for (int i = 0; i < total; ++i) {
      const ItemStatus st = static_cast<ItemStatus>(dl_->status[i]);
      if ((st == DONE || st == SAVED || st == ERROR) && !visit(i)) return;
    }
  };

  // [2026-11-21 动态行框] 行高随状态(是否含进度条行)与文案实际字体(CJK 后备 14pt 行高更大)逐行动态
  //   计算(见 rowFrameHeight), 逐行累计布局, 行间距 kRowGap —— 替换原"固定行高 120 等距排布"。
  //   从视觉位置 scrollOffset_ 起装得下几行就画几行(至少 1 行, 单行超高也照画, 不出现空白页)。
  //   [2026-11-21 低堆去碎片化] 不再用 std::vector 缓存全部行高(每帧渲染一次堆分配/释放, 高频刷屏
  //   时搅堆), 改为两趟就地计算(累计一趟定可见范围, 绘制一趟逐行重算); rowFrameHeight 只做
  //   resolveTextFontId/getLineHeight 查询, 无堆分配, 重复计算开销可忽略。
  // [2026-11-21 低堆节流] 进度步进重绘额外要求距上次 ≥kProgressRedrawMinMs(见 loop()), 与本块无关;
  //   [2026-11-21 标题净化方案整体撤销] 净化器(v1 查 flash 烘焙库/v2 查 SD 区间表)对堆防护实际
  //   零收益: SD 有的字照样逐字从 SD 加载字形(v1 想防的原始来源), SD 没有的字硬画也只走
  //   内存二分 + 替换框(零 SD IO, 已核实与 PhonePush/最近阅读/首页/FileBrowser 同一条安全链:
  //   onGlyphMiss → findGlobalGlyphIndex 失败即返回, U+FFFD 兜底, 不崩不累积)。故本界面与
  //   其它动态标题界面保持一致: 书名原样渲染, 缺字显示替换框(tofu), 不做逐码点替换。
  int lastVisible = scrollOffset_;  // "首行不可见项"的视觉位置(可见区间为 [scrollOffset_, lastVisible))
  {
    int pos = 0;      // 当前视觉位置
    int usedH = 0;
    forEachVisual([&](int i) {
      const bool firstVisible = (pos == scrollOffset_);
      if (pos < scrollOffset_) { ++pos; return true; }  // 滚动窗外不测高
      const int h =
          rowFrameHeight(renderer, static_cast<ItemStatus>(dl_->status[i]),
                         dl_->items[i].name.c_str());
      const int need = h + (firstVisible ? 0 : kRowGap);
      if (usedH + need > availH && lastVisible > scrollOffset_) return false;
      usedH += need;
      ++lastVisible;
      ++pos;
      return true;
    });
  }
  {
    int pos = 0;      // 当前视觉位置
    int ry = contentTop;
    forEachVisual([&](int i) {
      if (pos < scrollOffset_) { ++pos; return true; }   // 滚动窗外跳过
      if (pos >= lastVisible) return false;              // 可见区间已画完
      const int h =
          rowFrameHeight(renderer, static_cast<ItemStatus>(dl_->status[i]),
                         dl_->items[i].name.c_str());
      Rect row{metrics.contentSidePadding, ry, pageWidth - metrics.contentSidePadding * 2, h};

      ItemStatus st = static_cast<ItemStatus>(dl_->status[i]);
      int pct = 0;
      if (st == DOWNLOADING) pct = dl_->progressPct.load();  // 仅下载中显示进度条(行框也只给它加高)
      char sizeBuf[24];
      formatSizeTo(sizeBuf, sizeof(sizeBuf), dl_->itemBytes[i]);
      drawItemRow(renderer, row, dl_->items[i].name.c_str(), sizeBuf, st, pct, dl_->items[i].type);
      ry += h + kRowGap;
      ++pos;
      return true;
    });
  }
  // [2026-12-01 需求] 回写本帧"首个装不下项"的视觉位置, 供 loop() 的翻页键使用
  //   (render 任务写 / loop 读, int 单字与 scrollOffset_ 同款跨任务模式)。
  renderLastVisible_ = lastVisible;

  // [2026-12-01 需求] 撤掉底部"已存到设备,稍后同步"(STR_SAVED_ON_DEVICE)提示行——用户反馈
  //   没有用: SAVED 项的行内状态文案("Saved (pending)")本身已足够传达"文件在本地、服务器
  //   未确认", 底部整行说明属于重复信息, 且会与翻页/返回提示争夺底部空间。SAVED 的补提交
  //   逻辑不受影响(下次重进本界面仍会自动 416/重提), 仅删 UI 提示。
  const bool showMore = (lastVisible < total);  // [2026-11-21 动态行框] 按实际可见行数判断, 不再用粗估 pageItems

  // 底部按钮提示 [2026-12-02 用户指令] Confirm 位的 "Next"(跳到下一项)提示词已移除:
  //   下载只能顺序进行, 确认键不再有功能响应(loop 的置 cancel+skipCurrent 分支同步删除)。
  //   【2026-09-07 修复】下载过程中也显示"返回"按钮提示: 用户需要随时退出本界面。物理 Back 键在
  //   loop() 顶部 wasPressed(Back) 始终可退出(被中断的提交项下次重进本界面会补提交), 故仅补画提示、
  //   不影响提交安全 —— backLabel 不以 fin 为门控, 始终为 STR_BACK。
  const char* backLabel = tr(STR_BACK);
  // [2026-12-01 需求] 分页键位提示: 列表可翻页时(下方还有更多项, 或当前不在第一页),
  //   左/右硬件位显示 "左"/"右"(tr(STR_DIR_LEFT/RIGHT), 与阅读菜单同款文案, 字在烘焙集内);
  //   单页列表不显示, 避免暗示无效按键。上下键同样能翻页, 但提示条硬件位只有左右,
  //   文案以左右为准(loop() 分页分支四个方向键等效)。
  const bool canPage = showMore || scrollOffset_ > 0;
  const char* prevLabel = canPage ? tr(STR_DIR_LEFT) : "";
  const char* nextLabel = canPage ? tr(STR_DIR_RIGHT) : "";
  const auto labels = mappedInput.mapLabels(backLabel, /*confirmLabel*/"", prevLabel, nextLabel);
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}


