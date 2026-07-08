# 版本管理指南

## 📌 快速开始

每次修改代码后，需要执行以下步骤来更新版本信息并打包 exe：

### 步骤 1: 修改版本号

编辑 `code/fcm362k_download_tool.py`，找到第 36 行：

```python
TOOL_VERSION = "2.0.1"  # 修改这里的版本号
```

**版本号规则:**
- `X.Y.Z` 格式，其中：
  - **X (主版本)**: 架构改变、完全重写 (如 Tkinter → PySide6) → 改 X
  - **Y (次版本)**: 新增主要功能、重大修复 (如烧录恢复、搜索功能) → 改 Y
  - **Z (修订版本)**: 小修复、UI 调整、性能优化 → 改 Z

### 步骤 2: 记录修改到 CHANGELIST.md

在 CHANGELIST.md 文件顶部添加新版本段落：

```markdown
## vX.Y.Z (YYYY-MM-DD)

### 🎯 新增功能
- 功能描述

### 🔧 代码改动
| 文件 | 改动 |
|------|------|
| 文件路径 | 具体改动说明 |

### 📦 构建输出
- **exe 文件大小**: XX.X MB (XXXXXXXXX bytes)
- **构建时间**: YYYY-MM-DD HH:MM:SS
- **测试状态**: ✅ 无编译错误，功能测试通过

### 📝 说明
- 其他需要说明的事项
```

### 步骤 3: 打包 exe

在项目根目录执行：

```powershell
.\build_exe.bat
```

打包完成后，输出文件位置：`dist\FCM362K_Download_Tool.exe`

**查看输出文件大小：**

```powershell
dir dist\FCM362K_Download_Tool.exe
```

### 步骤 4: 提交版本控制

```bash
# 查看修改
git status

# 添加修改
git add code/fcm362k_download_tool.py CHANGELIST.md

# 提交版本
git commit -m "v2.0.2: 添加新功能说明"

# 创建版本标签（可选）
git tag -a v2.0.2 -m "Release version 2.0.2"
```

---

## 📊 版本变更示例

### 示例 1: 小修复 (修订版本)

```
当前版本: v2.0.1
修改内容: 修复搜索高亮在特殊字符上的显示问题
新版本: v2.0.2  (只改 Z)
```

**修改代码:**
```python
TOOL_VERSION = "2.0.2"  # 从 2.0.1 → 2.0.2
```

### 示例 2: 新功能 (次版本)

```
当前版本: v2.0.2
修改内容: 添加日志导出功能（新功能，影响较大）
新版本: v2.1.0  (改 Y，Z 归零)
```

**修改代码:**
```python
TOOL_VERSION = "2.1.0"  # 从 2.0.2 → 2.1.0
```

### 示例 3: 架构改变 (主版本)

```
当前版本: v2.1.3
修改内容: 从 PySide6 改为 PyQt5（架构改变）
新版本: v3.0.0  (改 X，Y/Z 归零)
```

**修改代码:**
```python
TOOL_VERSION = "3.0.0"  # 从 2.1.3 → 3.0.0
```

---

## 🔄 如何回退修改

### 方法 1: 回退到特定版本

查看历史版本：
```bash
git log --oneline
```

回退到某个版本：
```bash
git checkout v2.0.0
```

或者回退到某个 commit：
```bash
git checkout abc1234def
```

### 方法 2: 创建新分支回退

```bash
# 从特定版本创建新分支
git checkout -b bugfix v2.0.0

# 进行修改
# ...

# 切换回主分支
git checkout main
```

### 方法 3: 撤销最后一次提交

```bash
# 保留修改，撤销 commit
git reset --soft HEAD~1

# 完全撤销（谨慎使用）
git reset --hard HEAD~1
```

---

## 📋 CHANGELIST.md 条目模板

复制下面的模板到 CHANGELIST.md 顶部：

```markdown
## vX.Y.Z (YYYY-MM-DD)

### 🎯 新增功能
- 功能 1
- 功能 2

### 🔧 代码改动
| 文件 | 改动 |
|------|------|
| `code/fcm362k_download_tool.py` | 说明改动 |
| `build_exe.bat` | 说明改动（可选） |

### 📦 构建输出
- **exe 文件大小**: XX.X MB (XXXXXXXXX bytes)
- **构建时间**: YYYY-MM-DD HH:MM:SS
- **测试状态**: ✅ 测试说明

### ⚠️ 注意事项
- 如有兼容性问题需要说明

---
```

---

## ✅ 检查清单

在提交新版本前，请检查：

- [ ] 修改了 `code/fcm362k_download_tool.py` 中的 `TOOL_VERSION`
- [ ] 在 CHANGELIST.md 中添加了新版本记录
- [ ] 运行了 `.\build_exe.bat` 并成功生成 exe
- [ ] 通过 `dir dist\FCM362K_Download_Tool.exe` 验证了输出文件
- [ ] 使用 `get_errors` 检查了代码中的错误
- [ ] 在 CHANGELIST.md 中记录了 exe 文件大小和构建时间
- [ ] 执行了 `git commit` 并使用版本号作为消息
- [ ] （可选）创建了 `git tag` 标签

---

## 📞 常见问题

### Q: 打包 exe 时出错怎么办？

A: 
1. 检查是否有进程仍在运行 exe 文件：
   ```powershell
   Get-Process | Where-Object {$_.ProcessName -like "*FCM362K*"}
   ```

2. 清理旧的构建文件：
   ```powershell
   Remove-Item -Recurse -Force -Path dist, build
   ```

3. 重新运行：
   ```powershell
   .\build_exe.bat
   ```

### Q: 想撤销某个特定提交怎么办？

A:
```bash
# 查看历史
git log --oneline

# 撤销指定 commit（创建新提交）
git revert abc1234def

# 或者直接回退
git reset --hard abc1234def
```

### Q: exe 文件体积太大怎么办？

A: 这是 PySide6 (Qt6) 的特性，包含了完整的 Qt 框架。可以：
1. 使用 `--onedir` 模式减少文件体积（但增加文件夹大小）
2. 排除不需要的 PySide6 模块（需谨慎测试）
3. 考虑迁移到更轻量的框架（如 PySimpleGUI）

### Q: 如何快速对比两个版本的差异？

A:
```bash
# 对比两个版本之间的代码改动
git diff v2.0.0 v2.0.1

# 对比当前工作目录和特定版本
git diff v2.0.1

# 查看特定文件的修改历史
git log -p code/fcm362k_download_tool.py
```

---

## 📚 相关文件

- **CHANGELIST.md** - 完整修改历史记录
- **code/fcm362k_download_tool.py** - 主程序文件，包含版本号
- **build_exe.bat** - exe 构建脚本
- **requirements.txt** - Python 依赖清单

