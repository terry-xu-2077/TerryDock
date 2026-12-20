## 项目默认构建规则

- 编译 TerryDock 时，默认从项目根目录通过 PowerShell 7 运行 `& .\build.bat --no-pause`，由脚本负责停止旧实例、编译并重新启动 LightDock。用户已明确授权运行该批处理脚本。
- 仅在用户明确要求只编译、无需启停程序时，使用 `& .\build.bat --build-only --no-pause`。
- 构建失败时先检查 `build_mingw\build-output.log`，修复后重跑脚本。不要绕过脚本直接调用 CMake、Make 或链接器，也不要另起文件名规避程序占用。
