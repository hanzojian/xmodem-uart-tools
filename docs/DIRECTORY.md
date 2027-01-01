# 目录说明与整理约定

本文记录工程目录的用途、哪些内容可以再生成、哪些必须保留，以及 2027-01-01 的目录整理结果。

## 1. 当前目录结构

```text
xmodem-uart-tools-cpp/
├─ assets/
│  ├─ app.ico
│  ├─ fonts/                 # Hack、文渊宋体与许可证
│  └─ icons/                 # 界面图标（含 easycom/ 子目录）
├─ docs/
│  ├─ ARCHITECTURE.md        # 架构、线程模型、模块清单、持久化
│  ├─ BUILD_TEST_RELEASE.md  # 构建、测试、打包发布
│  └─ DIRECTORY.md           # 本文件
├─ examples/
│  └─ wifi_sta_ap_stress.py  # 示例脚本（占位凭据）
├─ logs/                     # [本地，gitignored] 历史测试日志归档
│  ├─ release-auto-gen/
│  │  └─ <原 release 解压目录名>/auto-gen/
│  ├─ clean-backup-<时间>/   # clean.ps1 -KeepRuntimeData 归档的 auto-gen（按需）
│  └─ dist-auto-gen/auto-gen/
├─ release/                  # [本地，gitignored] 发行物
│  ├─ uart-tool-cpp-v0.2.21.zip ... uart-tool-cpp-v0.2.34.zip
│  ├─ uart-tool-cpp-v0.2.22-preview.png
│  └─ uart-tool-cpp-v0.2.34/ # 最新可运行目录（含本次测试 auto-gen/）
├─ skills/                   # 可移植 Agent Skills
│  ├─ README.md
│  ├─ boot-mode/SKILL.md
│  ├─ aic-xmodem-burn/SKILL.md
│  └─ aic-flash-export/SKILL.md
├─ src/                      # 产品源码与资源清单
├─ tests/                    # 自动化测试
├─ CMakeLists.txt
├─ build.ps1 / release.ps1 / run.ps1 / run.bat
├─ clean.ps1 / clean.bat     # 清理 build*/dist 与运行数据（不触碰 release/logs）
├─ README.md / RELEASE_CHECKLIST.md / UI_ASSET_NOTICES.md / LICENSE
└─ .gitignore
```

## 2. 源码与生成物边界

| 类别 | 内容 | 是否可再生成 | 是否应提交 |
| --- | --- | --- | --- |
| 源码 | `src/`、`tests/`、`assets/`、`examples/`、`docs/`、`skills/` | 否（唯一副本） | 是 |
| 构建脚本与工程文件 | `CMakeLists.txt`、`build.ps1`、`release.ps1`、`run.ps1`、`run.bat`、`LICENSE`、`README.md` 等 | 否 | 是 |
| 构建目录 | `build/` 或 `-BuildDirectory` 指定目录 | 是 | 否 |
| 部署目录 | `dist/` | 是 | 否 |
| 发行物 | `release/` 下的 ZIP 与运行目录 | 从源码重新打包 | 否（只通过 GitHub Release 发布） |
| 用户数据 | `<exe目录>/auto-gen/`（配置、历史、日志、诊断） | 否（用户数据） | 否 |
| 归档日志 | `logs/` | 否（历史测试证据） | 否（可能含串口设备信息） |

## 3. 2027-01-01 整理记录

整理前 `release/` 约 2.85 GB，其中 v0.2.23 解压目录约 1.43 GB（含约 1.36 GB 串口自动日志），v0.2.26 解压目录含约 22 MB 实机日志；根目录还留有旧的 `build/` 与 `dist/`。

整理动作：

1. **保留全部发行 ZIP**（当时为 v0.2.21 至 v0.2.33 共 13 个；后续新增 v0.2.34，共 14 个）及 `uart-tool-cpp-v0.2.22-preview.png`。
2. **保留最新 `release/uart-tool-cpp-v0.2.33/`** 作为当时的可直接运行版本（其 `auto-gen/` 含本次上机后的历史/配置）；当前最新为 `release/uart-tool-cpp-v0.2.34/`。
3. 删除其余旧解压目录（v0.2.21–v0.2.32 与旧的 `uart-tool-cpp-easycom-icon-preview`）；它们均可从对应 ZIP 完整还原。
4. 删除前把每个旧解压目录中的 `auto-gen/` 原样移到 `logs/release-auto-gen/<原目录名>/auto-gen/`；`dist/auto-gen` 移到 `logs/dist-auto-gen/auto-gen/`。**没有删除任何日志或配置。**
5. 删除可再生成的旧 `build/`（约 13.6 MB）与 `dist/`（约 92 MB）；删除空的 `third_party_licenses/`（无文件、无脚本引用）。
6. `.gitignore` 增加 `/logs/`，避免历史日志被误提交。
7. 新增 `docs/` 与 `skills/`。

