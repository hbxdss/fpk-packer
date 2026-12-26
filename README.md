# FpkPacker — 飞牛 fnpack 图形化打包外壳

Windows 本地 GUI 工具（C++17 + Qt 6 Widgets），是官方 `fnpack.exe` 的图形化外壳：所有打包、压缩、签名动作都通过 `QProcess` 调用官方 `fnpack.exe` 完成，本程序自身不实现 FPK 二进制处理逻辑，也不联网（仅“自动下载 fnpack”功能需要网络）。

## 截图 / 界面

- 卡片式布局：fnpack 程序选择、签名模式、Manifest 编辑、图标工具、结构预检、日志面板。
- 深色终端风格日志，等宽字体。

## 功能

| 需求 | 实现位置 |
| --- | --- |
| 项目选择 + 拖拽打开 | `MainWindow::openProject` / `dragEnterEvent` / `dropEvent` |
| 结构校验（cmd 9 脚本红黄分级） | `MainWindow::checkStructure` |
| 图标生成与校验（ICON.PNG / ICON_256.PNG） | `IconProcessor::generate` |
| manifest 纯文本编辑、未知字段保留 | `ManifestEditor::load` / `save` |
| config JSON 合法性校验 | `MainWindow::checkConfigJson` |
| 调试 / 签名模式、证书导入 | `MainWindow` 签名面板 |
| fnpack 探测、版本解析、1.3.3 拦截 | `FnpackManager::probeVersion` |
| 自动下载 fnpack（1.2.3 / 1.3.4） | `FnpackManager::downloadVersion` |
| 一键预检、产物真实性校验 | `MainWindow::runPrecheck` / `FnpackManager::findProduct` |
| 取消打包、忙碌锁定、Job Object 防残留子进程 | `MainWindow::setBusy` / `FnpackManager::cancelBuild` |
| GBK 输出解码 | `FnpackManager::drainOutput` |
| 产物完整性三态校验（Valid / Missing / Mismatch） | `MainWindow::checkProductMarker` + `fpkHasManifest`（gzip 流式探测） |

## 快速开始

1. 下载 Release 里的 `FpkPacker-win64.zip`，解压后双击 `FpkPacker.exe`（已附带 Qt 运行库，免装 Qt）。
2. 在“fnpack 程序”里指定 `fnpack.exe`；找不到时点“自动下载”（默认 1.2.3）。
3. 点“选择项目目录”，或直接把 FPK 项目文件夹拖进窗口。
4. 到“Manifest 编辑”改字段、到“图标工具”生成图标。
5. 点“预检”看红/黄提示，再点“打包”。调试模式产出 `--nosign` 包。
6. 打包成功后点“打开所在文件夹”取产物。

命令行可选传入项目目录：`FpkPacker.exe "D:\path\to\project"`。

## 自行编译

环境：Qt 6.7.2（msvc2019_64）、VS2022 BuildTools（含 Ninja）、CMake ≥ 3.20。

```bat
scripts\build.bat
scripts\deploy.bat
scripts\run.bat
```

或手动：

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=C:\Qt\6.7.2\msvc2019_64
cmake --build build
```

## 自检

```bat
scripts\build_tests.bat
```

offscreen 平台运行，用模拟 `fnpack.exe` 的测试替身验证外壳判定，不产生真实 FPK 包。当前结果：**149 项全部通过**。

另设真实产物回归：设环境变量 `FPK_REAL_SAMPLE` 指向真实 fnpack 打出的 `.fpk` 再运行自检，额外校验真实样包为 gzip 容器且不误报（实测 149 + 3 = 152 项全部通过）。

## 已知边界

- 不生成 FPK 内容，打包结果完全取决于官方 `fnpack.exe`。
- 不做上传发布、不实现签名算法、不做 Web UI、不做 `fnpack create` 模板生成、不支持非 Windows 平台。
- 自动下载地址按官方规律拼接；若官方改地址或版本下架，下载会失败并给出错误信息。
- 签名上架链路（导入证书 → `--key/--cert` 打包）未端到端实测，仅通过参数与按钮状态的自检验证。

## 许可

本项目为个人工具，MIT License。
