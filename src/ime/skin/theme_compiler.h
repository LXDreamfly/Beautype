#pragma once

#include <string>

namespace ime::skin {

class ThemeCompiler {
 public:
  virtual ~ThemeCompiler() = default;

  // 把 png_skin_dir（切图 + skin.yaml 参数清单）编译为 out_yaml_path（theme.yaml）。
  // 返回 false = 资源缺失 / 参数非法（调用方回退 DefaultTheme）。
  virtual bool Compile(const std::string& png_skin_dir, const std::string& out_yaml_path) = 0;
};

// 一期实现：PNG 皮肤包 = skin.yaml（与 theme.yaml 同 schema）+ 切图 → theme.yaml。
// 资源（mode 引用的角色/输入框图）缺失时不产出，保证 theme.yaml 永远指向存在的图。
class PngThemeCompiler final : public ThemeCompiler {
 public:
  bool Compile(const std::string& png_skin_dir, const std::string& out_yaml_path) override;
};

}  // namespace ime::skin
