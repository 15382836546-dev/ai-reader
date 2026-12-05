#pragma once

// 文本编码探测与转码。
//
// 背景: 阅读器全线假定输入是 UTF-8(TxtReaderActivity 的断行、Utf8 工具都是如此),
// 但简体中文 TXT 绝大多数是 GBK/GB2312、日文 TXT 常见于 Shift-JIS —— 这些文件
// 打开就是乱码, 与字体无关。本模块在"文件字节 -> 排版层"之间补上这一层:
// 先探测编码, 再把内容解码成 UTF-8, 后续逻辑完全不用改。
//
// 本文件引入的头文件及其提供的【宏 / 类型 / 函数】:
//   <cstdint>  → uint8_t / uint16_t / uint32_t(段表元素与长度计数)
//   <cstddef>  → size_t(缓冲区长度)
//   <string>   → std::string(转码输出容器, 项目已用且 -fno-exceptions 下可用)
//   <vector>   → std::vector<uint16_t>, 可选输出的字节映射表

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace encoding {

// 支持的文本编码。Unknown 表示探测失败, 调用方应回退成按 UTF-8 处理。
enum class Type : uint8_t {
  Unknown = 0,
  Utf8,      // 含纯 ASCII(ASCII 是 UTF-8 的子集, 无需单独枚举)
  Utf16Le,   // 带 BOM 的 UTF-16 小端
  Utf16Be,   // 带 BOM 的 UTF-16 大端
  Gbk,       // GBK / GB2312, 简体中文 TXT 的事实标准
  ShiftJis,  // Shift-JIS, 日文 TXT 常见(Windows 记事本默认)
};

// 段表(由 scripts/gen_encoding_tables.py 生成, 定义在 EncodingTables.cpp)。
// 每条是 3 个 uint16: [first, last, uniStart], 扁平存放以避开结构体对齐差异。
//   first/last   : 双字节内码区间的闭区间(首字节 << 8 | 次字节)
//   uniStart     : first 对应的 Unicode 码位
// 段内保证内码与 Unicode 同步递增, 故命中后 uni = uniStart + (code - first)。
extern const uint16_t kGbkRuns[];
extern const uint32_t kGbkRunsCount;
extern const uint16_t kSjisRuns[];
extern const uint32_t kSjisRunsCount;

// 【作用】判断一段字节是否以 BOM 开头, 并返回 BOM 自身的长度; 解码时要把这段跳掉。
// 【入参】data: 待查缓冲区; len: 缓冲区长度(小于 3 也不会越界)。
// 【返回值】BOM 字节数(0 / 2 / 3)。Type 需要时配合 detect() 使用。
size_t bomLength(const uint8_t* data, size_t len);

// 【作用】探测文本编码。先认 BOM, 再尝试严格 UTF-8 校验, 最后在 GBK 与 Shift-JIS
//        之间按"有效多字节序列占比"打分取高者。
// 【入参】data: 采样缓冲区(建议取文件开头 32KB, 不必整本); len: 缓冲区长度。
// 【返回值】Type。无法判定时返回 Unknown —— 调用方应按 Utf8 继续, 保持旧行为。
Type detect(const uint8_t* data, size_t len);

// 【作用】把 src 按指定编码解码, 以 UTF-8 追加进 out(不清空 out, 便于流式拼接)。
//        Utf8 输入原样追加; [2026-10-26 v8] 无法映射的字节【跳过不产出】(旧行为是写
//        U+FFFD 替换符), 好字符照常解码, 不中断整个文件。
//        [2026-10-26 v8] byteMap/skippedBytes 均带默认值 nullptr —— 4/5/6 参调用形式
//        都命中本唯一声明; 勿再另加无默认参的重载(会与默认参数产生二义性,
//        "call of overloaded ... is ambiguous")。
// 【入参】src: 源字节; len: 长度; enc: 源编码; out: 输出(追加);
//         byteMap: 可为 nullptr; 非 null 时清空并填充"输出字节 -> 源字节"对照表,
//                  长度恒为 out 增量 + 1, 最后一项是源长度(哨兵), 供排版层换算文件偏移。
//                  例: GBK 的"中"(D6 D0) 解成 3 字节 UTF-8, 则这 3 个字节在表里都记源偏移 0;
//         skippedBytes: 可为 nullptr 的输出型计数器, 回传"无法映射而跳过"的源字节数
//                  (坏字节率判据; 仅 Gbk/ShiftJis 路径会计数, Utf8/Utf16 恒为 0)。
// 【返回值】true 表示处理完成(个别坏字节不代表失败); false 表示参数非法。
bool decodeToUtf8(const uint8_t* src, size_t len, Type enc, std::string& out,
                  std::vector<uint16_t>* byteMap = nullptr, size_t* skippedBytes = nullptr);

// 【作用】detect() + decodeToUtf8() 的便捷组合, 并顺带跳过 BOM。
// 【入参】src/len: 源字节; out: 输出(追加); detected: 可为 nullptr, 回传探测结果。
// 【返回值】同 decodeToUtf8()。
bool transcodeToUtf8(const uint8_t* src, size_t len, std::string& out, Type* detected = nullptr);

// 【作用】把编码类型转成可读名字, 仅用于日志。
// 【入参】type: 编码类型。
// 【返回值】静态字符串常量, 不会返回 nullptr。
const char* typeName(Type type);

}  // namespace encoding
