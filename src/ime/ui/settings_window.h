#pragma once

#include <functional>
#include <string>

#include <windows.h>

#include "skin/theme.h"

namespace ime {
namespace ui {

bool RunSettingsDialog(HWND owner, const std::string& config_dir,
                       std::function<void(const ime::skin::Theme&)> on_apply);

}  // namespace ui
}  // namespace ime
