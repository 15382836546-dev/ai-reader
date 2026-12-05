#include "Txt.h"

#include <FsHelpers.h>
#include <JpegToBmpConverter.h>
#include <Logging.h>

Txt::Txt(std::string path, std::string cacheBasePath)
    : filepath(std::move(path)), cacheBasePath(std::move(cacheBasePath)) {
  // Generate cache path from file path hash
  const size_t hash = std::hash<std::string>{}(filepath);
  cachePath = this->cacheBasePath + "/txt_" + std::to_string(hash);
}

bool Txt::load() {
  if (loaded) {
    return true;
  }

  if (!Storage.exists(filepath.c_str())) {
    LOG_ERR("TXT", "File does not exist: %s", filepath.c_str());
    return false;
  }

  HalFile file;
  if (!Storage.openFileForRead("TXT", filepath, file)) {
    LOG_ERR("TXT", "Failed to open file: %s", filepath.c_str());
    return false;
  }

  fileSize = file.size();
  file.close();

  loaded = true;
  LOG_DBG("TXT", "Loaded TXT file: %s (%zu bytes)", filepath.c_str(), fileSize);
  return true;
}

std::string Txt::getTitle() const {
  // Extract filename without path and extension
  size_t lastSlash = filepath.find_last_of('/');
  std::string filename = (lastSlash != std::string::npos) ? filepath.substr(lastSlash + 1) : filepath;

  // Remove .txt extension
  if (FsHelpers::hasTxtExtension(filename)) {
    filename.resize(filename.length() - 4);
  }

  return filename;
}

void Txt::setupCacheDir() const {
  if (!Storage.exists(cacheBasePath.c_str())) {
    Storage.mkdir(cacheBasePath.c_str());
  }
  if (!Storage.exists(cachePath.c_str())) {
    Storage.mkdir(cachePath.c_str());
  }
}

std::string Txt::findCoverImage() const {
  // Get the folder containing the txt file
  size_t lastSlash = filepath.find_last_of('/');
  std::string folder = (lastSlash != std::string::npos) ? filepath.substr(0, lastSlash) : "";
  if (folder.empty()) {
    folder = "/";
  }

  // Get the base filename without extension (e.g., "mybook" from "/books/mybook.txt")
  std::string baseName = getTitle();

  // Image extensions to try
  const char* extensions[] = {".bmp", ".jpg", ".jpeg", ".png", ".BMP", ".JPG", ".JPEG", ".PNG"};

  // First priority: look for image with same name as txt file (e.g., mybook.jpg)
  for (const auto& ext : extensions) {
    std::string coverPath = folder + "/" + baseName + ext;
    if (Storage.exists(coverPath.c_str())) {
      LOG_DBG("TXT", "Found matching cover image: %s", coverPath.c_str());
      return coverPath;
    }
  }

  // Fallback: look for cover image files
  const char* coverNames[] = {"cover", "Cover", "COVER"};
  for (const auto& name : coverNames) {
    for (const auto& ext : extensions) {
      std::string coverPath = folder + "/" + std::string(name) + ext;
      if (Storage.exists(coverPath.c_str())) {
        LOG_DBG("TXT", "Found fallback cover image: %s", coverPath.c_str());
        return coverPath;
      }
    }
  }

  return "";
}

std::string Txt::getCoverBmpPath() const { return cachePath + "/cover.bmp"; }

bool Txt::generateCoverBmp() const {
  // Already generated, return true
  if (Storage.exists(getCoverBmpPath().c_str())) {
    return true;
  }

  std::string coverImagePath = findCoverImage();
  if (coverImagePath.empty()) {
    LOG_DBG("TXT", "No cover image found for TXT file");
    return false;
  }

  // Setup cache directory
  setupCacheDir();

  if (FsHelpers::hasBmpExtension(coverImagePath)) {
    // Copy BMP file to cache
    LOG_DBG("TXT", "Copying BMP cover image to cache");
    HalFile src, dst;
    if (!Storage.openFileForRead("TXT", coverImagePath, src)) {
      return false;
    }
    if (!Storage.openFileForWrite("TXT", getCoverBmpPath(), dst)) {
      return false;
    }
    uint8_t buffer[1024];
    while (src.available()) {
      size_t bytesRead = src.read(buffer, sizeof(buffer));
      dst.write(buffer, bytesRead);
    }
    LOG_DBG("TXT", "Copied BMP cover to cache");
    return true;
  } else if (FsHelpers::hasJpgExtension(coverImagePath)) {
    // Convert JPG/JPEG to BMP (same approach as Epub)
    LOG_DBG("TXT", "Generating BMP from JPG cover image");
    HalFile coverJpg, coverBmp;
    if (!Storage.openFileForRead("TXT", coverImagePath, coverJpg)) {
      return false;
    }
    if (!Storage.openFileForWrite("TXT", getCoverBmpPath(), coverBmp)) {
      return false;
    }
    const bool success = JpegToBmpConverter::jpegFileToBmpStream(coverJpg, coverBmp);

    if (!success) {
      LOG_ERR("TXT", "Failed to generate BMP from JPG cover image");
      Storage.remove(getCoverBmpPath().c_str());
    } else {
      LOG_DBG("TXT", "Generated BMP from JPG cover image");
    }
    return success;
  }

  // PNG files are not supported (would need a PNG decoder)
  LOG_ERR("TXT", "Cover image format not supported (only BMP/JPG/JPEG)");
  return false;
}

