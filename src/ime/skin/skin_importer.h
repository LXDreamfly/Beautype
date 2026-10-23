#pragma once

#include <string>
#include <vector>

#include "theme.h"

namespace ime::skin {

class SkinImporter {
 public:
  virtual ~SkinImporter() = default;

  // 该 importer 是否能处理此路径（文件/目录/内置名）。
  virtual bool CanImport(const std::string& path) const = 0;
  // 导入并填充 Theme；失败返回 false（调用方回退 DefaultTheme）。
  virtual bool Import(const std::string& path, Theme* out) const = 0;
};

// 注册表：按注册顺序尝试，直到某个 importer 成功。
void RegisterSkinImporter(const SkinImporter* importer);
// 导入皮肤；无 importer 命中时返回 false。
bool ImportSkin(const std::string& path, Theme* out);

// 内置默认主题 importer（path 为空串或 "default" 时命中）。
const SkinImporter* DefaultImporter();

}  // namespace ime::skin
