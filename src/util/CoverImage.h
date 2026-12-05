#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// 云端书籍封面图工具。
// 把 getBookDetail 返回的 cover_url（gutenberg 多为 .jpg，也可能 .png）解码成 e-ink 可用的
// 1bpp MSB-first 位图（bit==0 = 墨/黑，bit==1 = 白），可选逆时针旋转 90° 与色彩反转。
// 解码用工程已含的 JPEGDEC / PNGdec 库（platformio.ini 的 lib_deps）。
//
// 封面落盘约定：<bookDir>/cover.png（保存【原始字节】，加载时按 magic bytes 嗅探真实格式，
// 因此即便源是 jpg 也以 cover.png 命名也能正确解码）。
namespace CoverImage {

// 把内存中的图片字节解码为 1bpp 位图。
//   data/len   — 图片原始字节（JPEG 或 PNG，按 magic 嗅探）。
//   outW/outH  — 期望的【最终显示】尺寸（旋转前盒子）。内部按源图比例缩放贴合到该盒子
//               （letterbox 留白），再阈值成 1bpp；若 rotate90CCW，则先按 (outH,outW) 盒子
//               解码、旋转后输出尺寸变为 (outW,outH)。
//   rotate90CCW— 是否逆时针旋转 90°（PhonePush 列表项左侧封面用）。
//   invert     — 是否色彩反转（黑白互换）。
//   outBmp     — 输出 1bpp MSB-first 位图（bit==0=墨）。
//   outWout/outHout — 输出实际宽高（旋转后二者可能互换）。
// 返回 true 表示成功解出至少一帧。
//
// 【Route A 直写模式】directPlot 非空时, 解码回调把每个 1bpp 像素直接交给调用方提供的目标
//   (典型为电子墨水帧缓冲, 经 GfxRenderer::drawPixel 写入), 从而彻底免去 tmp(贴合盒 1bpp)与
//   outBmp(旋转/反转后产出)两个全帧分配 —— 运行时 largest≈30KB 也能解全屏 JPEG(仅需 ~17.5KB
//   解码器对象, 不再需要 52KB tmp + 52KB outBmp)。directPlot 坐标 (ox,oy) 为【输出图内坐标】
//   (左上角 0,0), ink=true 表示墨/黑; 调用方负责居中偏移(如 + (screenW-outW)/2)。
//   直写模式下 outBmp 不再被填充(调用方可传空 vector); 该参数仅保留以兼容旧调用。
//   directPlot 为空(默认)时走原 tmp+outBmp 路径, 行为与改动前完全一致。
bool decodeTo1bpp(const uint8_t* data, size_t len, int outW, int outH, bool rotate90CCW, bool invert,
                  std::vector<uint8_t>& outBmp, int& outWout, int& outHout,
                  std::function<void(int, int, bool)> directPlot = {},
                  const uint8_t* gammaLut = nullptr,
                  bool halftoneDither = false,
                  bool coverFit = false);

// 从 SD 文件【流式】解码（参数语义同 decodeTo1bpp）。与 decodeTo1bpp 区别：不把整文件读进 RAM，
// 而是用解码库的文件型 open + 自定义 read/seek 回调从 SD 逐块读取，省下整文件缓冲(~数 KB)。
// 这在无 PSRAM(~320KB DRAM) 上很关键：PNG 解码器对象固定约 47KB，下载线程退出、16KB 栈释放后
// 空闲堆约 57KB，若再被整文件缓冲占掉数 KB，new PNG() 会因堆不足而 -fno-exceptions 下 reboot。
// 故"下载后显示封面"应走本函数，且由独立解码线程在堆较充裕时调用。找不到/解码失败返回 false。
// 参数语义同 decodeTo1bpp；directPlot 见 decodeTo1bpp 说明（直写帧缓冲模式）。
// halftoneDither: [2026-09-16] 照片专用印刷式聚集网点抖动（墨量聚成实心点团, 亮区干净、暗部
//                 实黑, 1bpp 上最接近真灰阶设备的观感）。默认 false = FS/Bayer 原路径（封面/壁纸）。
bool decodeTo1bppFromFile(const std::string& path, int outW, int outH, bool rotate90CCW, bool invert,
                          std::vector<uint8_t>& outBmp, int& outWout, int& outHout,
                          std::function<void(int, int, bool)> directPlot = {},
                          const uint8_t* gammaLut = nullptr,
                          bool halftoneDither = false,
                          bool coverFit = false);
// coverFit: [2026-09-20] 满屏裁剪模式。true = 取 max 缩放比铺满输出盒并居中裁掉超界部分
// (contain 的反向: 不留白边、不拉伸变形)。默认 false = 原留白行为(封面缩略图/壁纸不受影响)。

// 从 SD 的 <bookDir>/cover.png 加载并解码（参数语义同 decodeTo1bpp）。找不到/解码失败返回 false。
bool loadFromSd(const std::string& bookDir, int outW, int outH, bool rotate90CCW, bool invert,
                std::vector<uint8_t>& outBmp, int& outWout, int& outHout);

// 返回最近一次 JPEG 解码失败的错误码（JPEGDEC::getLastError 枚举值）。仅在 decodeTo1bpp* 返回
// false 时读取才有意义，用于上层（如休眠壁纸）透传根因：0=SUCCESS / 1=INVALID_PARAMETER /
// 2=DECODE_ERROR / 3=UNSUPPORTED_FEATURE（渐进式·CMYK·算术编码等 JPEGDEC 不支持）/
// 4=INVALID_FILE / 5=ERROR_MEMORY（堆不足）。
int getLastJpegError();

// 把 getLastJpegError() 的码转成可读字符串（如 "UNSUPPORTED_FEATURE"），用于日志诊断。
const char* jpegErrorString(int code);

// 返回最近一次 PNG 解码失败的错误码（PNGdec::getLastError 枚举值，见 PNGdec.h）。仅在
// decodeTo1bpp* 返回 false 时读取才有意义，用于上层（如图片查看器）透传根因，避免笼统报
// "Unsupported or corrupt image" 而无法区分【堆不足】与【文件损坏 / 格式不支持】。
// 0=SUCCESS / 1=INVALID_PARAMETER / 2=DECODE_ERROR / 3=MEM_ERROR（堆不足：解码器对象 new 失败）/
// 4=NO_BUFFER / 5=UNSUPPORTED_FEATURE（隔行或位深>8）/ 6=INVALID_FILE / 7=TOO_BIG / 8=QUIT_EARLY。
int getLastPngError();

// 把 getLastPngError() 的码转成可读字符串（如 "MEM_ERROR"），用于日志诊断与用户可见提示。
const char* pngErrorString(int code);

// 最近一次 PNG 失败是否为【堆不足】（PNG_MEM_ERROR）。上层据此决定能否走低堆降级路径：
// 只有堆不足才值得换用 PngToBmpConverter 流式管线重试；文件损坏 / 格式不支持重试无意义。
bool lastPngErrorIsOutOfMemory();

// [2026-09-20 v4] 图片查看器照片解码专用色调映射 LUT（256 字节，运行时零浮点）。
//   色阶裁剪 + 提亮 gamma：in<=40 裁纯黑、in>=200 裁纯白、中间拉伸 + gamma 0.85(提亮中间调)。
//   v3(<=50/>=200/gamma1.15) 实机反馈整体偏暗、FS 落墨密度过高产生大量黑点 —— v4 降低黑点、
//   gamma 反转为提亮, 对齐参考机观感。表首次使用时构建一次（静态生命周期），进程内复用。
//   仅 ImageViewer 照片解码路径传入此表；封面缩略图 / 休眠壁纸等保持原样（传 nullptr = 恒等）。
const uint8_t* getPhotoToneLut();

}  // namespace CoverImage
