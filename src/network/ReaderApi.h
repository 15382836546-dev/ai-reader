#pragma once

#include <ArduinoJson.h>

#include <cstdint>
#include <string>
#include <vector>

#include "network/HttpDownloader.h"
#ifndef HTTP_CODE_SUCCESS
#define HTTP_CODE_SUCCESS 1
#define FILE_TYPE_BOOK 0
#define FILE_TYPE_WALPAGE 1
#define FILE_TYPE_BOOKCOVER 2
#define FILE_TYPE_SCREENCOVER 3
// [2026-09-08 新增] type=4 = 图片(服务器下发的通用图片项, 如 reader_import_*_pic1.png)。
//   归类与【处理逻辑】全部与 FILE_TYPE_WALPAGE(1) 一致: 落 /Cloud/Image、按魔数嗅探真实扩展名、
//   不做"本地已存在即跳过"(始终重新下载覆盖)。此前该值未在枚举内, 被 default 当书籍存成 .txt。
#define FILE_TYPE_IMAGE 10000
#endif

// 【作用】云端推送文件项，对应 getCloudList 返回的 data[] 数组里每个元素。
//   name  — 列表显示文件名（真实 payload 取元素顶层 title）。
//   url   — 下载地址（真实 payload 取元素顶层 dow_url）。
//   size  — [2026-09-28 方案A] 服务端下发的单文件字节大小(本工程此前【未解析】任何 size 字段,
//           此处为新增; JSON 键名以真机/服务端为准, 见 ReaderApi.cpp getCloudList 的多键兼容探测)。
//           作为 downloadToFileResume 的 expectedTotal 来源, 用于"已完整文件重开下载界面时零重下"短路。
//   其余字段为数据库外键/状态/时间戳，按需使用。
//command书籍为0，壁纸为1，书封为2，屏保为3，图片为4
struct CloudFileItem {
  std::string name;
  std::string url;
  std::string local_path;
  uint32_t id;            // 记录主键
  uint32_t user_id;       // 用户 id(外键)
  uint32_t device_id;     // 设备 id(外键)
  uint32_t type_id;       // 业务子类型 id(外键)
  uint8_t type;           // 记录类型(0=?, 见业务枚举)
  uint8_t status;         // 处理状态(0=?, 见业务枚举)
  uint32_t created_time;  // 创建时间, 秒级 Unix 时间戳(2038 前安全)
  uint64_t size = 0;      // [2026-09-28 方案A] 单文件字节大小; 默认 0=上游未提供 -> expectedTotal 失效(自动回退旧行为)
};

