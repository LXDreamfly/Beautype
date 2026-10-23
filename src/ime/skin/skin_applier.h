#pragma once

#include <string>

#include "theme.h"

namespace ime::skin {

class SkinApplier {
 public:
  virtual ~SkinApplier() = default;

  // 应用主题：把主题来源（名称/路径）写入 config_dir 下的 beautify.yaml，
  // 返回写入是否成功。theme 本身已由调用方通过 ImportSkin 得到。
  virtual bool Apply(const Theme& theme, const std::string& config_dir) = 0;
};

bool ApplyThemeToConfig(const Theme& theme, const std::string& config_dir);

}  // namespace ime::skin
