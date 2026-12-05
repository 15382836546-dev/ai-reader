#pragma once

// ===========================================================================
// VoiceTranscriptionApi.h —— 语音转文字服务端接口封装(边录边传的"上传+取文本"唯一出入口)
// ---------------------------------------------------------------------------
// 【文件作用】
//   把"把一段 WAV 上传到服务器 + 从响应里取出转写文本"这件事封装在一个静态函数里。
//   VoiceRecorderActivity 只调 transcribeSegment(), 不关心 HTTP 细节 —— 服务端接口
//   给到后【只改本文件的 3 处】(见下方 "【接口替换点】"):
//     ① kEndpoint       —— URL(含协议/路径)
//     ② 请求体格式      —— buildPayload(): 当前 application/octet-stream 裸 WAV
//     ③ 响应解析        —— parseTranscript(): 当前支持 {"text":"..."} 与纯文本两种
//
// 【调用约束 · 项目铁律】
//   transcribeSegment() 内含 HTTPS, 必须在 pthread 上下文调用(本项目的 TaskWorker),
//   绝不能在 loopTask/FreeRTOS task 直接调 —— wolfSSL/mbedTLS 依赖 pthread-local-storage。
//   本函数本身不启动线程, 由调用方决定在哪执行。
//
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   <string>  → std::string(URL / 请求体 / 响应体 / 返回文本)。
//   <cstdint> → uint8_t / size_t(WAV 字节缓冲)。
// ===========================================================================

#include <cstddef>
#include <cstdint>
#include <string>

class VoiceTranscriptionApi {
 public:
  // 单次转写结果。
  struct Result {
    bool ok = false;         // true=HTTP 2xx 且解析出文本(空文本也算 ok, 由调用方决定如何处理)
    int httpStatus = 0;      // HTTP 状态码; <0 = 传输层失败
    std::string text;        // 转写出的文本(UTF-8)
    std::string error;       // 失败原因(UI 英文, 仅日志/调试用)
  };

  // 【作用】把一段 WAV 上传到转写服务并取回文字。
  //   【接口替换点 ①】kEndpoint —— 换成真实服务地址(http 或 https 均可, 底层自动选传输)。
  //   【接口替换点 ②】请求体格式 —— 当前 application/octet-stream 裸 WAV。
  //   【接口替换点 ③】响应解析 —— current supports {"text":"..."} 与纯文本两种。
  // 【入参】wavPayload —— 完整 WAV 字节(含 44 字节头)。【按 const 引用传入, 函数内不再拷贝:
  //   96KB 段在无 PSRAM 板上拷两份会挤爆堆; 调用方用 move 把所有权交进来最佳】。
  // 【返回值】Result —— ok/httpStatus/text/error。
  // 【注意】必须在 pthread 上下文调用(见文件头约束)。
  static Result transcribeSegment(const std::string& wavPayload);

  // 【作用】从 JSON 响应里提取 text 字段(当前实现支持 "text":"..." 与纯文本两种)。
  //   供单元测试/串口 CMD 单独验证解析逻辑, 不依赖网络。
  // 【入参】response —— HTTP 响应体字符串。
  // 【返回值】std::string —— 提取出的文本; 解析不到返回空串。
  static std::string parseTranscript(const std::string& response);

 private:
  // 【接口替换点 ①】服务端地址。占位值仅用于让流程可跑通, 换成真实接口即可。
  static const char* endpoint() { return "https://example.com/api/transcribe"; }
};