namespace ReaderApi {

// 设备平台标识(platform): 每个 env 经 platformio.ini 注入 -DDEVICE_PLATFORM="..." 区分固件变体,
//   供 api/device/deviceUpdate 的 &platform= 查询参数, 让服务端下发对应构建的更新包。
//   取值表(见 platformio.ini 各 [env:] 段):
//     [env:e39p1]       -> "device0"        (国外基础版, 3.98" 屏)
//     [env:e39p1_cn]    -> "device1"        (国内版, 3.98" 屏)
//     [env:e39p1_42]    -> "device0_45"     (国外版, 4.2" 屏)
//     [env:e39p1_42_cn] -> "device1_45"     (国内版, 4.2" 屏)
//     [env:e39p1_touch] -> "device0_touch"  (触摸版, 3.98" 屏)
//     [env:e39p1_jlx]   -> "device0_JLC"    (JLX 定制版, 3.98" 屏)
//   未显式注入的 env(如 default / slim / gh_release / e39p1_psram 继承 e39p1)回退:
//     定义了 -DREGION_CN=1 的视为国内 => "device1", 否则 => "device0"(默认国外)。
//   与 VRCodeActivity::buildQrPayload 的二维码区域后缀(-DREGION_CN)解耦: 二者语义独立,
//   OTA platform 不再由区域宏推导, 而由本宏精确指定。getUpdateInfo 的 platform 默认取自此处,
//   调用点无需感知固件变体; 也可显式传入覆盖(如测试)。
#ifndef DEVICE_PLATFORM
  #ifdef REGION_CN
    #define DEVICE_PLATFORM "device1"
  #else
    #define DEVICE_PLATFORM "device0"
  #endif
#endif
inline const char* getUpdatePlatform() {
  return DEVICE_PLATFORM;
}

// 【作用】向云端上报某本书的阅读进度(api/book/addTime): 已读页数 + 总页数 + 阅读分钟 + 书名。
//   device_id/book_id 用于定位书籍; time 为本次阅读分钟数(>=1); pages 为已读页数;
//   totalPage 为该书总页数; book_name 为书名(来自阅读器 getTitle(), EPUB/PDF/TXT/XTC 通用)。
//   所有参数经 UrlUtils::encodeQueryParam 严格编码后拼进 query 串,
//   用 HttpDownloader 拉取响应, 返回服务器 JSON 文本(失败可能为空)。
// 【入参】deviceId —— 设备唯一标识(来自 getDeviceId); time —— 阅读分钟数(>=1, 字符串形式);
//         pages —— 该书已阅读页数(>=1, 字符串形式); totalPage —— 该书总页数(字符串形式);
//         book_id —— 书籍 id(内容特征码, epub/txt/pdf/xtc 通用, 见 FeatureCode);
//         book_name —— 书名(来自阅读器 getTitle(), 可能含中文/空格, 会被严格编码)。
// 【返回值】std::string —— 服务器原始 JSON 文本; 空串=网络失败/超时。
const std::string setBookProgress(const std::string& deviceId, const std::string& time,
                                  const std::string& pages, const std::string& totalPage,
                                  const std::string& book_id, const std::string& book_name);
// 【作用】拉取 OTA/版本更新信息(阻塞 TLS, 必须在 pthread 内调)。
// 【入参】platform —— 设备平台标识(见 getUpdatePlatform): 由各 env 经 -DDEVICE_PLATFORM 精确指定
//        (如 "device0" / "device1" / "device0_45" / "device1_45" / "device0_touch" / "device0_JLC")。
//        拼入请求 URL 的 &platform= 查询参数, 供服务端区分固件变体下发对应的更新包。
//        [2026-12-03] &lang= 跟随设备语言: SETTINGS.language 为中文(ZH)传 "zh-Hant",
//        其余(EN/JP)传 "en"(原先写死 "en") —— 服务端按该码下发对应语言的更新说明 message。
// 【返回值】std::string —— 服务器原始 JSON 文本; 空串=网络失败/超时。
const std::string getUpdateInfo(const std::string& platform = getUpdatePlatform());

// [2026-11-10 新增] 【作用】拉取云端字体更新列表(阻塞 TLS, 必须在 pthread 内调)。
//   对应 Http::GETFONTLIST(api/book/fontList), 返回原始 JSON 由调用方解析:
//   {"code":1,"msg":"请求成功","time":"...","data":[{"id":2,"title":"NotoSansSC",
//    "url":"https://.../xxx.cpfont","des":"官方字体","image":"https://.../xxx.png",
//    "size":"16","lang":"zh-Hans"}]}
//   调用方(FontUpdateActivity fetch worker)在 data[] 里取 size=="16" 的项,
//   用其 title/url 落盘到 /fonts/<title>/<title>_<size>.cpfont。
// 【入参】lang —— 语言代码(如 "zh-Hans"), 经 UrlUtils::encodeQueryParam 编码后拼进 ?lang=。
// 【返回值】std::string —— 服务器原始 JSON 文本; 空串=网络失败/超时。
const std::string getFontList(const std::string& lang);

// 【作用】流式拉取云端推送文件列表：逐块接收响应体，增量抽取 data[] 中每个元素并解析为
//        CloudFileItem，写入 out。不缓存整包响应体（避免 DRAM 峰值，规避 OOM）。
// 【入参】uid —— 设备唯一标识；out —— 输出列表（调用前会被清空）。
// 【返回值】bool —— true 表示请求成功（out 可能为空=EMPTY），false 表示网络失败。
bool getCloudList(const std::string& uid, std::vector<CloudFileItem>& out);

/**
 * {
    "code": 1,
    "msg": "success",
    "time": "1786340234",
    "data": [
        {
            "id": 14,
            "user_id": 14,
            "device_id": 17,
            "type_id": 118,
            "type": 0,
            "status": 0,
            "created_time": 1786175528
        },
    ]
}
 */
std::string& getDeviceId(const std::string&);
std::string getBookDetail(const std::string&);
std::string getImageDetail(const std::string&);
// 【作用】图书下载完成后，通知服务器该推送任务已完成（标记 result 状态）。
// 【入参】id —— 图书的 type_id（业务子类型 id，字符串形式）；path —— 图书落盘的 SD 卡路径（如 /cloud/<type_id>/<title>.txt）。
// 【返回值】std::string —— 服务器响应体（JSON 文本，失败可能为空）。
const std::string setTaskFinish(const std::string& id, const std::string& path);
/**
 * {
    "code": 1,
    "msg": "success",
    "time": "1786339314",
    "data": {
        "id": 97,
        "book_id": 58169,
        "title": "Hegel's Lectures on the History of Philosophy: Volume 3 (of 3)",
        "author": "Hegel, Georg Wilhelm Friedrich",
        "languages": "en",
        "category": "哲学思想",
        "copyright": 0,
        "download_count": 178021,
        "cover_url": "https://www.gutenberg.org/cache/epub/58169/pg58169.cover.medium.jpg",
        "epub_url": "https://www.gutenberg.org/ebooks/58169.epub3.images",
        "mobi_url": "https://www.gutenberg.org/ebooks/58169.kf8.images",
        "txt_url": "https://www.gutenberg.org/ebooks/58169.txt.utf-8",
        "html_url": "https://www.gutenberg.org/ebooks/58169.html.images",
        "pdf_url": "",
        "rdf_url": "https://www.gutenberg.org/ebooks/58169.rdf",
        "subjects": "[\"Philosophy -- History\"]",
        "bookshelves": "[\"Category: History - Medieval/Middle Ages\", \"Category: History - Modern (1750+)\",
\"Category: History - Religious\", \"Category: Philosophy & Ethics\"]", "create_time": "2026-05-28 16:22:59",
        "category_id": 1,
        "hot": 4
    }
}
 */

}  // namespace ReaderApi