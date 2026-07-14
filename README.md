# FCM362K Download Tool

FCM362K 串口调试与 XMODEM 烧录工具（PySide6 GUI）。

## 功能概览

- 串口检测、打开/关闭、ASCII/HEX 收发
- 定时发送与常用命令快捷发送
- 接收区搜索高亮（上一个/下一个）
- XMODEM 固件烧录（BIN），支持进度显示和中断
- 固件历史预览、选择与删除
- 日志导出与实时追加落盘

## 运行环境

- Windows
- Python 3.9+

依赖见 [requirements.txt](requirements.txt)。

## 源码运行

```powershell
py -m pip install -r requirements.txt
py code\fcm362k_download_tool.py
```

## 打包 EXE

使用项目脚本 [build_exe.bat](build_exe.bat)：

```powershell
build_exe.bat
```

默认输出：

- `dist/FCM362K_Download_Tool.exe`

## 日志保存策略

工具提供两种日志保存方式：

- `保存缓冲日志(5MB)`：
  - 导出当前接收缓冲区内容
  - 接收缓冲区上限为 5MB（超出后裁剪最早内容）
- `保存到文件(实时追加)`：
  - 将后续日志实时追加写入文件
  - 适合长时间压测和大数据日志留存

## 目录结构

- [code/fcm362k_download_tool.py](code/fcm362k_download_tool.py): 主程序
- [CHANGELIST.md](CHANGELIST.md): 版本与改动记录
- [build_exe.bat](build_exe.bat): 一键打包脚本
- [version_info.txt](version_info.txt): Windows 版本资源
- [docs](docs): 设计与使用文档

## 说明

- 修改记录请同步更新 [CHANGELIST.md](CHANGELIST.md)
- 当前仓库默认忽略 `build/`、`dist/`、`.venv/` 等非源码产物
