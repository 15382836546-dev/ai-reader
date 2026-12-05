#pragma once
#include <string>

#include "network/HttpDownloader.h"
namespace Http {
// 【作用】请求域名根。按编译期区域宏 REGION_CN 选择节点:
//   -DREGION_CN=1 ([env:e39p1_cn] 国内版) => 国内节点 https://cn.ai-reader.com.cn/
//   未定义        ([env:e39p1] 国际版)   => 默认节点 https://ai-reader.com.cn/
// 所有 API 路径常量(VRCODE / GETCLOUDLIST ...)均以 std::string(DONAME)+"api/..." 拼接,
// 故切换 DONAME 即可整体切换请求域, 无需逐个改路径。宏定义见 platformio.ini:324。
#ifdef REGION_CN
constexpr const char* const DONAME = "https://cn.ai-reader.com.cn/";
#else
constexpr const char* const DONAME = "https://ai-reader.com.cn/";
#endif
inline const std::string VRCODE = std::string(DONAME) + "api/device/submitDevice";
inline const std::string GETCLOUDLIST = std::string(DONAME) + "api/book/coludList";
inline const std::string GETDEVICEID = std::string(DONAME) + "api/device/getDevice";
inline const std::string GETBOOKDETAIL = std::string(DONAME) + "api/book/bookDetails";
inline const std::string GETIMAGEDETAIL = std::string(DONAME) + "api/book/deviceArticItem";
inline const std::string SETTASKFINISH = std::string(DONAME) + "api/book/coludStatus";
inline const std::string SETBOOKPROGRESS = std::string(DONAME) + "api/book/addTime";
#ifdef OTATEST_ENV
// [2026-11-27] OTA 测试环境([env:otatest], 见 platformio.ini): 升级判断改走测试接口;
//   其余 env 不定义 OTATEST_ENV, 仍走正式接口 api/device/deviceUpdate。
inline const std::string GETUPDATEINFO = std::string(DONAME) + "api/device/testdeviceUpdate";
#else
inline const std::string GETUPDATEINFO = std::string(DONAME) + "api/device/deviceUpdate";
#endif
// [2026-11-10 新增] 字体更新列表接口(FontUpdateActivity 用): 返回 data[] 数组,
//   每项 {id,title,url,des,image,size,lang}; 按语言查询: ?lang=zh-Hans。
//   响应示例: {"code":1,"msg":"请求成功","data":[{"title":"NotoSansSC",
//             "url":"https://.../NotoSansSC.cpfont","size":"16","lang":"zh-Hans",...}]}
inline const std::string GETFONTLIST = std::string(DONAME) + "api/book/fontList";
inline const std::string DELETECLOUDITEM = std::string(DONAME) + "api/book/deleteAppCloudList";//device_id string ,ids string 1,2,3,4
//https://ai-reader.com.cn/api/book/deleteAppCloudList?device_id=109&ids=853


}  // namespace Http
