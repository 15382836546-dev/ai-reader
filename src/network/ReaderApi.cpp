#include "ReaderApi.h"

#include <Logging.h>

#include <functional>

#include "HttpApi.h"
#include "network/HttpDownloader.h"
#include "util/UrlUtils.h"  // 作用: UrlUtils::encodeQueryParam —— 对 query 参数值做百分号编码，转义空格/'/"/&/= 等不安全字符
#include "CrossPointSettings.h"  // [2026-12-03] SETTINGS —— getUpdateInfo 的 lang 跟随设备语言设置
#include "I18nKeys.h"            // [2026-12-03] Language 枚举(自动生成, lang 判定 ZH 用)

namespace {

// 增量抽取 JSON 顶层对象里 brace 深度为 2 的"元素对象"（即 data[] 数组的每个 {...}）。
// 边收字节边解析，缓冲里同时只保留一个元素，绝不缓存整包响应体（规避 DRAM OOM）。
class JsonDataArrayStreamer {
 public:
  explicit JsonDataArrayStreamer(std::function<void(const char*, size_t)> onElement)
      : onElement_(std::move(onElement)) {}

  void push(const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i) pushChar(static_cast<char>(data[i]));
  }

 private:
  void pushChar(char c) {
    if (inStr_) {
      if (esc_)
        esc_ = false;
      else if (c == '\\')
        esc_ = true;
      else if (c == '"')
        inStr_ = false;
    } else {
      if (c == '"') {
        inStr_ = true;
      } else if (c == '{') {
        if (braceDepth_ == 1 && !elemOpen_) {
          elemOpen_ = true;
          elem_.clear();
        }
        if (elemOpen_) elem_.push_back(c);
        ++braceDepth_;
        return;
      } else if (c == '}') {
        if (braceDepth_ > 0) --braceDepth_;
        if (elemOpen_) {
          elem_.push_back(c);
          if (braceDepth_ == 1) {
            elemOpen_ = false;
            if (onElement_) onElement_(elem_.data(), elem_.size());
            elem_.clear();
          }
        }
        return;
      }
    }
    if (elemOpen_) elem_.push_back(c);
  }

  std::function<void(const char*, size_t)> onElement_;
  std::string elem_;
  int braceDepth_ = 0;
  bool elemOpen_ = false;
  bool inStr_ = false;
  bool esc_ = false;
};

// 【作用】从下载地址(dow_url/url)的末段取文件名, 作为 title 缺失时的"展示名/落盘名"兜底。
//   例: "https://ai-reader.com.cn/uploads/screensaver/中文图书下载不.png?x=1" -> "中文图书下载不.png"
// 【为什么需要】实测后端对部分类型(如 type=3 截图/屏保类)不下发 title/name, 使 CloudFileItem.name 为空,
//   于是: ① CloudDL/PhonePush 列表的"文件名行"画成空白; ② 落盘名退化成 type_id(实测 /Cloud/Image/61.png)。
//   URL 末段始终带真实文件名, 故以其兜底。本服务端下发的 dow_url 是【原始 UTF-8】(非百分号编码),
//   故此处不做百分号解码; 若将来后端改为下发编码 URL, 需在此补一层解码。
// 【入参】url — 原始下载地址。
// 【返回值】std::string — 末段文件名(已去 query/fragment); 解析不出(空 URL)时返回空串。
std::string fileNameFromUrl(const std::string& url) {
  // 作用: find_first_of("?#") -> size_t —— 截掉 query/fragment, 避免把 "?x=1" 当成文件名的一部分。
  const size_t q = url.find_first_of("?#");
  const std::string path = (q == std::string::npos) ? url : url.substr(0, q);
  // 作用: find_last_of('/') -> size_t —— 取最后一个 '/' 之后的部分作为文件名。
  const size_t slash = path.find_last_of('/');
  return (slash == std::string::npos) ? path : path.substr(slash + 1);
}

}  // namespace

