#pragma once
#include "activities/Activity.h"

#include <string>
#include <vector>

// 【文件作用】
//   息屏图片选择器(Sleep Image Picker)。从 Settings 的"Set Sleep Image"入口进入,
//   递归扫描 sdcard 上所有图片(.bmp/.png/.jpg),以"左侧文件列表 + 右侧预览"的方式展示,
//   默认高亮当前息屏图片(SETTINGS.sleepImagePath),没有则高亮第一张。
//   用户移动选择并按下 Confirm 后,把所选图片转换/拷贝为 /.crosspoint/sleep_wallpaper.bmp
//   (SleepActivity 实际渲染的壁纸文件),并把来源路径记入 SETTINGS.sleepImagePath、
//   把息屏模式切到 CUSTOM,随后即可在下次进入休眠时显示该图。
//
// 【本文件引入的头文件及其提供的【宏 / 类型 / 函数】】
//   "activities/Activity.h" → Activity 基类(onEnter/loop/render/finish/requestUpdate 等)。
class SleepImagePickerActivity final : public Activity {
 public:
  explicit SleepImagePickerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("SleepImagePicker", renderer, mappedInput) {}
  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  // 【作用】递归扫描 sdcard,收集所有图片完整路径到 images_。
  // 【入参】无。
  // 【返回值】无。
  void scanImages();
  // 【作用】为当前选中项解码/准备预览用 BMP(previewPath_),供 render 绘制。
  // 【入参】无。
  // 【返回值】无。
  void decodePreviewForSelection();
  // 【作用】把当前选中图片落盘为 /.crosspoint/sleep_wallpaper.bmp,并更新设置。
  // 【入参】无。
  // 【返回值】无。
  void setWallpaper();

  std::vector<std::string> images_;  // sdcard 上所有图片的完整路径
  int selected_ = 0;                 // 当前高亮项索引
  int scrollOffset_ = 0;             // 列表滚动偏移(项多于一屏时)

  bool busy_ = false;                // 转换/拷贝进行中(占位,实际同步完成)
  bool done_ = false;                // 已成功设置壁纸,展示成功弹窗

  // 预览缓存: BMP 来源直接指向原文件; PNG/JPG 则先转换到临时 BMP 再预览。
  std::string previewPath_;          // render 时实际打开绘制的 BMP 路径
  bool previewValid_ = false;        // previewPath_ 是否为可解析 BMP
  static constexpr const char* kPreviewBmp = "/.aireader/_sleep_prev.bmp";
  static constexpr const char* kWallpaperBmp = "/.aireader/sleep_wallpaper.bmp";
};
