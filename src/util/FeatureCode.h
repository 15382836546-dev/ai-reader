#pragma once

// ============================================================
// 本文件引入的头文件及其提供的【宏 / 类型 / 函数】
//   <string>  —— std::string: 特征码以 8 位 hex 字符串形式返回
// ============================================================

#include <string>

namespace FeatureCode {

// 【作用】计算文件的"内容特征码", 用作一本书的唯一身份标识(epub / txt / pdf / xtc 通用)。
//   取法: 读取文件前 1KB 采样 + 文件总大小, 经硬件 CRC32(esp_rom_crc32_le) 得到 8 位 hex 字符串。
//   特性: ① 不依赖文件名/路径(改名、移动不影响); ② 同内容必同码, 不同内容极高概率不同码;
//         ③ 读 1KB + 硬件 CRC 亚毫秒级, 满足"不能耗时"。
//   用途: 替代旧逻辑中依赖父文件夹名 / bookId_<id> 标记的 book_id, 作为上报阅读进度的书籍唯一键。
//   (注意: PhonePush 删除云端记录仍走 bookId_<id> 标记文件, 见 PhonePushActivity, 本函数不介入。)
// 【入参】path —— 书籍文件全路径(epub / txt / pdf / xtc 等真实文件, 非目录)。
// 【返回值】std::string —— 8 位小写 hex(形如 "a1b2c3d4"); 文件不存在 / 打开失败 / 读不到字节时返回空串(调用方应据此跳过上报)。
std::string computeFileFeatureCode(const std::string& path);

}  // namespace FeatureCode