bool Txt::clearCache() const {
  if (!Storage.exists(cachePath.c_str())) {
    LOG_DBG("TXT", "Cache does not exist, no action needed");
    return true;
  }

  if (!Storage.removeDir(cachePath.c_str())) {
    LOG_ERR("TXT", "Failed to clear cache");
    return false;
  }

  LOG_DBG("TXT", "Cache cleared successfully");
  return true;
}

bool Txt::readContent(uint8_t* buffer, size_t offset, size_t length) const {
  if (!loaded) {
    return false;
  }

  // [2026-10-24] 复用只读句柄: 首次调用现开一次, 之后 seek+read 复用, 避免每个 8KB 分块都
  //   openFileForRead(其内部 SdCardManager::openFileForRead 还先 vol().exists 多开一次) 现开现关
  //   带来的句柄 churn 与瞬时多开。对齐 SdCardFont::overflowFile_ 的 resident-handle 模式。
  //   句柄不手动 close —— Txt 析构时 HalFile::~Impl 会在 StorageLock 下自动关闭 FsFile。
  if (!readHandleOpen_) {
    // 作用: 打开 TXT 只读句柄并 move-assign 进 readHandle_(若此前已开则先析构旧 Impl 关旧 FsFile)。
    //   入参 "TXT"=模块名(仅日志用), filepath=文件路径, readHandle_=输出型引用。返回 true 表示打开成功。
    if (!Storage.openFileForRead("TXT", filepath, readHandle_)) {
      LOG_ERR("TXT", "Failed to open resident read handle: %s", filepath.c_str());
      return false;
    }
    readHandleOpen_ = true;
  }

  // 作用: 把读指针定位到 offset; 失败说明句柄可能已失效(异常关闭), 重开一次再试。
  //   seek() 签名: bool seek(size_t pos), 返回 true=定位成功。
  if (!readHandle_.seek(offset)) {
    LOG_ERR("TXT", "seek failed @offset=%zu, reopening handle", offset);
    // 重开句柄: 成功则保留 readHandleOpen_=true; 失败则置 false 让下次调用重新打开。
    if (!Storage.openFileForRead("TXT", filepath, readHandle_)) {
      readHandleOpen_ = false;
      return false;
    }
    if (!readHandle_.seek(offset)) {
      readHandleOpen_ = false;
      return false;
    }
  }

  // 作用: 从当前位置读最多 length 字节到 buffer; 返回实际字节数(int, 0=EOF, <0=错误)。
  //   注意必须用 int 接返回值: 原代码用 size_t 接, 当 read 返回 -1 时会转成巨大正数误判成功。
  int bytesRead = readHandle_.read(buffer, length);
  // [2026-10-24 拆扇区重试] 判据从 ">0" 收紧为 "==length": 调用方保证 length ≤ fileSize-offset,
  //   健康路径必须整段读满; 短读/-1/0 都算失败。
  if (bytesRead != static_cast<int>(length)) {
    // 读失败: 重开句柄 + 拆 512B 单扇区逐段重试。对齐 2026-10-13 XTC .adr 修复经验 ——
    //   该卡/驱动在部分偏移上多扇区连续读(READ_MULTIPLE_BLOCK 长串)会确定性失败, 而单扇区读
    //   稳定。先整读(健康区间零额外开销), 失败才拆扇区: 既保性能又绕坏区。
    LOG_ERR("TXT", "read returned %d/%zu @offset=%zu, reopening + piecewise retry",
            bytesRead, length, offset);
    if (!Storage.openFileForRead("TXT", filepath, readHandle_)) {
      readHandleOpen_ = false;
      return false;
    }
    if (!readHandle_.seek(offset)) {
      readHandleOpen_ = false;
      return false;
    }
    size_t done = 0;
    while (done < length) {
      const size_t piece = (length - done >= 512) ? 512 : (length - done);
      // 作用: 从当前位置读最多 piece 字节; 返回实际字节数, != piece 即本扇区失败。
      const int n = readHandle_.read(buffer + done, piece);
      if (n != static_cast<int>(piece)) {
        LOG_ERR("TXT", "piecewise read failed @offset=%zu+%zu (%d/%zu)", offset, done, n, piece);
        return false;
      }
      done += piece;
    }
    bytesRead = static_cast<int>(length);
  }
  return bytesRead > 0;
}