namespace ReaderApi {

const std::string getUpdateInfo(const std::string& platform) {
  // [2026-12-03 用户指令] lang 跟随设备语言: 设置为中文(ZH)传 "zh-Hant"(服务端繁中码),
  //   其余(EN/JP)一律传 "en"。原先写死 "en" 导致中文界面下 What's new 卡片也只能拿英文说明。
  //   注: getUpdateInfo 跑在 worker pthread 里, 这里读 SETTINGS.language(uint8_t)与全库
  //   其他 worker 读设置字段的做法一致(单字节读写, 无需加锁); "zh-Hant" 仅含字母数字与
  //   连字符, URL 安全, 无需 encodeQueryParam(getFontList 编码是因为其 lang 为任意入参)。
  const std::string lang =
      (SETTINGS.language == static_cast<uint8_t>(Language::ZH)) ? "zh-Hant" : "en";
#ifdef OTATEST_ENV
  // [2026-11-27] OTA 测试环境([env:otatest]): version 固定传 "1.0.0", 让测试接口
  //   api/device/testdeviceUpdate 稳定命中测试更新包; 其余 env 仍取 CROSSPOINT_VERSION。
  const std::string version = "1.0.0";
#else
  const std::string version = CROSSPOINT_VERSION;
#endif
  // 作用: 在更新查询 URL 末段追加 &platform= 查询参数(国内 device1 / 国外 device0), 供服务端区分区域下发。
  const std::string url = Http::GETUPDATEINFO + "?lang=" + lang + "&version=" + version + "&platform=" + platform;
  std::string result;
  std::string username;
  std::string password;
  HttpDownloader::fetchUrl(url, result, username, password, false);
  return result;
}

// [2026-11-10 新增] 【作用】拉取云端字体更新列表(api/book/fontList, 见 ReaderApi.h 声明处注释)。
//   与 getUpdateInfo 同构: 拼 URL → HttpDownloader::fetchUrl(阻塞 TLS) → 返回原始 JSON 文本。
// 【入参】lang —— 语言代码(如 "zh-Hans")。
// 【返回值】std::string —— 服务器原始 JSON; 空串=网络失败/超时。
const std::string getFontList(const std::string& lang) {
  // 作用: encodeQueryParam(lang) -> std::string —— 对语言代码做严格百分号编码
  //   ("zh-Hans" 本身 URL 安全, 编码仅为对齐 setBookProgress 的参数处理惯例, 防御未来传入含特殊字符的语言码)。
  const std::string encLang = UrlUtils::encodeQueryParam(lang);
  const std::string url = Http::GETFONTLIST + "?lang=" + encLang;
  LOG_DBG("getFontList", "url:%s", url.c_str());
  std::string result;
  std::string username;
  std::string password;
  // 作用: HttpDownloader::fetchUrl(url, out, user, pass, post) -> bool/写 out ——
  //   阻塞式 HTTPS GET, 把响应体写入 result; 失败时 result 为空。必须在 pthread 上下文调用。
  HttpDownloader::fetchUrl(url, result, username, password, false);
  LOG_DBG("getFontList", "result:%s", result.c_str());
  return result;
}
const std::string setBookProgress(const std::string& deviceId, const std::string& time,
                                  const std::string& pages, const std::string& totalPage,
                                  const std::string& book_id, const std::string& book_name) {
  // 作用: 向云端上报某本书的阅读进度/时长(api/book/addTime)。
  //       与 setTaskFinish 同构: 把各参数做严格百分号编码后拼进 query 串, 用 HttpDownloader 拉取响应,
  //       返回服务器 JSON 文本(失败可能为空)。调用点在 ReadProgressReporter::uploadWorker。
  const std::string encDevice = UrlUtils::encodeQueryParam(deviceId);
  const std::string encTime = UrlUtils::encodeQueryParam(time);
  const std::string encPages = UrlUtils::encodeQueryParam(pages);
  const std::string encTotalPage = UrlUtils::encodeQueryParam(totalPage);
  const std::string encBook = UrlUtils::encodeQueryParam(book_id);
  const std::string encBookName = UrlUtils::encodeQueryParam(book_name);
  std::string url = Http::SETBOOKPROGRESS + "?device_id=" + encDevice + "&book_id=" + encBook + "&time=" + encTime +
                    "&pages=" + encPages + "&totalPage=" + encTotalPage + "&bookName=" + encBookName;
  LOG_DBG("setBookProgress", "url:%s", url.c_str());
  std::string result;
  std::string username;
  std::string password;
  HttpDownloader::fetchUrl(url, result, username, password, false);
  LOG_DBG("setBookProgress", "result:%s", result.c_str());
  return result;
}

const std::string setTaskFinish(const std::string& id, const std::string& path) {
  // 作用: 把 path 作为 query 参数值做严格百分号编码，转义空格/'/"/&/=/#/? 等
  //       不安全字符，避免文件名里的符号把请求 URL 截断或让服务器解析失败。
  // 例: "/cloud/97/Hegel's Lectures.txt" -> "...&path=/cloud/97/Hegel%27s%20Lectures.txt"
  const std::string encPath = UrlUtils::encodeQueryParam(path);
  std::string url = Http::SETTASKFINISH + "?id=" + id + "&path=" + encPath;
  LOG_DBG("setTaskFinish", "id:%s raw_path:%s url:%s", id.c_str(), path.c_str(), url.c_str());
  std::string result;
  std::string username;
  std::string password;
  HttpDownloader::fetchUrl(url, result, username, password);
  LOG_DBG("setTaskFinish", "result:%s", result.c_str());
  return result;
}

bool getCloudList(const std::string& uid, std::vector<CloudFileItem>& out) {
  out.clear();
  std::string url = Http::GETCLOUDLIST + "?device_id=" + uid;
  LOG_DBG("getCloudList", "url:%s", url.c_str());
  std::string username;
  std::string password;

  // 作用: 复用一份小 JsonDocument 做单元素解析，避免每个元素都新建文档带来的堆碎片。
  //       单元素很小（顶层只有 id/title/url 等几个字段），JsonDocument 按需增长即可。
  JsonDocument doc;

  // 作用: JsonDataArrayStreamer 边收字节边抽取 data[] 里每个顶层元素对象 {...}，
  //       每抽到一个完整元素就回调，把单个元素反序列化为 CloudFileItem 并 emplace 进 out。
  //       整包响应体绝不进入内存——峰值只保留一个元素，规避 DRAM OOM。
  JsonDataArrayStreamer streamer([&](const char* elem, size_t len) {
    // 作用: deserializeJson(doc, elem, len) -> DeserializationError，把单个元素 JSON 解析进 doc。
    //       显式传入 len，支持非 '\0' 结尾的片段（elem_ 缓冲即如此）。
    const DeserializationError err = deserializeJson(doc, elem, len);
    if (err) {
      LOG_ERR("getCloudList", "element parse error: %s", err.c_str());
      doc.clear();
      return;
    }
    // 作用: doc.as<JsonObject>() 取得该元素对象（元素顶层是 {...}）。
    JsonObject obj = doc.as<JsonObject>();
    CloudFileItem item;
    // 字段映射：真实 payload 元素顶层为 id/user_id/device_id/type_id/type/status/created_time，
    //          以及列表展示用的 title(name) 与下载地址 dow_url(url)。
    item.id = obj["id"] | 0;
    item.user_id = obj["user_id"] | 0;
    item.device_id = obj["device_id"] | 0;
    item.type_id = obj["type_id"] | 0;
    item.type = obj["type"] | 0;
    item.status = obj["status"] | 0;
    item.created_time = obj["created_time"] | 0;
    // [2026-09-28 方案A] 解析服务端下发的单文件字节大小, 作为 downloadToFileResume 的 expectedTotal 来源,
    //   用于"已完整文件重开下载界面时零重下"短路。JSON 键名以真机/服务端为准, 故做多键兼容探测:
    //   优先 "size", 回退 "file_size"/"length"/"total_size"; 命中哪个记 matchedKey 供日志确认真实键名。
    //   注意: 本工程此前【未解析】任何 size 字段 —— 若服务端确实不下发, 则所有键皆空 -> size 保持 0
    //   -> expectedTotal=0 -> 不触发短路 -> 自动回退既有 Edit-1 行为(结果正确, 仅多一次重下, 无回归)。
    //   真机跑一次 cloud list 即可从下方日志确认服务端到底用哪个键(或确认根本没下发)。
    const char* matchedKey = nullptr;
    if (obj["size"]) { item.size = obj["size"] | 0; matchedKey = "size"; }
    else if (obj["file_size"]) { item.size = obj["file_size"] | 0; matchedKey = "file_size"; }
    else if (obj["length"]) { item.size = obj["length"] | 0; matchedKey = "length"; }
    else if (obj["total_size"]) { item.size = obj["total_size"] | 0; matchedKey = "total_size"; }
    if (matchedKey) {
      LOG_INF("getCloudList", "item '%s' size=%llu (key=%s)", item.name.c_str(),
              (unsigned long long)item.size, matchedKey);
    } else {
      LOG_INF("getCloudList", "item '%s' NO size field in payload (expectedTotal disabled)", item.name.c_str());
    }
    // 兼容两种命名：优先 title/dow_url，缺失时回退 name/url（避免某些后端字段名不同）。
    const char* t = obj["title"];
    if (!t) t = obj["name"];
    if (!t) t = "";
    item.name = t;
    const char* u = obj["dow_url"];
    if (!u) u = obj["url"];
    if (!u) u = "";
    item.url = u;
    // [2026-09-16 修复] title/name 均缺失时(实测 type=3 类项后端不下发 title -> name 为空), 用下载地址
    //   末段文件名兜底。否则: ① 列表"文件名行"空白(用户截图"完成下面是空的"); ② 落盘名退化成 type_id
    //   (实测 dest=/Cloud/Image/61.tmp -> raw_path:/Cloud/Image/61.png)。兜底后展示名与落盘名都变成真实文件名。
    if (item.name.empty()) item.name = fileNameFromUrl(item.url);
    const char* l = obj["local_path"];
    if (!l) l = obj["local_path"];
    if (!l) l = "";
    item.local_path = l;
    out.emplace_back(std::move(item));
    doc.clear();  // 复用 doc，避免逐元素 new 增加碎片
  });

  // 作用: HttpDownloader::fetchUrl(url, onData, ...) -> bool，逐块回调 body 字节。
  //       第二参数是 DataCallback：每收到一块 body 就 push 给 streamer 增量解析；
  //       回调返回 false 会中断传输。这里恒返回 true（流式解析不主动中断）。
  const bool ok = HttpDownloader::fetchUrl(
      url,
      [&streamer](const uint8_t* data, size_t len) {
        streamer.push(data, len);
        return true;
      },
      username, password, false);

  if (!ok) {
    LOG_ERR("getCloudList", "request failed, uid=%s", uid.c_str());
    return false;
  }
  LOG_DBG("getCloudList", "parsed %d item(s)", (int)out.size());
  return true;
}

std::string getBookDetail(const std::string& deviceId) {
  std::string url = Http::GETBOOKDETAIL + "?id=" + deviceId;
  LOG_DBG("getBookDetail", "url:%s", url.c_str());
  std::string result;
  std::string username;
  std::string password;
  HttpDownloader::fetchUrl(url, result, username, password, false);
  LOG_DBG("getBookDetail", "result:%s", result.c_str());
  return result;
}

std::string getImageDetail(const std::string& id) {
  std::string url = Http::GETIMAGEDETAIL + "?id=" + id;
  LOG_DBG("getBookDetail", "url:%s", url.c_str());
  std::string result;
  std::string username;
  std::string password;
  HttpDownloader::fetchUrl(url, result, username, password, false);
  LOG_DBG("getImageDetail", "result:%s", result.c_str());
  return result;
}

std::string& getDeviceId(const std::string& uid) {
  static std::string device_id;
  if (!device_id.empty() && device_id != "-1") {
    return device_id;
  }
  std::string url = Http::GETDEVICEID + "?platformIO=" + uid;
  LOG_DBG("getDeviceId", "url:%s", url.c_str());
  std::string result;
  std::string username;
  std::string password;
  HttpDownloader::fetchUrl(url, result, username, password, false);
  LOG_DBG("ReaderApi", "getDeviceId result:%s", result.c_str());

  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, result.c_str());
  if (err) {
    LOG_DBG("ReaderApi", "getDeviceId err:%d", err.code());
    return device_id;
  }

  LOG_DBG("getDeviceId", "result:%s", result.c_str());

  // 取出 data.id（整数），转为字符串写入 device_id
  const int id = doc["data"]["id"] | -1;
  device_id = std::to_string(id);

  LOG_DBG("getDeviceId", "device_id:%s", device_id.c_str());
  return device_id;
}
}  // namespace ReaderApi