### 归档日志位置速查

| 原目录 | 现位置 | 主要内容 |
| --- | --- | --- |
| `release/uart-tool-cpp-v0.2.23/auto-gen` | `logs/release-auto-gen/uart-tool-cpp-v0.2.23/auto-gen` | 约 1.36 GB 历史串口日志（COM4/20/23/25 等） |
| `release/uart-tool-cpp-v0.2.26/auto-gen` | `logs/release-auto-gen/uart-tool-cpp-v0.2.26/auto-gen` | 含 COM32 手动导出测试日志（约 22 MB） |
| 其他旧版本 `auto-gen` | `logs/release-auto-gen/<原目录名>/auto-gen` | 少量配置/历史 JSON |
| `dist/auto-gen` | `logs/dist-auto-gen/auto-gen` | 旧部署目录配置 |

> 这些日志可能包含串口设备输出、Wi-Fi/AT 信息或本地路径，只用于本地追溯，不要提交或放到公开位置；旧日志中的行拆分为早期版本缺陷，不应作为 Flash 导出数据源。

整理后占用（约）：

- `release/`：整理后约 506 MB（当时 13 个 ZIP 约 431 MB + v0.2.33 运行目录约 75 MB）；v0.2.34 打包后约 587 MB（14 个 ZIP 约 465 MB + v0.2.33/v0.2.34 运行目录约 151 MB）
- `logs/`：1.38 GB（历史日志原样保留）
- 根目录代码与文档：约 17 MB（主要是 `assets/` 字体）

## 4. 重新生成与常用路径

```powershell
# 重新生成 build/ 与 dist/（保留 dist/auto-gen）
.\run.ps1 -Mode Deploy

# 只编译到独立目录（不碰 dist）
.\build.ps1 -BuildDirectory "$env:TEMP\uart-build-check"

# 生成新版本发行包（先更新 CMakeLists 与 app.rc 版本号）
.\release.ps1 -BuildDirectory "$env:TEMP\uart-package-build-<随机>"
```

`build.ps1` 默认找不到 `ninja`/`cmake` 时会报错；需先把 Qt 与 MinGW 的 `bin` 目录加入 `PATH`，或按 [BUILD_TEST_RELEASE.md](BUILD_TEST_RELEASE.md) 用 `run.ps1` 自动选择工具链。

## 5. 不要移动/删除的内容

- `assets/fonts/*`、`assets/icons/*`：被 `src/*.qrc` 以相对路径引用，移动会破坏资源编译。
- `src/app.rc` 与 `src/app.manifest`：CMake 显式把 `assets/app.ico` 与清单设为依赖。
- `examples/wifi_sta_ap_stress.py`：`release.ps1` 会校验其中 4 个占位凭据后打入安装包。
- `logs/` 下的归档：虽不参与构建，但属于历史测试证据，移动前需确认归档策略。

## 6. 什么时候可以清理什么

- `build/`、`dist/`：随时代替，可随时删除后重新生成；删除 `dist/` 会丢失其中 `auto-gen/` 配置，先确认不需要或已备份。
- `release/` 旧 ZIP：确认对应版本不再需要追溯后可删除；不要删除当前版本与最近一个可用版本。
- `logs/`：确认日志不再需要后，可只保留与当前设备/固件有关的版本；公开前务必整体排除。
- `auto-gen/`：用户配置与历史，升级/换目录前备份；不要从源码 ZIP 或发行包中提交。

## 7. clean.ps1 使用约定

```powershell
.\clean.ps1 -DryRun                 # 只打印将删除/保留的内容
.\clean.ps1                         # 删除 build*/、dist/ 与项目根 auto-gen/
.\clean.ps1 -KeepRuntimeData        # 删除前把 build*/dist 中的 auto-gen 归档到 logs/clean-backup-<时间>/
```

`clean.ps1` 只处理项目根下的 `build`、`build-*`、`dist` 与根 `auto-gen`，**不会**删除 `release/`（发行 ZIP/最新运行目录）或 `logs/` 中已有的历史归档。
